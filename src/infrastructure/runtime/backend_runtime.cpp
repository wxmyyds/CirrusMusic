#include "backend_runtime.h"
#include "application/music/personal_fm_source.h"
#include "logging/log.h"
#include <QElapsedTimer>

#include "application/music/music_query_service.h"
#include "application/playback/listening_session.h"
#include "application/playback/playback_coordinator.h"
#include "application/playback/provider_router.h"
#include "infrastructure/bilibili/bili_api.h"
#include "infrastructure/bilibili/bili_account.h"
#include "infrastructure/bilibili/bili_qr_login.h"
#include "infrastructure/bilibili/bili_lyrics.h"
#include "infrastructure/bilibili/bili_stream_resolver.h"
#include "infrastructure/bootstrap/anonymous_bootstrap.h"
#include "infrastructure/cache/cached_music_query_service.h"
#include "infrastructure/cache/resource_cache_service.h"
#include "infrastructure/cache/resource_cache_worker.h"
#include "infrastructure/media/audio_engine.h"
#include "infrastructure/media/audio_store.h"
#include "infrastructure/netease/auth/account_credential_vault.h"
#include "infrastructure/netease/auth/qr_login_gateway.h"
#include "infrastructure/netease/music/collection_gateway.h"
#include "infrastructure/netease/music/comment_write_gateway.h"
#include "infrastructure/netease/music/listening_report_gateway.h"
#include "infrastructure/netease/music/music_gateway.h"
#include "infrastructure/netease/music/stream_resolver.h"
#include "infrastructure/netease/music/together_gateway.h"
#include "infrastructure/secrets/tracked_secret_store.h"
#include "infrastructure/storage/installation_store.h"
#include "infrastructure/storage/listening_state_service.h"

#include <QDir>
#include <QThread>
#include <QTimer>

#include <atomic>

namespace cirrus::runtime
{
using namespace application;
using Kind = BackendEvent::Kind;

// Only this empty shell moves threads. All thread-affine members are constructed
// by start()/assemble(), already executing inside the backend event loop.
class BackendWorker final : public QObject
{
    Q_OBJECT
  public:
    BackendWorker(BackendConfig config, BackendFactories factories,
                  std::shared_ptr<std::atomic<quint64>> biliCredentialEpoch)
        : m_config(std::move(config)), m_factories(std::move(factories)),
          m_biliCredentialEpoch(std::move(biliCredentialEpoch))
    {
    }

    void start()
    {
        if (m_started || m_closing)
            return;
        m_started = true;
        m_clock.start();
        log::info(lcApp, "backend.start",
                  {{"db", log::path(m_config.databasePath)},
                   {"audio_cache", !m_config.audioCacheRoot.isEmpty()}});
        if (!QDir::isAbsolutePath(m_config.databasePath) ||
            m_config.keychainService.trimmed().isEmpty()) {
            startup(StartupError::Configuration);
            return;
        }
        m_database = std::make_unique<storage::DatabaseWorker>(
            m_config.databasePath, storage::ListeningStateStore::migrations());
        if (!m_config.resourceCacheRoot.isEmpty() || m_config.provideUncachedResources) {
            m_cache = std::make_unique<cache::ResourceCacheWorker>(
                *m_database, m_config.resourceCacheRoot,
                [this]() -> std::optional<domain::SessionSnapshot> {
                    if (!m_ready || m_closing || !m_session)
                        return {};
                    return m_session->snapshot();
                });
            connect(m_cache.get(), &cache::ResourceCacheWorker::completed, this,
                    &BackendWorker::cacheDelivered);
            connect(m_cache.get(), &cache::ResourceCacheWorker::drained, this,
                    &BackendWorker::queueDrain);
        }
        if (m_config.persistListeningState) {
            m_stateStore = std::make_unique<storage::ListeningStateStore>(*m_database);
            connect(m_stateStore.get(), &storage::ListeningStateStore::completed, this,
                    &BackendWorker::listeningStateDelivered);
            connect(m_stateStore.get(), &storage::ListeningStateStore::idle, this,
                    &BackendWorker::queueDrain);
        }
        connect(m_database.get(), &storage::DatabaseWorker::opened, this,
                [this](storage::StorageError error) {
                    if (m_closing)
                        return;
                    if (error != storage::StorageError::None) {
                        startup(
                            error == storage::StorageError::NewerSchema ? StartupError::NewerStorage
                            : error == storage::StorageError::InsufficientSpace
                                ? StartupError::StorageFull
                            : error == storage::StorageError::Locked ? StartupError::StorageLocked
                                                                     : StartupError::Storage);
                        return;
                    }
                    m_installation = std::make_unique<storage::InstallationStore>(*m_database);
                    m_installation->deviceId(this, [this](storage::StorageResult<QString> result) {
                        if (m_closing)
                            return;
                        if (!result.ok())
                            startup(StartupError::Storage);
                        else
                            assemble(result.value);
                    });
                });
        m_database->open();
    }

    void cacheRequest(cache::CacheJob job)
    {
        if (m_cache && !m_closing)
            m_cache->submit(std::move(job));
        else {
            domain::CacheResult result;
            result.id = job.id;
            result.error = domain::CacheError::Disabled;
            emit cacheDelivered(result);
        }
    }
    // BackendRuntime::audioCache*: 0 usage, 1 clear, 2 set the capacity.
    void audioCache(quint64 id, int action, qint64 value)
    {
        if (action == 2) {
            m_audioCapacity = value;
            if (m_audioStore)
                m_audioStore->setCapacity(value);
            return;
        }
        if (action == 1 && m_audioStore && !m_closing)
            m_audioStore->clear(true); // every account's: one thing to clear on this computer
        emit audioCacheDelivered(id, m_audioStore && !m_closing ? m_audioStore->usage() : -1);
    }
    void cancelCache(quint64 id)
    {
        if (m_cache)
            m_cache->cancel(id);
    }

    void command(BackendCommand command)
    {
        bool accepted = m_ready && !m_closing && m_service;
        if (accepted) {
            m_generation = command.generation;
            if (command.action != AccountAction::Poll &&
                command.action != AccountAction::SendSmsCode && m_playback)
                m_playback->stop();
            switch (command.action) {
            case AccountAction::BeginLogin:
                m_service->setOptions(command.options);
                static_cast<void>(m_service->begin());
                break;
            case AccountAction::Restore:
                static_cast<void>(m_service->restore());
                break;
            case AccountAction::Poll:
                accepted = m_service->poll();
                break;
            case AccountAction::Cancel:
                m_service->cancel();
                break;
            case AccountAction::SignOut:
                m_service->signOut();
                break;
            case AccountAction::BeginCredentialLogin:
                m_service->setOptions(command.options);
                static_cast<void>(m_service->beginCredential(std::move(command.credential)));
                break;
            case AccountAction::SendSmsCode:
                accepted = m_service->sendSmsCode(std::move(command.sms));
                break;
            }
            // Also acknowledge no-op cancel/signout with an authoritative snapshot.
            publishSession(m_session->snapshot());
        }
        auto event = makeEvent(Kind::Acknowledged);
        event.commandId = command.id;
        event.accepted = accepted;
        emit delivered(event);
    }

    bool acceptsPlaybackLyrics(const MusicCommand& command) const
    {
        const auto* lyrics = std::get_if<PlaybackLyricQuery>(&command.query);
        if (!lyrics || !m_ready || m_closing || !m_session->accepts(command.context) ||
            !m_playback || !m_playback->acceptsLyrics(lyrics->source.token))
            return false;
        const auto source = m_sourceSelections.constFind(lyrics->source.token.generation);
        return source != m_sourceSelections.cend() && *source == lyrics->source;
    }

    void cancelRetiredPlaybackLyrics()
    {
        for (const auto id : m_biliLyricRequests.keys()) {
            if (acceptsPlaybackLyrics(m_biliLyricRequests.value(id)))
                continue;
            const auto command = m_biliLyricRequests.take(id);
            m_biliLyrics->cancel(id);
            emit musicDelivered({command.id, command.generation, command.context,
                                 MusicFailure{MusicError::StaleContext}});
        }
        for (const auto id : m_musicRequests.keys()) {
            const auto command = m_musicRequests.value(id);
            if (!std::holds_alternative<PlaybackLyricQuery>(command.query) ||
                acceptsPlaybackLyrics(command))
                continue;
            m_musicRequests.remove(id);
            m_musicService->cancel(id);
            emit musicDelivered({command.id, command.generation, command.context,
                                 MusicFailure{MusicError::StaleContext}});
        }
    }

    void requestNeteaseLyrics(MusicCommand command)
    {
        if (!acceptsPlaybackLyrics(command)) {
            emit musicDelivered({command.id, command.generation, command.context,
                                 MusicFailure{MusicError::StaleContext}});
            return;
        }
        const auto& source = std::get<PlaybackLyricQuery>(command.query).source;
        const auto id = m_musicService->request(command.context, LyricQuery{source.song});
        if (id)
            m_musicRequests.insert(id, command);
        else
            emit musicDelivered({command.id, command.generation, command.context,
                                 MusicFailure{MusicError::Busy}});
    }

    void music(MusicCommand command)
    {
        if (const auto* lyrics = std::get_if<PlaybackLyricQuery>(&command.query)) {
            if (!acceptsPlaybackLyrics(command)) {
                emit musicDelivered({command.id, command.generation, command.context,
                                     MusicFailure{MusicError::StaleContext}});
                return;
            }
            if (lyrics->source.provider == domain::SourceProvider::Bilibili) {
                const auto id = m_biliLyrics->request(lyrics->source);
                if (id)
                    m_biliLyricRequests.insert(id, command);
                else
                    emit musicDelivered({command.id, command.generation, command.context,
                                         MusicFailure{MusicError::Busy}});
                return;
            }
            requestNeteaseLyrics(std::move(command));
            return;
        }
        const auto id = m_ready && !m_closing && m_musicService
                            ? m_musicService->request(command.context, command.query)
                            : 0;
        if (id == 0)
            emit musicDelivered(
                {command.id, command.generation, command.context, MusicFailure{MusicError::Busy}});
        else
            m_musicRequests.insert(id, std::move(command));
    }

    void cancelMusic(quint64 requestId)
    {
        for (auto it = m_biliLyricRequests.cbegin(); it != m_biliLyricRequests.cend(); ++it) {
            if (it->id == requestId) {
                const auto id = it.key();
                m_biliLyricRequests.remove(id);
                m_biliLyrics->cancel(id);
                return;
            }
        }
        if (!m_musicService)
            return;
        for (auto it = m_musicRequests.cbegin(); it != m_musicRequests.cend(); ++it) {
            if (it->id == requestId) {
                m_musicService->cancel(it.key());
                return;
            }
        }
    }

    void biliQr(quint64 attempt, bool begin)
    {
        m_biliQrAttempt = 0;
        if (m_biliQr)
            m_biliQr->cancel();
        if (m_biliAccount)
            m_biliAccount->cancelSave();
        if (!begin)
            return;
        if (!m_ready || m_closing || !m_biliQr || !m_biliAccount) {
            emit biliQrDelivered({attempt, domain::BiliQrPhase::Failed, {},
                                 domain::BiliQrError::Busy});
            return;
        }
        if (m_biliAccount->busy()) {
            emit biliQrDelivered({attempt, domain::BiliQrPhase::Failed, {},
                                 domain::BiliQrError::Busy});
            return;
        }
        m_biliQrAttempt = attempt;
        m_biliQr->begin(attempt);
    }

    void biliCookie(QByteArray cookie, bool clear)
    {
        m_biliQrAttempt = 0;
        if (m_biliQr)
            m_biliQr->cancel();
        if (!m_ready || m_closing || !m_biliAccount) {
            emit biliAccountDelivered({domain::BiliAccountStatus::StorageError, {}});
            return;
        }
        if (clear)
            m_biliAccount->clear();
        else if (!m_biliAccount->save(std::move(cookie)))
            emit biliCookieSaveRejected();
    }

    void reportListening(ListeningReportCommand command)
    {
        const auto id = m_ready && !m_closing && m_reports && command.generation == m_generation
                            ? m_reports->submit(command.context, command.accountId, command.report)
                            : 0;
        if (!id)
            emit reportDelivered({command.id,
                                  command.generation,
                                  command.context,
                                  {command.report.eventId, command.report.action,
                                   domain::ReportOutcome::NotSent, domain::ReportError::Busy}});
        else
            m_reportRequests.insert(id, command);
    }
    void cancelReport(quint64 id)
    {
        if (!m_reports)
            return;
        for (auto it = m_reportRequests.cbegin(); it != m_reportRequests.cend(); ++it)
            if (it->id == id) {
                m_reports->cancel(it.key());
                return;
            }
    }

    void mutateComment(CommentWriteCommand c)
    {
        const auto id = m_ready && !m_closing && m_commentWrites && c.generation == m_generation
                            ? m_commentWrites->submit(c.context, c.accountId, c.mutation)
                            : 0;
        if (!id)
            emit commentWriteDelivered({c.id,
                                        c.generation,
                                        c.context,
                                        {c.mutation.eventId, domain::CommentWriteOutcome::NotSent,
                                         domain::CommentWriteError::Busy}});
        else
            m_commentWriteRequests.insert(id, std::move(c));
    }
    void cancelComment(quint64 id)
    {
        if (!m_commentWrites)
            return;
        for (auto it = m_commentWriteRequests.cbegin(); it != m_commentWriteRequests.cend(); ++it)
            if (it->id == id) {
                m_commentWrites->cancel(it.key());
                return;
            }
    }

    void together(TogetherCommand c)
    {
        const auto id = m_ready && !m_closing && m_together && c.generation == m_generation
                            ? m_together->submit(c.context, c.accountId, c.request)
                            : 0;
        if (!id) {
            domain::TogetherResult r{
                c.request.eventId, domain::TogetherOutcome::NotSent, domain::TogetherError::Busy,
                domain::togetherKind(c.request.action), c.request.roomGeneration};
            emit togetherDelivered({c.id, c.generation, c.context, r});
        } else
            m_togetherRequests.insert(id, std::move(c));
    }
    void cancelTogether(quint64 id)
    {
        if (!m_together)
            return;
        for (auto it = m_togetherRequests.cbegin(); it != m_togetherRequests.cend(); ++it)
            if (it->id == id) {
                m_together->cancel(it.key());
                return;
            }
    }

    void mutateCollection(CollectionCommand command)
    {
        const auto id =
            m_ready && !m_closing && m_collections && command.generation == m_generation
                ? m_collections->submit(command.context, command.accountId, command.mutation)
                : 0;
        if (!id)
            emit collectionDelivered({command.id,
                                      command.generation,
                                      command.context,
                                      {command.mutation.eventId, domain::CollectionOutcome::NotSent,
                                       domain::CollectionError::Busy}});
        else
            m_collectionRequests.insert(id, command);
    }
    void cancelCollection(quint64 id)
    {
        if (!m_collections)
            return;
        for (auto it = m_collectionRequests.cbegin(); it != m_collectionRequests.cend(); ++it)
            if (it->id == id) {
                m_collections->cancel(it.key());
                return;
            }
    }

    void playback(PlaybackCommand command)
    {
        bool accepted = m_ready && !m_closing && m_playback && command.generation == m_generation &&
                        m_session->accepts(command.token.session);
        if (accepted) {
            if (command.action == PlaybackAction::Play || command.action == PlaybackAction::Stop) {
                m_sourceSelections.clear();
                m_playbackToken = command.token;
                m_playbackParentGeneration = command.generation;
                m_preloadToken = {};
                m_advancedFrom = {};
                if (command.action == PlaybackAction::Play)
                    accepted = m_playback->start(command.token, command.query, command.intent);
                else
                    m_playback->stop(command.token);
            } else if (command.action == PlaybackAction::Volume)
                m_playback->setVolume(command.volume);
            else if (command.action == PlaybackAction::Spectrum)
                m_playback->setSpectrumEnabled(command.spectrumEnabled);
            else if (command.action == PlaybackAction::Normalize)
                m_playback->setNormalization(command.normalize);
            else if (command.action == PlaybackAction::Transition)
                m_playback->setTransition(command.transition, command.crossfadeMs);
            else if (command.action == PlaybackAction::Vocals)
                m_playback->setVocals(command.next, command.vocals);
            else if (command.action == PlaybackAction::Preload) {
                m_sourceSelections.remove(m_preloadToken.generation);
                std::optional<domain::StreamQuery> query;
                if (!command.query.song.value.isEmpty())
                    query = command.query;
                accepted = command.token == m_playbackToken &&
                           m_playback->preload(command.token, command.next, query);
                if (accepted)
                    m_preloadToken = query ? command.next : domain::LoadToken{};
            } else if (command.token != m_playbackToken &&
                       !(command.token == m_advancedFrom && m_advancedFrom.generation &&
                         (command.action == PlaybackAction::Pause ||
                          command.action == PlaybackAction::Resume)))
                accepted = false; // (a pause sent just before a gapless advance still counts)
            else if (command.action == PlaybackAction::Pause)
                accepted = m_playback->pause();
            else if (command.action == PlaybackAction::Resume)
                accepted = m_playback->resume();
            else if (command.action == PlaybackAction::Seek)
                accepted = m_playback->seek(command.positionMs);
        }
        cancelRetiredPlaybackLyrics();
        auto event = makeEvent(Kind::Acknowledged);
        event.commandId = command.id;
        event.accepted = accepted;
        emit delivered(event);
    }

    void listeningState(storage::ListeningStateJob job)
    {
        if (m_closing || !m_stateStore) {
            emit listeningStateDelivered({job.id, storage::StorageError::NotOpen, {}});
            return;
        }
        m_stateStore->submit(std::move(job));
    }
    void closeForListeningState(bool rejected, QList<storage::ListeningStateJob> finalJobs)
    {
        m_stateWriteRejected = m_stateWriteRejected || rejected || finalJobs.size() > 265;
        if (finalJobs.size() <= 265)
            m_finalStateJobs = std::move(finalJobs);
        close();
    }
    void close()
    {
        if (m_closing)
            return;
        m_closing = true;
        m_ready = false;
        m_clock.start();
        log::info(lcApp, "backend.close");
        if (m_cache)
            m_cache->close();
        // Stop producers, not stored identity. In particular, do NOT call signOut
        // or anonymous.reset on normal application exit.
        m_anonymous.reset();
        m_registrar.reset();
        m_playback.reset();
        m_providerRouter.reset();
        if (m_biliQr) {
            m_biliQr->cancel();
            m_biliQr.reset();
        }
        m_biliQrAttempt = 0;
        if (m_biliAccount) {
            disconnect(m_biliAccount.get(), nullptr, this, nullptr);
            m_biliAccount->close();
        }
        m_biliResolver.reset();
        m_biliLyrics.reset();
        m_biliLyricRequests.clear();
        m_sourceSelections.clear();
        m_streamResolver.reset();
        m_player.reset();
        m_audioStore.reset(); // after the engine: its streams are gone
        m_reports.reset();
        m_reportRequests.clear();
        m_collections.reset();
        m_collectionRequests.clear();
        m_commentWrites.reset();
        m_commentWriteRequests.clear();
        m_together.reset();
        m_togetherRequests.clear();
        m_musicService.reset();
        m_musicGateway.reset();
        m_musicRequests.clear();
        m_service.reset();
        m_gateway.reset();
        queueDrain();
    }

  signals:
    void delivered(cirrus::application::BackendEvent event);
    void drained(bool persistenceFailed);
    void musicDelivered(cirrus::application::MusicDelivery delivery, quint64 biliEpoch = 0);
    void playbackDelivered(cirrus::application::PlaybackDelivery delivery);
    void sourceDelivered(cirrus::domain::PlaybackSourceSelection selection);
    void biliAccountDelivered(cirrus::domain::BiliAccountState state);
    void biliCookieSaveRejected();
    void biliQrDelivered(cirrus::domain::BiliQrState state);
    void reportDelivered(cirrus::application::ListeningReportDelivery delivery);
    void collectionDelivered(cirrus::application::CollectionDelivery delivery);
    void commentWriteDelivered(cirrus::application::CommentWriteDelivery delivery);
    void togetherDelivered(cirrus::application::TogetherDelivery delivery);
    void audioCacheDelivered(quint64 id, qint64 bytes);
    void listeningStateDelivered(cirrus::storage::ListeningStateResult result);
    void cacheDelivered(cirrus::domain::CacheResult result);

  private:
    BackendEvent makeEvent(Kind kind) const
    {
        BackendEvent event;
        event.kind = kind;
        event.generation = m_generation;
        if (m_session)
            event.session = m_session->snapshot();
        return event;
    }

    void publishSession(domain::SessionSnapshot snapshot)
    {
        if (m_cache)
            m_cache->contextChanged();
        // The audio cache is per account (guests share one); a token refresh keeps it.
        const QString partition =
            snapshot.accountId.isEmpty() ? QStringLiteral("guest") : snapshot.accountId;
        if (m_audioStore && partition != m_audioPartition) {
            m_audioPartition = partition;
            m_audioStore->setPartition(m_audioPartition);
        }
        auto event = makeEvent(Kind::Session);
        event.session = std::move(snapshot);
        emit delivered(event);
    }

    void startup(StartupError error)
    {
        if (m_closing)
            return;
        m_ready = error == StartupError::None || error == StartupError::GuestBootstrap;
        log::info(lcApp, "backend.started", {{"err", error}, {"ms", m_clock.elapsed()}});
        auto event = makeEvent(Kind::Started);
        event.startupError = error;
        emit delivered(event);
        if (m_session)
            publishSession(m_session->snapshot());
    }

    void assemble(const QString& deviceId)
    {
        auto store = m_factories.secrets
                         ? m_factories.secrets()
                         : std::make_unique<secrets::KeychainSecretStore>(m_config.keychainService);
        if (!store) {
            startup(StartupError::Configuration);
            return;
        }
        m_store = std::make_unique<secrets::TrackedSecretStore>(std::move(store));
        connect(m_store.get(), &secrets::TrackedSecretStore::idle, this,
                &BackendWorker::queueDrain);
        m_session = std::make_unique<SessionCoordinator>();
        m_ring = std::make_unique<netease::XeapiKeyRing>();
        auto apiTransport = m_factories.apiTransport ? m_factories.apiTransport()
                                                     : std::make_unique<netease::HttpTransport>();
        auto keyTransport = m_factories.keyTransport ? m_factories.keyTransport()
                                                     : std::make_unique<netease::HttpTransport>();
        if (!apiTransport || !keyTransport) {
            startup(StartupError::Configuration);
            return;
        }
        m_client = std::make_unique<netease::SessionApiClient>(std::move(apiTransport), deviceId);
        m_client->setXeapiKeyRing(m_ring.get());
        m_keyVault = std::make_unique<bootstrap::XeapiKeyVault>(*m_ring, *m_store);
        connect(m_keyVault.get(), &bootstrap::XeapiKeyVault::persistFailed, this,
                [this](secrets::SecretError) {
                    auto event = makeEvent(Kind::StorageWarning);
                    event.persistenceArea = PersistenceArea::ProtocolKey;
                    emit delivered(event);
                });
        m_registrar = std::make_unique<netease::XeapiKeyRegistrar>(*m_ring, deviceId,
                                                                   std::move(keyTransport));
        m_accountVault = std::make_unique<netease::AccountCredentialVault>(*m_client, *m_store);
        connect(m_accountVault.get(), &netease::AccountCredentialVault::idle, this,
                &BackendWorker::queueDrain);
        // Independent of gateway lifetime: logout/save outcomes still reach the
        // caller while closing; shutdown additionally reports any write failure.
        connect(m_accountVault.get(), &netease::AccountCredentialVault::settled, this,
                [this](domain::SessionToken token, bool remembered, secrets::SecretError error) {
                    auto event = makeEvent(Kind::Saved);
                    event.session.token = token;
                    event.saved =
                        error == secrets::SecretError::None
                            ? SavedSessionResult(remembered)
                            : SavedSessionResult(AuthFailure{AuthError::CredentialRejected});
                    emit delivered(event);
                });
        m_gateway = std::make_unique<netease::QrLoginGateway>(*m_client, *m_accountVault);
        m_service = std::make_unique<QrLoginService>(*m_session, *m_gateway);
        m_musicGateway = std::make_unique<netease::MusicGateway>(*m_client);
        m_musicService = std::make_unique<MusicQueryService>(*m_session, *m_musicGateway);
        m_reports = std::make_unique<netease::ListeningReportGateway>(*m_session, *m_client);
        connect(
            m_reports.get(), &IListeningReportGateway::completed, this,
            [this](quint64 id, domain::SessionToken context, domain::ListeningReportResult result) {
                if (!m_reportRequests.contains(id))
                    return;
                const auto c = m_reportRequests.take(id);
                emit reportDelivered({c.id, c.generation, context, result});
            });
        auto coverUpload = m_factories.coverUpload ? m_factories.coverUpload()
                                                   : std::make_unique<netease::CoverUpload>();
        if (!coverUpload) {
            startup(StartupError::Configuration);
            return;
        }
        m_collections = std::make_unique<netease::CollectionGateway>(*m_session, *m_client,
                                                                     std::move(coverUpload));
        connect(m_collections.get(), &ICollectionGateway::completed, this,
                [this](quint64 id, domain::SessionToken context, domain::CollectionResult result) {
                    if (!m_collectionRequests.contains(id))
                        return;
                    const auto c = m_collectionRequests.take(id);
                    emit collectionDelivered({c.id, c.generation, context, result});
                });
        auto issuer = m_factories.commentV3Issuer ? m_factories.commentV3Issuer()
                                                  : std::make_unique<netease::CommentV3Issuer>();
        if (!issuer) {
            startup(StartupError::Configuration);
            return;
        }
        m_commentWrites = std::make_unique<netease::CommentWriteGateway>(*m_session, *m_client,
                                                                         std::move(issuer));
        connect(m_commentWrites.get(), &ICommentWriteGateway::completed, this,
                [this](quint64 id, domain::SessionToken token, domain::CommentWriteResult result) {
                    if (!m_commentWriteRequests.contains(id))
                        return;
                    const auto c = m_commentWriteRequests.take(id);
                    emit commentWriteDelivered({c.id, c.generation, token, result});
                });
        m_together = std::make_unique<netease::TogetherGateway>(*m_session, *m_client);
        connect(m_together.get(), &ITogetherGateway::completed, this,
                [this](quint64 id, domain::SessionToken context, domain::TogetherResult result) {
                    if (!m_togetherRequests.contains(id))
                        return;
                    const auto c = m_togetherRequests.take(id);
                    emit togetherDelivered({c.id, c.generation, context, std::move(result)});
                });
        if (m_factories.playback) {
            m_player = m_factories.playback();
        } else {
            media::AudioStore::Options audio;
            audio.root = m_config.audioCacheRoot;
            if (m_audioCapacity > 0)
                audio.capacityBytes = m_audioCapacity;
            m_audioStore = std::make_unique<media::AudioStore>(audio);
            m_player = std::make_unique<media::AudioEngine>(*m_audioStore);
        }
        if (!m_player) {
            startup(StartupError::Configuration);
            return;
        }
        m_streamResolver = std::make_unique<netease::StreamResolver>(*m_client);
        auto biliApi = m_factories.biliStreamHttp
                           ? std::make_unique<bilibili::BiliApi>(m_factories.biliStreamHttp())
                           : std::make_unique<bilibili::BiliApi>();
        m_biliResolver = std::make_unique<bilibili::StreamResolver>(
            *m_musicGateway, std::move(biliApi));
        m_biliLyrics = m_factories.biliLyricsHttp
                           ? std::make_unique<bilibili::Lyrics>(m_factories.biliLyricsHttp())
                           : std::make_unique<bilibili::Lyrics>();
        connect(m_biliLyrics.get(), &bilibili::Lyrics::completed, this,
                [this](quint64 id, MusicResult result) {
                    if (!m_biliLyricRequests.contains(id))
                        return;
                    const auto command = m_biliLyricRequests.take(id);
                    if (!acceptsPlaybackLyrics(command)) {
                        emit musicDelivered({command.id, command.generation, command.context,
                                             MusicFailure{MusicError::StaleContext}});
                        return;
                    }
                    const auto& source = std::get<PlaybackLyricQuery>(command.query).source;
                    const auto* lyrics = std::get_if<domain::SongLyrics>(&result);
                    if (lyrics &&
                        (lyrics->providerNoLyric == true ||
                         lyrics->original.standard.availability == domain::LyricAvailability::Empty)) {
                        log::info(lcPlayback, "lyrics.subtitle_absent",
                                  {{"song", lyrics->song.value}, {"token", source.token.generation}});
                        requestNeteaseLyrics(command);
                        return;
                    }
                    emit musicDelivered(
                        {command.id, command.generation, command.context, std::move(result)},
                        source.biliCredentialEpoch);
                });
        m_biliAccount = m_factories.biliAccountHttp
                           ? std::make_unique<bilibili::Account>(*m_store, m_factories.biliAccountHttp())
                           : std::make_unique<bilibili::Account>(*m_store);
        connect(m_biliAccount.get(), &bilibili::Account::changed, this,
                &BackendWorker::biliAccountDelivered);
        m_biliQr = m_factories.biliQrHttp
                       ? std::make_unique<bilibili::QrLogin>(m_factories.biliQrHttp())
                       : std::make_unique<bilibili::QrLogin>();
        connect(m_biliQr.get(), &bilibili::QrLogin::changed, this,
                [this](domain::BiliQrState state) {
                    if (state.attempt == m_biliQrAttempt && !m_closing)
                        emit biliQrDelivered(std::move(state));
                });
        connect(m_biliQr.get(), &bilibili::QrLogin::authorized, this,
                [this](quint64 attempt, QByteArray cookie) {
                    if (attempt != m_biliQrAttempt || m_closing)
                        return;
                    if (!m_biliAccount->save(std::move(cookie))) {
                        m_biliQrAttempt = 0;
                        emit biliQrDelivered({attempt, domain::BiliQrPhase::Failed, {},
                                             domain::BiliQrError::Busy});
                    }
                });
        connect(m_biliAccount.get(), &bilibili::Account::saveFinished, this,
                [this](domain::BiliAccountStatus status) {
                    const auto attempt = std::exchange(m_biliQrAttempt, 0);
                    if (!attempt || m_closing)
                        return;
                    auto error = domain::BiliQrError::None;
                    switch (status) {
                    case domain::BiliAccountStatus::LoggedIn:
                        break;
                    case domain::BiliAccountStatus::StorageError:
                        error = domain::BiliQrError::Storage;
                        break;
                    case domain::BiliAccountStatus::InvalidCookie:
                    case domain::BiliAccountStatus::CredentialRejected:
                        error = domain::BiliQrError::Rejected;
                        break;
                    default:
                        error = domain::BiliQrError::Network;
                        break;
                    }
                    emit biliQrDelivered({attempt,
                        error == domain::BiliQrError::None ? domain::BiliQrPhase::SignedIn
                                                          : domain::BiliQrPhase::Failed,
                        {}, error});
                });
        connect(m_biliAccount.get(), &bilibili::Account::cookieChanged, this, [this] {
            const auto epoch = ++*m_biliCredentialEpoch;
            const auto cookie = m_biliAccount->cookie();
            m_biliResolver->setCookie(cookie);
            m_biliLyrics->setCookie(cookie);
            // Renew lyric eligibility for current and preloaded Bilibili selections without
            // changing the stream or playback generation. Publish it before stale completions
            // so the listening session retires the old document and queries under the new epoch.
            for (auto& selection : m_sourceSelections) {
                if (selection.provider != domain::SourceProvider::Bilibili ||
                    !m_playback->acceptsLyrics(selection.token))
                    continue;
                selection.biliCredentialEpoch = epoch;
                emit sourceDelivered(selection);
            }
            // Also retires NetEase queries already started by old-epoch subtitle absence.
            cancelRetiredPlaybackLyrics();
        });
        m_providerRouter = std::make_unique<ProviderRouter>(*m_streamResolver, *m_biliResolver);
        m_playback =
            std::make_unique<PlaybackCoordinator>(*m_session, *m_providerRouter, *m_player);
        connect(m_playback.get(), &PlaybackCoordinator::sourceSelected, this,
                [this](domain::PlaybackSourceSelection selection) {
                    if (selection.provider == domain::SourceProvider::Bilibili)
                        selection.biliCredentialEpoch = m_biliCredentialEpoch->load();
                    m_sourceSelections.insert(selection.token.generation, selection);
                    emit sourceDelivered(std::move(selection));
                });
        connect(m_playback.get(), &PlaybackCoordinator::changed, this,
                [this](domain::PlaybackSnapshot snapshot) {
                    cancelRetiredPlaybackLyrics();
                    if (m_preloadToken.generation && snapshot.token == m_preloadToken) {
                        m_sourceSelections.remove(m_playbackToken.generation);
                        m_advancedFrom = std::exchange(m_playbackToken, snapshot.token);
                        m_preloadToken = {};
                    }
                    if (snapshot.token == m_playbackToken)
                        emit playbackDelivered({m_playbackParentGeneration, std::move(snapshot)});
                });
        connect(m_musicService.get(), &MusicQueryService::completed, this,
                [this](quint64 id, domain::SessionToken context, MusicResult result,
                       domain::CacheRetention retention) {
                    if (!m_musicRequests.contains(id))
                        return;
                    const auto command = m_musicRequests.take(id);
                    const auto* lyrics = std::get_if<PlaybackLyricQuery>(&command.query);
                    if (lyrics) {
                        if (!acceptsPlaybackLyrics(command))
                            result = MusicFailure{MusicError::StaleContext};
                        retention = {};
                    }
                    emit musicDelivered(
                        {command.id, command.generation, context, std::move(result), retention},
                        lyrics ? lyrics->source.biliCredentialEpoch : 0);
                });
        m_biliAccount->restore();
        connect(m_session.get(), &SessionCoordinator::changed, this,
                &BackendWorker::publishSession);
        connect(m_service.get(), &QrLoginService::challengeReady, this,
                [this](domain::SessionToken token, domain::QrLoginChallenge challenge) {
                    auto event = makeEvent(Kind::Challenge);
                    event.session.token = token;
                    event.challenge = std::move(challenge);
                    emit delivered(event);
                });
        connect(m_service.get(), &QrLoginService::statusChanged, this,
                [this](domain::SessionToken token, domain::QrLoginStatus status) {
                    auto event = makeEvent(Kind::Status);
                    event.session.token = token;
                    event.status = status;
                    emit delivered(event);
                });
        connect(m_service.get(), &QrLoginService::signedIn, this,
                [this](domain::SessionToken token, domain::AccountIdentity identity) {
                    auto event = makeEvent(Kind::SignedIn);
                    event.session.token = token;
                    event.identity = std::move(identity);
                    emit delivered(event);
                });
        connect(m_service.get(), &QrLoginService::smsCodeSent, this,
                [this](domain::SessionToken token, SmsCodeResult result) {
                    auto event = makeEvent(Kind::SmsCode);
                    event.session.token = token;
                    event.smsCode = std::move(result);
                    emit delivered(event);
                });
        connect(m_service.get(), &QrLoginService::failed, this,
                [this](domain::SessionToken token, AuthFailure failure) {
                    auto event = makeEvent(Kind::AuthFailed);
                    event.session.token = token;
                    event.failure = failure;
                    emit delivered(event);
                });
        m_anonymous = std::make_unique<bootstrap::AnonymousBootstrap>(
            *m_client, *m_ring, *m_registrar, *m_keyVault, *m_store, deviceId,
            [this] { return m_session->snapshot().token; });
        connect(m_anonymous.get(), &bootstrap::AnonymousBootstrap::finished, this,
                [this](bootstrap::BootstrapResult result) {
                    startup(result.error == bootstrap::BootstrapError::None
                                ? StartupError::None
                                : StartupError::GuestBootstrap);
                });
        connect(m_anonymous.get(), &bootstrap::AnonymousBootstrap::persistFailed, this,
                [this](secrets::SecretError) {
                    auto event = makeEvent(Kind::StorageWarning);
                    event.persistenceArea = PersistenceArea::AnonymousToken;
                    emit delivered(event);
                });
        static_cast<void>(m_anonymous->start());
    }

    void queueDrain()
    {
        if (!m_closing || m_drainQueued)
            return;
        m_drainQueued = true;
        QTimer::singleShot(0, this, [this] {
            m_drainQueued = false;
            if (!m_finalStateJobs.isEmpty()) {
                if (!m_stateStore) {
                    m_stateWriteRejected = true;
                    m_finalStateJobs.clear();
                } else {
                    if (m_stateStore->pending() >= 8)
                        return; // idle receipt will resume, without the owner object
                    m_stateStore->submit(m_finalStateJobs.takeFirst());
                    queueDrain();
                    return;
                }
            }
            if ((m_store && m_store->pending() != 0) ||
                (m_accountVault && !m_accountVault->isIdle()) ||
                (m_keyVault && !m_keyVault->isIdle()) ||
                (m_stateStore && m_stateStore->pending() != 0) || (m_cache && !m_cache->idle()))
                return;
            const bool failed = (m_store && m_store->writeFailed()) ||
                                (m_stateStore && m_stateStore->writeFailed()) ||
                                (m_cache && m_cache->writeFailed()) || m_stateWriteRejected;
            m_accountVault.reset();
            m_keyVault.reset();
            m_client.reset();
            m_ring.reset();
            m_session.reset();
            m_biliAccount.reset();
            m_store.reset();
            m_installation.reset();
            m_stateStore.reset();
            m_cache.reset();
            // DatabaseWorker joins its own SQL executor here, NOT on the UI thread.
            // Queued DB jobs settle and the process lock is released before stopped.
            m_database.reset();
            log::info(lcApp, "backend.drained",
                      {{"persistence_failed", failed}, {"ms", m_clock.elapsed()}});
            emit drained(failed);
        });
    }

    BackendConfig m_config;
    BackendFactories m_factories;
    bool m_started = false;
    bool m_ready = false;
    bool m_closing = false;
    QElapsedTimer m_clock; // start and close durations, for the log
    bool m_drainQueued = false;
    quint64 m_generation = 0;
    std::unique_ptr<storage::DatabaseWorker> m_database;
    std::unique_ptr<storage::InstallationStore> m_installation;
    std::unique_ptr<storage::ListeningStateStore> m_stateStore;
    std::unique_ptr<cache::ResourceCacheWorker> m_cache;
    bool m_stateWriteRejected = false;
    QList<storage::ListeningStateJob> m_finalStateJobs; // bounded transferred shutdown facts
    std::unique_ptr<secrets::TrackedSecretStore> m_store;
    std::unique_ptr<SessionCoordinator> m_session;
    std::unique_ptr<netease::XeapiKeyRing> m_ring;
    std::unique_ptr<netease::SessionApiClient> m_client;
    std::unique_ptr<bootstrap::XeapiKeyVault> m_keyVault;
    std::unique_ptr<netease::XeapiKeyRegistrar> m_registrar;
    std::unique_ptr<netease::AccountCredentialVault> m_accountVault;
    std::unique_ptr<netease::QrLoginGateway> m_gateway;
    std::unique_ptr<QrLoginService> m_service;
    std::unique_ptr<bootstrap::AnonymousBootstrap> m_anonymous;
    std::unique_ptr<netease::MusicGateway> m_musicGateway;
    std::unique_ptr<MusicQueryService> m_musicService;
    QHash<quint64, MusicCommand> m_musicRequests;
    std::unique_ptr<netease::ListeningReportGateway> m_reports;
    QHash<quint64, ListeningReportCommand> m_reportRequests;
    std::unique_ptr<netease::CollectionGateway> m_collections;
    QHash<quint64, CollectionCommand> m_collectionRequests;
    std::unique_ptr<netease::CommentWriteGateway> m_commentWrites;
    QHash<quint64, CommentWriteCommand> m_commentWriteRequests;
    std::unique_ptr<netease::TogetherGateway> m_together;
    QHash<quint64, TogetherCommand> m_togetherRequests;
    std::unique_ptr<media::AudioStore> m_audioStore; // before m_player: outlives the engine
    QString m_audioPartition;
    qint64 m_audioCapacity = 0; // 0: the store's default
    std::unique_ptr<IPlaybackBackend> m_player;
    std::unique_ptr<netease::StreamResolver> m_streamResolver;
    std::unique_ptr<bilibili::StreamResolver> m_biliResolver;
    std::unique_ptr<bilibili::Lyrics> m_biliLyrics;
    std::unique_ptr<bilibili::Account> m_biliAccount;
    std::unique_ptr<bilibili::QrLogin> m_biliQr;
    quint64 m_biliQrAttempt = 0;
    std::shared_ptr<std::atomic<quint64>> m_biliCredentialEpoch;
    QHash<quint64, MusicCommand> m_biliLyricRequests;
    QHash<quint64, domain::PlaybackSourceSelection> m_sourceSelections;
    std::unique_ptr<ProviderRouter> m_providerRouter;
    std::unique_ptr<PlaybackCoordinator> m_playback;
    domain::LoadToken m_playbackToken;
    domain::LoadToken m_preloadToken; // becomes m_playbackToken when playback gets there
    domain::LoadToken m_advancedFrom; // the load before a gapless advance
    quint64 m_playbackParentGeneration = 0;
};

BackendRuntime::BackendRuntime(BackendConfig config, BackendFactories factories, QObject* parent)
    : QObject(parent), m_facade(new BackendFacade(this)),
      m_fm(new PersonalFmSource(*m_facade, this)),
      m_listening(new ListeningSession(*m_facade, *m_fm, this))
{
    if (config.persistListeningState)
        m_state = new storage::ListeningStateService(*m_listening, *m_facade, this);
    if (!config.resourceCacheRoot.isEmpty() || config.provideUncachedResources) {
        m_cache = new cache::ResourceCacheService(*m_facade, this);
        m_resourceQueries = new cache::CachedMusicQueryService(*m_facade, *m_cache, this);
    }
    auto* thread = new QThread; // self-deletes after finish; never destroyed while running
    thread->setObjectName(QStringLiteral("backend"));
    // Epoch zero marks deliveries that do not depend on a Bilibili credential.
    const auto biliEpoch = std::make_shared<std::atomic<quint64>>(1);
    auto* worker = new BackendWorker(std::move(config), std::move(factories), biliEpoch);
    worker->moveToThread(thread);
    auto outcome = std::make_shared<std::atomic_bool>(false);
    connect(m_facade, &BackendFacade::startRequested, worker, &BackendWorker::start,
            Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::commandRequested, worker, &BackendWorker::command,
            Qt::QueuedConnection);
    if (m_state) {
        connect(m_state, &storage::ListeningStateService::requested, worker,
                &BackendWorker::listeningState, Qt::QueuedConnection);
        connect(worker, &BackendWorker::listeningStateDelivered, m_state,
                &storage::ListeningStateService::deliver, Qt::QueuedConnection);
    }
    if (m_cache) {
        connect(m_cache, &cache::ResourceCacheService::requested, worker,
                &BackendWorker::cacheRequest, Qt::QueuedConnection);
        connect(m_cache, &cache::ResourceCacheService::cancelRequested, worker,
                &BackendWorker::cancelCache, Qt::QueuedConnection);
        connect(worker, &BackendWorker::cacheDelivered, m_cache,
                &cache::ResourceCacheService::deliver, Qt::QueuedConnection);
    }
    if (m_state && m_resourceQueries) {
        // Details of heard songs for the statistics: the resource cache first, the network
        // for the rest (docs/api/local-listening-history.md §6).
        auto tickets = std::make_shared<QHash<quint64, quint64>>(); // query id -> ticket
        connect(m_state, &storage::ListeningStateService::songsWanted, this,
                [this, tickets](quint64 ticket, const QList<domain::SongId>& songs) {
                    const auto id = m_resourceQueries->details(application::DetailQuery{songs},
                                                               domain::CacheReadMode::PreferCache);
                    if (id)
                        tickets->insert(id, ticket);
                    else
                        m_state->resolveSongs(ticket, {}, {}, false);
                });
        connect(m_resourceQueries, &cache::CachedMusicQueryService::completed, this,
                [this, tickets](const cache::CachedMusicResult& result) {
                    const auto ticket = tickets->take(result.id);
                    if (!ticket)
                        return;
                    const auto* details =
                        result.value ? std::get_if<domain::SongDetails>(&*result.value) : nullptr;
                    if (details)
                        m_state->resolveSongs(ticket, details->songs, details->missing, true);
                    else
                        m_state->resolveSongs(ticket, {}, {}, false);
                });
    }
    connect(m_facade, &BackendFacade::closeRequested, this, [this, worker] {
        if (m_resourceQueries)
            m_resourceQueries->close();
        if (m_cache)
            m_cache->close();
        auto finalJobs = m_state ? m_state->close() : QList<storage::ListeningStateJob>{};
        const bool rejected = m_state && m_state->writeRejected();
        QMetaObject::invokeMethod(
            worker,
            [worker, rejected, finalJobs = std::move(finalJobs)]() mutable {
                worker->closeForListeningState(rejected, std::move(finalJobs));
            },
            Qt::QueuedConnection);
    });
    connect(worker, &BackendWorker::delivered, m_facade, &BackendFacade::deliver,
            Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::musicRequested, worker, &BackendWorker::music,
            Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::musicCancelRequested, worker, &BackendWorker::cancelMusic,
            Qt::QueuedConnection);
    connect(worker, &BackendWorker::musicDelivered, m_facade,
            [facade = m_facade, biliEpoch](MusicDelivery delivery, quint64 epoch) {
                // A result already queued to this thread can outlive the worker's credential.
                if (epoch && epoch != biliEpoch->load())
                    delivery.result = MusicFailure{MusicError::StaleContext};
                facade->deliverMusic(std::move(delivery));
            }, Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::listeningReportRequested, worker,
            &BackendWorker::reportListening, Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::listeningReportCancelRequested, worker,
            &BackendWorker::cancelReport, Qt::QueuedConnection);
    connect(worker, &BackendWorker::reportDelivered, m_facade,
            &BackendFacade::deliverListeningReport, Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::commentWriteRequested, worker, &BackendWorker::mutateComment,
            Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::commentWriteCancelRequested, worker,
            &BackendWorker::cancelComment, Qt::QueuedConnection);
    connect(worker, &BackendWorker::commentWriteDelivered, m_facade,
            &BackendFacade::deliverCommentWrite, Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::togetherRequested, worker, &BackendWorker::together,
            Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::togetherCancelRequested, worker,
            &BackendWorker::cancelTogether, Qt::QueuedConnection);
    connect(worker, &BackendWorker::togetherDelivered, m_facade, &BackendFacade::deliverTogether,
            Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::collectionRequested, worker, &BackendWorker::mutateCollection,
            Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::collectionCancelRequested, worker,
            &BackendWorker::cancelCollection, Qt::QueuedConnection);
    connect(worker, &BackendWorker::collectionDelivered, m_facade,
            &BackendFacade::deliverCollection, Qt::QueuedConnection);
    connect(m_facade, &BackendFacade::playbackRequested, worker, &BackendWorker::playback,
            Qt::QueuedConnection);
    connect(this, &BackendRuntime::biliQrRequested, worker, &BackendWorker::biliQr,
            Qt::QueuedConnection);
    connect(worker, &BackendWorker::biliQrDelivered, this,
            [this](domain::BiliQrState state) {
                if (state.attempt != m_biliQrAttempt)
                    return;
                m_biliQrLogin = state;
                emit biliQrChanged(std::move(state));
            }, Qt::QueuedConnection);
    connect(this, &BackendRuntime::biliCookieRequested, worker, &BackendWorker::biliCookie,
            Qt::QueuedConnection);
    connect(worker, &BackendWorker::biliCookieSaveRejected, this,
            &BackendRuntime::biliCookieSaveRejected, Qt::QueuedConnection);
    connect(worker, &BackendWorker::biliAccountDelivered, this,
            [this](domain::BiliAccountState state) {
                m_biliAccount = state;
                emit biliAccountChanged(std::move(state));
            }, Qt::QueuedConnection);
    connect(this, &BackendRuntime::audioCacheRequested, worker, &BackendWorker::audioCache,
            Qt::QueuedConnection);
    connect(worker, &BackendWorker::audioCacheDelivered, this, &BackendRuntime::audioCacheDelivered,
            Qt::QueuedConnection);
    connect(worker, &BackendWorker::sourceDelivered, m_facade, &BackendFacade::deliverPlaybackSource,
            Qt::QueuedConnection);
    connect(worker, &BackendWorker::playbackDelivered, m_facade, &BackendFacade::deliverPlayback,
            Qt::QueuedConnection);
    connect(
        worker, &BackendWorker::drained, thread,
        [thread, outcome](bool failed) {
            outcome->store(failed);
            thread->quit(); // quit() is explicitly thread-safe
        },
        Qt::DirectConnection);
    connect(thread, &QThread::finished, worker, &QObject::deleteLater);
    connect(
        thread, &QThread::finished, m_facade,
        [facade = m_facade, outcome] { facade->finishClose(outcome->load()); },
        Qt::QueuedConnection);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start(); // idle event loop only; no IO until explicit facade.start()
}

void BackendRuntime::beginBiliQrLogin()
{
    const auto attempt = ++m_biliQrAttempt;
    m_biliQrLogin = {attempt, domain::BiliQrPhase::Loading, {}};
    emit biliQrChanged(m_biliQrLogin);
    emit biliQrRequested(attempt, true);
}

void BackendRuntime::cancelBiliQrLogin()
{
    m_biliQrLogin = {++m_biliQrAttempt, domain::BiliQrPhase::Idle, {}};
    emit biliQrChanged(m_biliQrLogin);
    emit biliQrRequested(m_biliQrAttempt, false);
}

void BackendRuntime::saveBiliCookie(QByteArray cookie)
{
    cancelBiliQrLogin();
    emit biliCookieRequested(std::move(cookie), false);
}

void BackendRuntime::clearBiliCookie()
{
    cancelBiliQrLogin();
    emit biliCookieRequested({}, true);
}

void BackendRuntime::audioCacheUsage(std::function<void(qint64)> reply)
{
    const auto id = ++m_audioRequest;
    m_audioReplies.insert(id, std::move(reply));
    emit audioCacheRequested(id, 0, 0);
}

void BackendRuntime::clearAudioCache(std::function<void(qint64)> reply)
{
    const auto id = ++m_audioRequest;
    m_audioReplies.insert(id, std::move(reply));
    emit audioCacheRequested(id, 1, 0);
}

void BackendRuntime::setAudioCacheCapacity(qint64 bytes) { emit audioCacheRequested(0, 2, bytes); }

void BackendRuntime::audioCacheDelivered(quint64 id, qint64 bytes)
{
    if (auto reply = m_audioReplies.take(id))
        reply(bytes);
}

BackendRuntime::~BackendRuntime()
{
    delete m_resourceQueries; // facade/cache must outlive their explicit composition
    m_resourceQueries = nullptr;
    if (m_state)
        m_listening
            ->finishHistoryForStorage(); // final observed total before deleting the Core owner
    delete m_listening; // injected source and facade must outlive the listening session
    m_listening = nullptr;
    delete m_fm;
    m_fm = nullptr;
    m_facade->close();
}

} // namespace cirrus::runtime

#include "backend_runtime.moc"
