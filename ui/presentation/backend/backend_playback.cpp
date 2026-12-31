#include "backend_playback.h"
#include "logging/log.h"

#include "app_settings.h"
#include "backend_mapping.h"
#include "music_requests.h"
#include "notice.h"
#include "qr_image.h"

#include "application/backend/backend_facade.h"
#include "application/playback/listening_session.h"
#include "infrastructure/cache/cached_music_query_service.h"
#include "infrastructure/runtime/backend_runtime.h"
#include "infrastructure/storage/listening_state_service.h"

#include <QSet>
#include <QSettings>
#include <QTimer>

#include <algorithm>
#include <utility>

namespace cirrus::ui
{
namespace
{

using application::ListeningSession;
using domain::PlaybackState;

// Positions within this of the clock's extrapolation don't notify.
constexpr qint64 kDriftMs = 150;
// Details kept of songs that played.
constexpr qsizetype kDetailsKept = 256;
// While playing, where it is gets saved this often (and on pause, a new song, a stop).
constexpr qint64 kSavePositionMs = 5000;

// Where the account's queue was, for when it comes back at the next start: the backend
// saves the queue but not the position (integration.md §6 D7).
QString positionKey(const QString& account)
{
    return QStringLiteral("playback/position/") +
           (account.isEmpty() ? QStringLiteral("guest") : account);
}

// The details of the podcast voices in the account's queue (BackendPlayback::loadVoices).
QString voicesKey(const QString& account)
{
    return QStringLiteral("playback/voices/") +
           (account.isEmpty() ? QStringLiteral("guest") : account);
}

// A voice shown with only its key (its details unknown).
SongInfo bareVoice(const QString& key)
{
    SongInfo info;
    info.key = key;
    info.voice = true;
    return info;
}

// Where the account's queue entries came from (BackendPlayback::originOf).
QString originsKey(const QString& account)
{
    return QStringLiteral("playback/origins/") +
           (account.isEmpty() ? QStringLiteral("guest") : account);
}

// Where a song came from, as the backend keeps it for the local statistics
// (domain::PlayOrigin): a chart is a playlist; search keywords stay here (reports only).
// Always valid: the backend refuses a queue with an invalid origin.
domain::PlayOrigin storedOrigin(const PlayOrigin& origin)
{
    using Kind = domain::PlayOriginKind;
    QString name = origin.name;
    name.remove(QChar::Null);
    if (name.size() > 256) {
        name.truncate(256);
        if (name.back().isHighSurrogate())
            name.chop(1);
    }
    if (!name.isValidUtf16())
        name.clear();
    const auto named = [&](Kind kind) {
        return domain::validMusicId(origin.id) ? domain::PlayOrigin{kind, origin.id, name}
                                               : domain::PlayOrigin{Kind::Other, {}, {}};
    };
    switch (origin.kind) {
    case playback::FromPlaylist:
    case playback::FromChart:
        return named(Kind::Playlist);
    case playback::FromAlbum:
        return named(Kind::Album);
    case playback::FromArtist:
        return named(Kind::Artist);
    case playback::FromRanking:
        return named(Kind::Ranking);
    case playback::FromDaily:
        return {Kind::DailySongs, {}, {}};
    case playback::FromSearch:
        return {Kind::Search, {}, {}};
    case playback::FromRecent:
        return {Kind::Recent, {}, {}};
    case playback::FromSong:
        return {Kind::Other, {}, {}};
    default:
        return {};
    }
}

// Where a voice is from, as the backend keeps it (the reports name the podcast): its
// podcast, or none when unknown.
domain::PlayOrigin podcastOrigin(const SongInfo& voice)
{
    if (!domain::validMusicId(voice.albumKey))
        return {};
    auto origin = storedOrigin(PlayOrigin{playback::FromAlbum, voice.albumKey, voice.albumTitle});
    origin.kind = domain::PlayOriginKind::Podcast; // the name made safe as an album's
    return origin;
}

domain::AudioQuality quality()
{
    const int value = AppSettings().audioQuality();
    return domain::AudioQuality(
        std::clamp(value, int(domain::AudioQuality::Standard), int(domain::AudioQuality::HiRes)));
}

failure::Kind kindOf(domain::PlaybackError error)
{
    using domain::PlaybackError;
    switch (error) {
    case PlaybackError::Network:
    case PlaybackError::Expired:
        return failure::Network;
    case PlaybackError::Timeout:
        return failure::Timeout;
    case PlaybackError::RateLimited:
        return failure::RateLimited;
    case PlaybackError::InvalidRequest:
        return failure::Invalid;
    case PlaybackError::Unavailable:
    case PlaybackError::NeedPermission:
    case PlaybackError::ProtocolKeyMissing:
    case PlaybackError::InvalidResponse:
    case PlaybackError::UnsafeSource:
    case PlaybackError::TooLarge:
    case PlaybackError::UnsupportedFormat:
    case PlaybackError::Decode:
        return failure::Rejected;
    case PlaybackError::StaleContext:
    case PlaybackError::Canceled:
    case PlaybackError::Storage:
    case PlaybackError::NoOutput:
        break;
    }
    return failure::Unknown;
}

playback::Status statusOf(const domain::PlaybackSnapshot& play)
{
    switch (play.state) {
    case PlaybackState::Empty:
        return playback::Empty;
    case PlaybackState::Resolving:
    case PlaybackState::Loading:
        return playback::Loading;
    case PlaybackState::Ready:
        // Loaded; playing starts unless it was paused meanwhile.
        return play.intent == domain::TransportIntent::Play ? playback::Loading : playback::Paused;
    case PlaybackState::Playing:
        return playback::Playing;
    case PlaybackState::Paused:
        return playback::Paused;
    case PlaybackState::Ended:
        return playback::Ended;
    case PlaybackState::Failed:
        return playback::Failed;
    }
    return playback::Empty;
}

// Where the snapshot's clock is at `now`.
qint64 positionAt(const PlaybackSnapshot& s, qint64 now)
{
    const qint64 at = s.positionMs + qint64(double(now - s.positionAt) * s.rate);
    return s.durationMs >= 0 ? std::min(at, s.durationMs) : at;
}

QString timelineOf(const domain::PlaybackSourceSelection& source)
{
    // A Bilibili page has the same clock across its audio tracks/quality levels.
    if (source.bili)
        return QStringLiteral("bili:") + source.bili->bvid + u':' + source.bili->cid;
    return QStringLiteral("netease:") + source.song.value;
}

std::optional<qint64> restoredSeekTarget(const domain::PlaybackSnapshot& play, qint64 songMs)
{
    if (!play.seekable || !play.durationMs ||
        (play.state != PlaybackState::Ready && play.state != PlaybackState::Playing &&
         play.state != PlaybackState::Paused))
        return std::nullopt;
    const qint64 mediaMs = songMs - (play.preview ? play.preview->startMs : 0);
    // Keep the existing end margin; a saved point before this preview starts needs no seek.
    return std::min(mediaMs, *play.durationMs - 1000);
}

playback::Provider providerOfTimeline(const QString& timeline)
{
    return timeline.startsWith(QLatin1StringView("bili:")) ? playback::Bilibili : playback::Netease;
}

// Everything but the clock; `current` by key (its details notify on their own).
bool sameState(const PlaybackSnapshot& a, const PlaybackSnapshot& b)
{
    const auto failureKind = [](const PlaybackSnapshot& s) {
        return s.failure ? int(s.failure->kind) : -1;
    };
    return a.status == b.status && a.provider == b.provider && a.generation == b.generation &&
           a.current.key == b.current.key &&
           failureKind(a) == failureKind(b) && a.rate == b.rate && a.durationMs == b.durationMs &&
           a.seekable == b.seekable && a.previewStartMs == b.previewStartMs &&
           a.volume == b.volume && a.order == b.order && a.repeat == b.repeat &&
           a.canNext == b.canNext && a.canPrevious == b.canPrevious && a.mode == b.mode &&
           a.fmWaiting == b.fmWaiting && a.queue == b.queue && a.queueIndex == b.queueIndex &&
           a.heartbeat == b.heartbeat && a.heartbeatLoading == b.heartbeatLoading &&
           a.heartbeatTries == b.heartbeatTries && a.skips == b.skips &&
           a.currentPlaylist == b.currentPlaylist && a.recommended == b.recommended;
}

std::optional<LyricTrack> trackOf(const domain::LyricTrack& track)
{
    if (track.availability != domain::LyricAvailability::Present)
        return std::nullopt;
    LyricTrack out;
    switch (track.timing) {
    case domain::LyricTiming::PlainText:
        out.timing = LyricTrack::PlainText;
        break;
    case domain::LyricTiming::Lines:
        out.timing = LyricTrack::Lines;
        break;
    case domain::LyricTiming::Words:
        out.timing = LyricTrack::Words;
        break;
    }
    out.offsetMs = track.providerOffsetMs;
    out.lines.reserve(track.lines.size());
    for (const auto& line : track.lines) {
        LyricLine l{line.startMs.value_or(-1), line.endMs.value_or(-1), line.text, {}};
        l.words.reserve(line.words.size());
        for (const auto& word : line.words)
            l.words.append({word.startMs, word.startMs + word.durationMs, word.text});
        out.lines.append(std::move(l));
    }
    return out;
}

LanguageLyrics languageOf(const domain::LyricVersions& versions)
{
    return {trackOf(versions.standard), trackOf(versions.enhanced)};
}

QString lyricDocumentKey(const domain::SongLyrics& lyrics)
{
    if (const auto& bili = lyrics.biliSubtitle)
        return QStringLiteral("bili:") + bili->bvid + u':' + bili->cid;
    return QStringLiteral("netease:") + lyrics.song.value;
}

SongLyrics lyricsOf(const domain::SongLyrics& lyrics)
{
    return {languageOf(lyrics.original), languageOf(lyrics.translation),
            languageOf(lyrics.romanization), lyrics.providerNoLyric.value_or(false),
            lyrics.instrumental.value_or(false), lyricDocumentKey(lyrics)};
}

template <class T> Request replyLater(QObject* context, Reply<T> reply, Outcome<T> outcome)
{
    auto alive = std::make_shared<bool>(true);
    QTimer::singleShot(0, context, [alive, reply = std::move(reply), outcome = std::move(outcome)] {
        if (*alive)
            reply(outcome);
    });
    return Request([alive] { *alive = false; });
}

} // namespace

BackendPlayback::BackendPlayback(runtime::BackendRuntime& runtime, CatalogSource& catalog,
                                 QObject* parent)
    : QObject(parent), m_runtime(runtime), m_requests(new MusicRequests(runtime.facade(), this)),
      m_session(&runtime.listening()), m_facade(&runtime.facade()), m_catalog(catalog)
{
    connect(&runtime, &runtime::BackendRuntime::biliAccountChanged, this, [this] {
        if (m_biliChanged)
            m_biliChanged();
    });
    connect(&runtime, &runtime::BackendRuntime::biliCookieSaveRejected, this, [this] {
        if (m_notice)
            m_notice(noticed("bilibili.cookie_save_failed", tr("保存失败")));
    });
    connect(&runtime, &runtime::BackendRuntime::biliQrChanged, this,
            [this](const domain::BiliQrState& state) {
                using Phase = domain::BiliQrPhase;
                switch (state.phase) {
                case Phase::Idle:
                case Phase::Loading:
                case Phase::SignedIn:
                    m_biliQr.phase = account::NoQr;
                    break;
                case Phase::WaitingForScan:
                    m_biliQr.phase = account::WaitingForScan;
                    break;
                case Phase::WaitingForConfirmation:
                    m_biliQr.phase = account::WaitingForConfirmation;
                    break;
                case Phase::Confirming:
                    m_biliQr.phase = account::Confirming;
                    break;
                case Phase::Expired:
                    m_biliQr.phase = account::QrExpired;
                    break;
                case Phase::Failed:
                    m_biliQr.phase = account::QrFailed;
                    break;
                }
                m_biliQr.image = loginQrImage(state.loginUrl);
                ++m_biliQr.serial;
                m_biliQr.error.clear();
                switch (state.error) {
                case domain::BiliQrError::None:
                    break;
                case domain::BiliQrError::Network:
                    m_biliQr.error = tr("网络连接或登录校验失败，请刷新二维码");
                    break;
                case domain::BiliQrError::Protocol:
                    m_biliQr.error = tr("登录服务返回异常，请刷新二维码");
                    break;
                case domain::BiliQrError::RiskControl:
                    m_biliQr.error = tr("Bilibili 暂时限制了登录请求，请稍后再试");
                    break;
                case domain::BiliQrError::Rejected:
                    m_biliQr.error = tr("扫码授权已失效，请刷新二维码重新登录");
                    break;
                case domain::BiliQrError::Storage:
                    m_biliQr.error = tr("无法保存登录凭据，请检查系统密钥环");
                    break;
                case domain::BiliQrError::Busy:
                    m_biliQr.error = tr("账号操作正在完成，请稍后刷新二维码");
                    break;
                }
                if (state.phase == Phase::WaitingForScan && m_biliQr.image.isNull()) {
                    m_runtime.cancelBiliQrLogin();
                    m_biliQr.phase = account::QrFailed;
                    m_biliQr.error = tr("无法生成二维码，请刷新");
                }
                if (m_biliQrChanged)
                    m_biliQrChanged();
            });
    const auto changed = [this] { update(); };
    connect(m_session, &ListeningSession::queueChanged, this, [this] {
        rememberBefore();
        update();
    });
    connect(m_session, &ListeningSession::playbackChanged, this, changed);
    connect(m_session, &ListeningSession::fmChanged, this, changed);
    connect(m_session, &ListeningSession::failureStreakExceeded, this, [this] {
        if (m_notice)
            m_notice(noticed("playback.failure_streak", tr("多首歌曲无法播放，已停止")));
    });
    connect(m_session, &ListeningSession::failureSkipped, this, [this](bool stopped) {
        ++m_skips;
        m_skipStopped = stopped;
        update();
    });
    // A session change retires the queue and playback.
    connect(&runtime.facade(), &application::BackendFacade::sessionChanged, this,
            [this](const domain::SessionSnapshot&) {
                cancelHeartbeat(); // a mix belongs to the account that requested it
                applyVolume();     // set before the backend could take it (startup)
                applyNormalization();
                applyTransition();
                update();
            });
    connect(&runtime.facade(), &application::BackendFacade::stateChanged, this, [this] {
        applyNormalization();
        applyTransition();
        update();
    });
    // A sign-in goes through several session changes in a row: resume once it has
    // settled for a moment, not at a Guest phase between them.
    m_resume.setSingleShot(true);
    m_resume.setInterval(500);
    connect(&m_resume, &QTimer::timeout, this, [this] {
        if (!canResume())
            return;
        m_kept->resume = false;
        replay(m_kept->index);
    });
    if (!runtime.listeningState())
        m_started = true; // no queue to wait for
    // The last queue comes back at startup; played on when the user wants that.
    if (auto* state = runtime.listeningState())
        connect(state, &storage::ListeningStateService::queueRestored, this, [this](bool applied) {
            const bool first = !m_started;
            m_started = true;
            if (m_pendingNow) {
                schedulePending(); // instead of resuming
                return;
            }
            if (applied && first && AppSettings().resumeOnStart())
                QMetaObject::invokeMethod(
                    this,
                    [this] {
                        if (!m_live && !m_kept)
                            playPause();
                    },
                    Qt::QueuedConnection);
        });
}

BackendPlayback::~BackendPlayback() = default;

void BackendPlayback::update()
{
    if (!m_session)
        return;
    const ListeningSession& session = *m_session;
    const auto play = session.playback();
    const qint64 now = playback::now();
    const bool newLoad = !(play.token == m_load);
    const bool live = play.state != PlaybackState::Empty || session.waitingForFm();
    if (!live && m_live) {
        keep(now);
        m_timeline.clear();
        m_pendingSeek.reset();
    }
    m_live = live;
    if (live) {
        m_kept.reset();
        m_started = true;
    }

    PlaybackSnapshot next;
    // A Personal FM restored at startup shows as one; it plays on with resumeFm().
    const bool restoredFm = session.restoredFm();
    next.mode = session.mode() == domain::ListeningMode::PersonalFm || restoredFm
                    ? playback::PersonalFm
                    : playback::Queue;
    next.fmWaiting = session.waitingForFm();
    loadVoices();
    QString currentKey = play.song.value;
    m_queueVoices.clear();
    if (next.mode == playback::Queue) {
        const auto queue = session.queue();
        // A voice's key is its own, not its track's.
        QHash<QUuid, const domain::QueueEntry*> byId;
        for (const auto& entry : queue.entries)
            byId.insert(entry.id, &entry);
        m_entries = session.playOrder();
        for (const QUuid& id : std::as_const(m_entries)) {
            const auto* entry = byId.value(id);
            const bool voice = entry && !entry->program.value.isEmpty();
            next.queue.append(!entry  ? QString()
                              : voice ? entry->program.value
                                      : entry->song.value);
            m_queueVoices.append(voice);
            if (voice)
                next.voices.append(
                    m_voices.value(entry->program.value, bareVoice(entry->program.value)));
            if (voice && id == queue.active && entry->song == play.song)
                currentKey = entry->program.value;
            next.recommended.append(entry &&
                                    entry->origin.kind == domain::PlayOriginKind::Heartbeat);
            if (entry && id == queue.active &&
                (entry->origin.kind == domain::PlayOriginKind::Playlist ||
                 entry->origin.kind == domain::PlayOriginKind::Heartbeat))
                next.currentPlaylist = entry->origin.id;
        }
        next.heartbeat = queue.heartbeat.has_value();
        next.queueIndex = int(m_entries.indexOf(queue.active));
        next.order =
            queue.order == domain::QueueOrder::Shuffle ? playback::Shuffle : playback::Sequential;
        next.repeat = queue.repeat == domain::QueueRepeat::All   ? playback::RepeatAll
                      : queue.repeat == domain::QueueRepeat::One ? playback::RepeatOne
                                                                 : playback::RepeatOff;
    } else {
        // Its songs so far, oldest first; the one playing (or the last, while the next is
        // fetched) current.
        const auto songs = restoredFm ? session.queue() : session.fmQueue();
        m_entries.clear();
        for (const auto& entry : songs.entries) {
            m_entries.append(entry.id);
            next.queue.append(entry.song.value);
            m_queueVoices.append(false);
        }
        next.queueIndex = int(m_entries.indexOf(songs.active));
        // The queue's modes stay for when it comes back.
        next.order = m_state.order;
        next.repeat = m_state.repeat;
    }

    next.generation = play.token.generation;
    next.provider =
        play.provider == domain::SourceProvider::Bilibili ? playback::Bilibili : playback::Netease;
    next.heartbeatLoading = m_heartbeatAsk.has_value();
    next.heartbeatTries = m_heartbeatTries;
    next.heartbeatFailed = m_heartbeatFailed;
    next.skips = m_skips;
    next.skipStopped = m_skipStopped;

    next.status = statusOf(play);
    if (next.status == playback::Empty && next.fmWaiting)
        next.status = session.fmBlocked() ? playback::Ended : playback::Loading;
    if (next.status == playback::Failed && play.failure)
        next.failure = Failure{kindOf(play.failure->error), std::nullopt};
    next.current = currentKey != play.song.value ? m_voices.value(currentKey, bareVoice(currentKey))
                                                 : songInfo(currentKey);
    if (next.fmWaiting && session.fmBlocked() && next.queueIndex >= 0) {
        next.current = songInfo(next.queue.at(next.queueIndex));
        next.provider = m_state.provider;
    }
    next.durationMs = play.durationMs.value_or(-1);
    next.seekable = play.seekable;
    next.previewStartMs = play.preview ? play.preview->startMs : -1;
    next.volume = m_volume.value_or(play.volumeLinear.value_or(m_state.volume));
    // The player's reported volume isn't the user's (it was set before the backend could
    // take it): set it again, once per load.
    if (m_volume && play.volumeLinear && std::abs(*play.volumeLinear - *m_volume) > 1e-3 &&
        !(m_volumeFixed == play.token)) {
        m_volumeFixed = play.token;
        applyVolume();
    }

    // The clock: the session's base when it moved, else where ours is now.
    next.rate = next.status == playback::Playing ? 1 : 0;
    const bool newPosition = newLoad || play.positionRevision != m_positionRevision;
    if (newPosition) {
        next.positionMs = play.positionMs;
        next.positionAt = newLoad ? now : session.positionObservedAtMs().value_or(now);
    } else {
        next.positionMs = positionAt(m_state, now);
        next.positionAt = now;
    }
    m_load = play.token;
    m_positionRevision = play.positionRevision;

    if (!live && m_kept)
        showKept(next, now);
    else if (!live && (next.mode == playback::Queue || restoredFm) && next.queueIndex >= 0)
        showRestored(next, now);
    if (restoredFm) {
        next.canNext = true; // the next of its songs, or a new one
        next.canPrevious = next.queueIndex > 0;
    } else if (next.mode == playback::PersonalFm) {
        next.canNext = session.canGoNext();
        next.canPrevious = session.canGoPrevious();
    } else {
        // By play order (next(), previous()), not the session's history.
        const bool wraps = next.repeat != playback::RepeatOff && next.queue.size() > 1;
        next.canNext = live ? session.canGoNext()
                            : next.queueIndex + 1 < next.queue.size() || wraps ||
                                  (next.queueIndex < 0 && !next.queue.isEmpty());
        next.canPrevious = next.queueIndex > 0 || (next.queueIndex == 0 && wraps);
    }

    if (live) {
        m_timeline = selectedTimeline(play);
        seekWhereKept(currentKey, m_timeline, play);
        savePosition(next, m_timeline, now, false);
    } else if (canResume() && !m_resume.isActive())
        m_resume.start();
    schedulePending();

    const bool changed = m_detailsArrived || !sameState(m_state, next) ||
                         std::abs(positionAt(m_state, now) - positionAt(next, now)) > kDriftMs;
    m_detailsArrived = false;
    m_state = std::move(next);
    if (changed)
        notify();

    // The clock filters regular position updates. Notify just the bars on those ticks,
    // without making every binding to Player (or the queue) wake up.
    if (m_spectrumHandler) {
        const bool playing = play.state == PlaybackState::Playing &&
                             play.intent == domain::TransportIntent::Play;
        const auto levels = playing ? play.spectrum : domain::PlaybackSpectrum{};
        // Queue or metadata changes must not resurrect a cached frame on reopening.
        if (levels != m_spectrum && (newPosition || levels == domain::PlaybackSpectrum{})) {
            m_spectrum = levels;
            QList<qreal> values;
            if (playing) {
                values.reserve(qsizetype(levels.size()));
                for (const auto level : levels)
                    values.append(level / 255.0);
            }
            m_spectrumHandler(std::move(values)); // empty on pause: retire the springs too
        }
    }
}

SongInfo BackendPlayback::songInfo(const QString& key)
{
    if (key.isEmpty())
        return {};
    const auto known = m_details.constFind(key);
    if (known != m_details.cend())
        return *known;
    fetchDetails(key);
    SongInfo info;
    info.key = key;
    return info;
}

void BackendPlayback::keep(qint64 now)
{
    // The backend stopped it: a session change (signing in or out) retires the queue and
    // stops playback. Keep where it was, and play on once the change is over if it was
    // playing. The user removed the last song: keep that song, from its start. The user
    // cleared the queue: nothing to keep.
    if (m_clearing)
        return;
    Kept kept;
    kept.current = m_state.current;
    kept.timeline = m_timeline;
    kept.durationMs = m_state.durationMs;
    kept.previewStartMs = m_state.previewStartMs;
    if (!m_removing && m_state.heartbeat && m_before) {
        // Out of 心动模式 on a session change: the queue from before it (§7.4).
        kept.keys = m_before->keys;
        kept.index = m_before->index;
        kept.origins = m_before->origins;
        kept.voices = m_before->voices;
    } else if (!m_removing) {
        kept.keys = m_state.queue;
        kept.index = m_state.queueIndex;
        for (qsizetype i = 0; i < kept.keys.size(); ++i) {
            kept.origins.append(i < m_entries.size() ? m_origins.value(m_entries.at(i))
                                                     : PlayOrigin{});
            kept.voices.append(m_queueVoices.value(i));
        }
    }
    if (!m_removing) {
        const bool returning = m_pendingSeek && m_pendingSeek->token == m_load &&
                               m_pendingSeek->key == kept.current.key;
        if (returning) { // stopped again before getting back there
            kept.timeline = m_pendingSeek->timeline;
            kept.songPositionMs = m_pendingSeek->songMs;
        } else if (!kept.timeline.isEmpty()) {
            kept.songPositionMs = positionAt(m_state, now) +
                                  std::max<qint64>(m_state.previewStartMs, 0);
        }
        kept.resume = m_state.status == playback::Playing || m_state.status == playback::Loading;
    }
    if (!kept.current.key.isEmpty())
        m_kept = std::move(kept);
    savePosition(m_state, m_timeline, now, true);
}

void BackendPlayback::savePosition(const PlaybackSnapshot& state, const QString& timeline,
                                   qint64 now, bool stopped)
{
    // Stopped by a session change, the session is already another one's.
    if (!stopped && settled())
        m_positionAccount = m_facade->snapshot().accountId;
    const QString& key = state.current.key;
    if (key.isEmpty() || timeline.isEmpty() || (!stopped && !settled()))
        return;
    // Ready, pause and shutdown can all observe the initial clock after the seek was
    // sent but before it took effect. Leave the stored position alone until then.
    if (m_pendingSeek && m_pendingSeek->token == m_load && m_pendingSeek->key == key &&
        m_pendingSeek->timeline == timeline)
        return;
    const bool due = stopped || key != m_savedKey || timeline != m_savedTimeline ||
                     state.status != m_savedStatus || now - m_savedAt >= kSavePositionMs;
    if (!due || state.status == playback::Loading || state.status == playback::Failed)
        return;
    const qint64 songMs = state.status == playback::Ended
                              ? 0
                              : positionAt(state, now) + std::max<qint64>(state.previewStartMs, 0);
    m_savedKey = key;
    m_savedTimeline = timeline;
    m_savedStatus = state.status;
    m_savedAt = now;
    QSettings().setValue(positionKey(m_positionAccount),
                         QVariantMap{{QStringLiteral("song"), key},
                                     {QStringLiteral("timeline"), timeline},
                                     {QStringLiteral("positionMs"), songMs},
                                     {QStringLiteral("durationMs"), state.durationMs},
                                     {QStringLiteral("previewStartMs"), state.previewStartMs}});
}

std::optional<BackendPlayback::Saved> BackendPlayback::saved(const QString& songKey) const
{
    if (!m_facade)
        return std::nullopt;
    const QVariantMap map = QSettings().value(positionKey(m_facade->snapshot().accountId)).toMap();
    // Older fork versions stored only the song key. Both sources could have
    // written that position, so leave the queue intact but do not guess a clock.
    const auto timeline = map.value(QStringLiteral("timeline")).toString();
    if (map.value(QStringLiteral("song")).toString() != songKey || timeline.isEmpty())
        return std::nullopt;
    return Saved{timeline, std::max<qint64>(map.value(QStringLiteral("positionMs")).toLongLong(), 0),
                 map.value(QStringLiteral("durationMs"), -1).toLongLong(),
                 map.value(QStringLiteral("previewStartMs"), -1).toLongLong()};
}

void BackendPlayback::showRestored(PlaybackSnapshot& next, qint64 now)
{
    // The queue came back at startup (the backend never plays it by itself): the song it
    // was on, paused where it was, as long as it was then (a preview's).
    next.current = m_queueVoices.value(next.queueIndex)
                       ? m_voices.value(next.queue.at(next.queueIndex),
                                        bareVoice(next.queue.at(next.queueIndex)))
                       : songInfo(next.queue.at(next.queueIndex));
    next.status = playback::Paused;
    next.failure.reset();
    const auto last = saved(next.current.key);
    if (last)
        next.provider = providerOfTimeline(last->timeline);
    next.durationMs = last && last->durationMs > 0 ? last->durationMs : next.current.durationMs;
    next.previewStartMs = last ? last->previewStartMs : -1;
    next.seekable = last && next.durationMs > 0;
    next.positionMs =
        last ? std::max<qint64>(last->songMs - std::max<qint64>(next.previewStartMs, 0), 0) : 0;
    if (next.durationMs > 0)
        next.positionMs = std::min(next.positionMs, next.durationMs);
    next.positionAt = now;
    next.rate = 0;
}

void BackendPlayback::playRestored()
{
    const QUuid active = m_session ? m_session->queue().active : QUuid();
    if (active.isNull())
        return;
    const QString key = m_state.current.key;
    const auto last = saved(key);
    m_pendingSeek.reset();
    const bool accepted = m_session->restoredFm() ? m_session->resumeFm(active, quality())
                                                  : m_session->select(active);
    if (accepted && last)
        rememberSeek(key, last->timeline, last->songMs);
}

bool BackendPlayback::resumeRestoredFm(int step)
{
    if (!m_session || !m_session->restoredFm())
        return false;
    const int row = m_state.queueIndex + step;
    if (step < 0 && row < 0)
        return true; // nothing before the first
    m_pendingSeek.reset();
    m_session->resumeFm(row >= 0 && row < m_entries.size() ? m_entries.at(row) : QUuid(),
                        quality());
    return true;
}

void BackendPlayback::showKept(PlaybackSnapshot& next, qint64 now)
{
    Kept& kept = *m_kept;
    if (kept.current.title.isEmpty()) // its details may have come since
        kept.current = kept.current.voice
                           ? m_voices.value(kept.current.key, bareVoice(kept.current.key))
                           : songInfo(kept.current.key);
    next.status = kept.songPositionMs > 0 || kept.resume ? playback::Paused : playback::Ended;
    next.failure.reset();
    next.current = kept.current;
    next.provider = providerOfTimeline(kept.timeline);
    next.generation = 0;
    next.durationMs = kept.durationMs;
    next.previewStartMs = kept.previewStartMs;
    next.seekable = !kept.timeline.isEmpty() && kept.durationMs > 0;
    next.positionMs =
        std::max<qint64>(kept.songPositionMs - std::max<qint64>(kept.previewStartMs, 0), 0);
    next.positionAt = now;
    next.rate = 0;
    // Over a queue the backend restored for the account signed in to meanwhile: what
    // was just playing stays.
    if (next.mode == playback::Queue) {
        next.queue = kept.keys;
        next.queueIndex = kept.index;
        next.recommended.clear();
        next.heartbeat = false;
        next.currentPlaylist.clear();
        m_queueVoices = kept.voices;
        next.voices.clear();
        for (qsizetype i = 0; i < kept.keys.size(); ++i)
            if (kept.voices.value(i))
                next.voices.append(m_voices.value(kept.keys.at(i), bareVoice(kept.keys.at(i))));
    }
}

bool BackendPlayback::canResume() const
{
    return !m_live && m_kept && m_kept->resume && settled() && m_session;
}

bool BackendPlayback::settled() const
{
    if (!m_facade || m_facade->state() != application::BackendState::Ready)
        return false;
    const auto phase = m_facade->snapshot().phase;
    return phase == domain::SessionPhase::Guest || phase == domain::SessionPhase::Authenticated;
}

void BackendPlayback::replay(int index)
{
    if (!m_session || !m_kept)
        return;
    // startQueue can synchronously replace the snapshot and retire m_kept.
    const Kept kept = *m_kept;
    m_pendingSeek.reset();
    if (kept.keys.isEmpty()) {
        if (startQueue({kept.current.key}, 0, {}, {kept.current.voice}))
            rememberSeek(kept.current.key, kept.timeline, kept.songPositionMs);
        return;
    }
    index = std::clamp(index, 0, int(kept.keys.size()) - 1);
    if (startQueue(kept.keys, index, kept.origins, kept.voices) && index == kept.index)
        rememberSeek(kept.current.key, kept.timeline, kept.songPositionMs);
}

void BackendPlayback::rememberSeek(const QString& key, const QString& timeline, qint64 songMs)
{
    if (timeline.isEmpty() || songMs <= 0 || !m_session || m_state.current.key != key)
        return;
    const auto play = m_session->playback();
    if (!play.token.generation || play.token != m_load)
        return;
    m_pendingSeek = PendingSeek{play.token, key, timeline, songMs, false, std::nullopt};
    seekWhereKept(key, m_timeline, play);
}

QString BackendPlayback::selectedTimeline(const domain::PlaybackSnapshot& play) const
{
    const auto source = m_facade ? m_facade->playbackSource(play.token.generation) : std::nullopt;
    return source && source->token == play.token && source->provider == play.provider &&
                   source->song == play.song
               ? timelineOf(*source)
               : QString{};
}

void BackendPlayback::seekWhereKept(const QString& key, const QString& timeline,
                                    const domain::PlaybackSnapshot& play)
{
    if (!m_pendingSeek)
        return;
    auto& pending = *m_pendingSeek;
    if (play.token != pending.token || key != pending.key ||
        (!timeline.isEmpty() && pending.timeline != timeline) ||
        play.state == PlaybackState::Empty) {
        m_pendingSeek.reset();
        return;
    }
    if (auto& dispatched = pending.dispatched; dispatched) {
        if (play.seekRevision > dispatched->seekRevision) {
            dispatched->seekRevision = play.seekRevision;
            // The coordinator clamps a manual seek to the last millisecond of the media.
            if (timeline == pending.timeline && play.durationMs &&
                play.positionMs == std::min(dispatched->targetMs,
                                            std::max<qint64>(0, *play.durationMs - 1))) {
                m_pendingSeek.reset();
                m_savedKey.clear(); // the confirmed position is due now
            }
        }
        return;
    }
    if (timeline.isEmpty() || pending.dispatchScheduled)
        return;
    const auto target = restoredSeekTarget(play, pending.songMs);
    if (!target)
        return;
    if (*target <= 0) {
        m_pendingSeek.reset(); // the mapped position does not require a seek
        return;
    }
    pending.dispatchScheduled = true;
    QMetaObject::invokeMethod(
        this, [this, token = play.token] { dispatchKeptSeek(token); }, Qt::QueuedConnection);
}

void BackendPlayback::dispatchKeptSeek(domain::LoadToken token)
{
    if (!m_pendingSeek || m_pendingSeek->token != token || !m_pendingSeek->dispatchScheduled ||
        m_pendingSeek->dispatched)
        return;
    auto& pending = *m_pendingSeek;
    pending.dispatchScheduled = false;
    if (!m_session || !settled() || m_facade->playback().token != token)
        return;
    const auto play = m_session->playback();
    if (play.token != token || pending.key != m_state.current.key)
        return;
    // A selection may arrive before its playback snapshot. Process it through the same
    // timeline and persistence path instead of dispatching against a cached selection.
    const auto timeline = selectedTimeline(play);
    if (timeline.isEmpty())
        return;
    if (timeline != pending.timeline) {
        update();
        return;
    }
    const auto target = restoredSeekTarget(play, pending.songMs);
    if (!target || *target <= 0)
        return;
    // Mark it before submitting through the owner, which can notify synchronously.
    // Play/Pause changes transport intent, not this load or its position goal.
    pending.dispatchScheduled = true; // no second attempt on this load
    pending.dispatched = PendingSeek::Dispatched{*target, play.seekRevision};
    if (!m_session->seek(*target)) // refusal emits no command; leave the stored progress alone
        pending.dispatched.reset();
}

void BackendPlayback::fetchDetails(const QString& key)
{
    if (m_detailsKey == key)
        return; // asked (once per song, also when it failed)
    m_detailsKey = key;
    m_detailsRequest =
        m_catalog.songDetails({key}, [this](const Outcome<QList<SongInfo>>& outcome) {
            m_detailsRequest.release();
            if (!outcome.value)
                return;
            if (m_details.size() + outcome.value->size() > kDetailsKept)
                m_details.clear();
            for (const SongInfo& info : *outcome.value)
                m_details.insert(info.key, info);
            m_detailsArrived = true;
            update();
        });
}

void BackendPlayback::notify()
{
    if (m_notifyPending)
        return;
    m_notifyPending = true;
    QMetaObject::invokeMethod(
        this,
        [this] {
            m_notifyPending = false;
            if (m_changed)
                m_changed();
        },
        Qt::QueuedConnection);
}

QUuid BackendPlayback::entryAt(int index) const
{
    return index >= 0 && index < m_entries.size() ? m_entries.at(index) : QUuid();
}

void BackendPlayback::playSongs(const QStringList& keys, int index, const PlayOrigin& origin)
{
    startQueue(keys, index, QList<PlayOrigin>(keys.size(), origin));
}

void BackendPlayback::playVoices(const QStringList& keys, int index)
{
    startQueue(keys, index, {}, QList<bool>(keys.size(), true));
}

bool BackendPlayback::startQueue(const QStringList& keys, int index,
                                 const QList<PlayOrigin>& origins, const QList<bool>& voices)
{
    if (!m_session || index < 0 || index >= keys.size())
        return false;
    cancelHeartbeat(); // another queue now
    loadVoices();
    QList<domain::SongId> ids;
    QList<PlayOrigin> idOrigins;
    QList<domain::ProgramId> programs; // per id: the voice it is the track of, or none
    QList<domain::PlayOrigin> voiceOrigins;
    QHash<QString, SongInfo> voiceDetails;
    qsizetype start = -1;
    for (qsizetype i = 0; i < keys.size(); ++i) {
        const QString& key = keys.at(i);
        domain::SongId id{key};
        domain::ProgramId program;
        domain::PlayOrigin voiceOrigin;
        if (voices.value(i)) {
            // A voice plays its track (podcast-playback.md); one without is left out.
            auto info = m_voices.contains(key) ? std::optional(m_voices.value(key))
                                               : mapping::KnownVoices::find(key);
            if (!info || !domain::validMusicId(key) || !domain::validMusicId(info->trackKey))
                continue;
            id = domain::SongId{info->trackKey};
            program = {key};
            voiceOrigin = podcastOrigin(*info);
            voiceDetails.insert(key, *info);
        } else if (!domain::validMusicId(key))
            continue;
        if (i == index)
            start = ids.size();
        ids.append(id);
        idOrigins.append(origins.value(i));
        programs.append(program);
        voiceOrigins.append(voiceOrigin);
    }
    // What the user asked to play (docs/tasks/logging.md §8); the session logs the rest.
    const PlayOrigin origin = origins.value(index);
    log::info(lcUi, "player.play",
              {{"count", keys.size()},
               {"valid", ids.size()},
               {"index", index},
               {"origin", playback::Origin(origin.kind)},
               {"origin_id", origin.kind == playback::FromSearch
                                 ? QStringLiteral("len:%1").arg(origin.id.size())
                                 : origin.id}});
    if (start < 0)
        return false;
    // The backend's queue holds so many; keep those around the one chosen.
    constexpr qsizetype most = domain::MaximumSavedQueueEntries;
    if (ids.size() > most) {
        const qsizetype from = std::clamp<qsizetype>(start - most / 2, 0, ids.size() - most);
        ids = ids.mid(from, most);
        idOrigins = idOrigins.mid(from, most);
        programs = programs.mid(from, most);
        voiceOrigins = voiceOrigins.mid(from, most);
        start -= from;
    }
    loadOrigins(); // this account's, before replacing them
    QList<domain::PlayOrigin> stored;
    for (qsizetype i = 0; i < idOrigins.size(); ++i)
        stored.append(programs.at(i).value.isEmpty() ? storedOrigin(idOrigins.at(i))
                                                     : voiceOrigins.at(i));
    const bool anyVoice = !voiceDetails.isEmpty();
    if (!m_session->replaceQueue(ids, start, quality(), stored,
                                 anyVoice ? programs : QList<domain::ProgramId>{}) ||
        !m_session) {
        log::warn(lcUi, "player.play_refused");
        return false;
    }
    m_voices = std::move(voiceDetails); // the queue's, now
    saveVoices();
    // The new entries, in the order given.
    const auto entries = m_session->queue().entries;
    m_origins.clear();
    for (qsizetype i = 0; i < entries.size() && i < idOrigins.size(); ++i)
        if (idOrigins.at(i).kind != playback::NoOrigin)
            m_origins.insert(entries.at(i).id, idOrigins.at(i));
    saveOrigins();
    return true;
}

PlayOrigin BackendPlayback::originOf(QUuid entry)
{
    loadOrigins();
    return m_origins.value(entry);
}

void BackendPlayback::loadOrigins()
{
    const QString account = m_facade ? m_facade->snapshot().accountId : QString();
    if (m_originsLoaded && account == m_originsAccount)
        return;
    m_originsLoaded = true;
    m_originsAccount = account;
    m_origins.clear();
    const QVariantList groups = QSettings().value(originsKey(account)).toList();
    for (const QVariant& value : groups) {
        const QVariantMap group = value.toMap();
        const PlayOrigin origin{group.value(QStringLiteral("o")).toInt(),
                                group.value(QStringLiteral("i")).toString(),
                                group.value(QStringLiteral("n")).toString()};
        if (origin.kind <= playback::NoOrigin || origin.kind > playback::FromRanking)
            continue;
        for (const QString& entry : group.value(QStringLiteral("e")).toStringList())
            if (const QUuid id(entry); !id.isNull())
                m_origins.insert(id, origin);
    }
}

void BackendPlayback::loadVoices()
{
    const QString account = m_facade ? m_facade->snapshot().accountId : QString();
    if (m_voicesLoaded && account == m_voicesAccount)
        return;
    m_voicesLoaded = true;
    m_voicesAccount = account;
    m_voices.clear();
    for (const QVariant& value : QSettings().value(voicesKey(account)).toList()) {
        const QVariantMap map = value.toMap();
        SongInfo info = bareVoice(map.value(QStringLiteral("k")).toString());
        info.title = map.value(QStringLiteral("t")).toString();
        info.albumKey = map.value(QStringLiteral("a")).toString();
        info.albumTitle = map.value(QStringLiteral("n")).toString();
        info.coverKey = map.value(QStringLiteral("c")).toString();
        info.durationMs = map.value(QStringLiteral("d"), -1).toLongLong();
        info.serial = map.value(QStringLiteral("s"), -1).toInt();
        info.trackKey = map.value(QStringLiteral("r")).toString();
        if (domain::validMusicId(info.key))
            m_voices.insert(info.key, info);
    }
}

void BackendPlayback::saveVoices()
{
    QVariantList list;
    for (const SongInfo& info : std::as_const(m_voices))
        list.append(QVariantMap{{QStringLiteral("k"), info.key},
                                {QStringLiteral("t"), info.title},
                                {QStringLiteral("a"), info.albumKey},
                                {QStringLiteral("n"), info.albumTitle},
                                {QStringLiteral("c"), info.coverKey},
                                {QStringLiteral("d"), info.durationMs},
                                {QStringLiteral("s"), info.serial},
                                {QStringLiteral("r"), info.trackKey}});
    QSettings settings;
    if (list.isEmpty())
        settings.remove(voicesKey(m_voicesAccount));
    else
        settings.setValue(voicesKey(m_voicesAccount), list);
}

void BackendPlayback::saveOrigins() const
{
    // Grouped by origin: a queue usually has one.
    QList<std::pair<PlayOrigin, QStringList>> groups;
    for (auto it = m_origins.cbegin(); it != m_origins.cend(); ++it) {
        auto group = std::find_if(groups.begin(), groups.end(),
                                  [&](const auto& g) { return g.first == it.value(); });
        if (group == groups.end()) {
            groups.append({it.value(), {}});
            group = groups.end() - 1;
        }
        group->second.append(it.key().toString(QUuid::WithoutBraces));
    }
    QVariantList list;
    for (const auto& [origin, entries] : groups)
        list.append(QVariantMap{{QStringLiteral("o"), origin.kind},
                                {QStringLiteral("i"), origin.id},
                                {QStringLiteral("n"), origin.name},
                                {QStringLiteral("e"), entries}});
    QSettings settings;
    if (list.isEmpty())
        settings.remove(originsKey(m_originsAccount));
    else
        settings.setValue(originsKey(m_originsAccount), list);
}

void BackendPlayback::playPause()
{
    if (!m_session)
        return;
    ListeningSession& session = *m_session;
    const auto play = session.playback();
    log::info(
        lcUi, "player.play_pause",
        {{"state", play.state}, {"intent", play.intent}, {"kept", bool(m_kept)}, {"live", m_live}});
    switch (play.state) {
    case PlaybackState::Empty:
    case PlaybackState::Ended:
    case PlaybackState::Failed:
        // Again from the start (a failed one tries again), or on from where it was kept.
        if (session.mode() == domain::ListeningMode::PersonalFm && session.waitingForFm())
            session.resume();
        else if (m_kept)
            replay(m_kept->index);
        else if (play.state == PlaybackState::Empty && !session.queue().active.isNull())
            playRestored();
        else if (const QUuid active = session.queue().active; !active.isNull())
            session.select(active);
        else if (!m_entries.isEmpty())
            session.select(m_entries.first());
        return;
    default:
        if (play.intent == domain::TransportIntent::Play)
            session.pause();
        else
            session.resume();
    }
}

bool BackendPlayback::showingKept() const
{
    return m_kept && !m_live && m_state.mode == playback::Queue;
}

// The song `step` places from the current one in play order, wrapping with repeat.
int BackendPlayback::stepped(int step) const
{
    const int count = int(m_state.queue.size());
    int row = m_state.queueIndex + step;
    if (m_state.queueIndex < 0)
        row = step > 0 ? 0 : -1;
    if ((row < 0 || row >= count) && m_state.repeat != playback::RepeatOff && count > 1)
        row = (row + count) % count;
    return row >= 0 && row < count && row != m_state.queueIndex ? row : -1;
}

void BackendPlayback::next()
{
    if (!m_session)
        return;
    if (showingKept()) {
        if (const int row = stepped(1); row >= 0)
            replay(row);
        return;
    }
    if (resumeRestoredFm(1))
        return;
    m_session->next();
}

void BackendPlayback::previous()
{
    if (!m_session)
        return;
    ListeningSession& session = *m_session;
    if (resumeRestoredFm(-1))
        return;
    if (session.mode() == domain::ListeningMode::PersonalFm) {
        session.previous(); // the song before (on the first one, back to its start)
        return;
    }
    // The one before in play order, as the queue shows it, always (not back to the start
    // of this one first). The session's own previous goes back through what played, which
    // after starting mid-list is nothing.
    const int row = stepped(-1);
    if (row < 0)
        return;
    if (showingKept())
        replay(row);
    else if (const QUuid entry = entryAt(row); !entry.isNull())
        session.select(entry, false); // one that can't play stays: skipping it leads back here
}

void BackendPlayback::seek(qint64 positionMs)
{
    if (!m_session)
        return;
    positionMs = std::max<qint64>(positionMs, 0);
    if (m_kept && !m_live) {
        if (m_kept->timeline.isEmpty())
            return;
        m_kept->songPositionMs = positionMs + std::max<qint64>(m_kept->previewStartMs, 0);
        update();
        return;
    }
    if (!m_live && !m_state.current.key.isEmpty()) {
        // The restored queue: where play starts on the last known timeline.
        const auto last = saved(m_state.current.key);
        if (!last)
            return;
        PlaybackSnapshot at = m_state;
        at.positionMs = positionMs;
        at.positionAt = playback::now();
        at.rate = 0;
        m_savedKey.clear(); // due now
        savePosition(at, last->timeline, at.positionAt, false);
        update();
        return;
    }
    if (m_pendingSeek) {
        // A manual seek replaces the restore target, not the saved progress. The engine
        // may still be at zero (or confirm the original seek) until the new seek lands.
        const auto previous = *m_pendingSeek;
        m_pendingSeek->dispatched =
            PendingSeek::Dispatched{positionMs, m_session->playback().seekRevision};
        if (!m_session->seek(positionMs)) // refusal emits no command
            m_pendingSeek = previous;
        return;
    }
    m_session->seek(positionMs);
}

void BackendPlayback::playAt(int index)
{
    if (!m_session)
        return;
    if (showingKept()) {
        if (index >= 0 && index < m_state.queue.size())
            replay(index);
        return;
    }
    if (!m_live && index == m_state.queueIndex && !m_session->queue().active.isNull()) {
        playRestored(); // where it was
        return;
    }
    if (resumeRestoredFm(index - m_state.queueIndex))
        return;
    if (const QUuid entry = entryAt(index); !entry.isNull())
        m_session->select(entry);
}

void BackendPlayback::removeAt(int index)
{
    if (!m_session || index < 0 || index >= m_state.queue.size())
        return;
    if (showingKept()) {
        Kept& kept = *m_kept;
        kept.keys.removeAt(index);
        if (index < kept.index) {
            --kept.index;
        } else if (index == kept.index) {
            // The next one is the one kept now, from its start.
            if (kept.index >= kept.keys.size())
                kept.index = kept.keys.isEmpty() ? -1 : 0;
            kept.current = songInfo(kept.index >= 0 ? kept.keys.at(kept.index) : QString());
            kept.songPositionMs = 0;
            kept.timeline.clear();
            kept.durationMs = kept.current.durationMs;
            kept.previewStartMs = -1;
            if (kept.current.key.isEmpty())
                m_kept.reset();
        }
        update();
        return;
    }
    const QUuid entry = entryAt(index);
    const bool last = index == m_entries.size() - 1;
    const bool playing = index == m_state.queueIndex;
    m_removing = true; // a stop now is the user's
    const bool removed = !entry.isNull() && m_session->remove(entry);
    m_removing = false;
    if (!removed)
        return;
    // The session stops after the last one; go on with the first instead.
    if (playing && last && !m_entries.isEmpty() && m_entries.first() != entry)
        if (const auto order = m_session->playOrder(); !order.isEmpty())
            m_session->select(order.first());
}

bool BackendPlayback::addSongs(const QStringList& keys, bool next, const PlayOrigin& origin)
{
    if (!m_session || m_state.mode == playback::PersonalFm)
        return false;
    QList<domain::SongId> ids;
    QStringList valid;
    for (const QString& key : keys)
        if (domain::validMusicId(key)) {
            ids.append(domain::SongId{key});
            valid << key;
        }
    if (ids.isEmpty())
        return false;
    log::info(lcUi, "player.add",
              {{"count", ids.size()}, {"next", next}, {"origin", playback::Origin(origin.kind)}});
    if (m_state.queue.isEmpty()) {
        startQueue(valid, 0, QList<PlayOrigin>(valid.size(), origin));
        return true;
    }
    if (showingKept()) {
        // Held over a session change: into what plays on once it is over.
        Kept& kept = *m_kept;
        const qsizetype at = next ? kept.index + 1 : kept.keys.size();
        for (qsizetype i = 0; i < valid.size(); ++i) {
            kept.keys.insert(at + i, valid.at(i));
            kept.origins.insert(std::min(at + i, kept.origins.size()), origin);
            if (at + i <= kept.voices.size())
                kept.voices.insert(at + i, false);
        }
        update();
        return true;
    }
    loadOrigins();
    QSet<QUuid> before;
    for (const auto& entry : m_session->queue().entries)
        before.insert(entry.id);
    if (!m_session->append(ids, next, storedOrigin(origin))) {
        log::warn(lcUi, "player.add_refused");
        return false;
    }
    if (origin.kind != playback::NoOrigin) {
        for (const auto& entry : m_session->queue().entries)
            if (!before.contains(entry.id))
                m_origins.insert(entry.id, origin);
        saveOrigins();
    }
    return true;
}

void BackendPlayback::schedulePending()
{
    if (!m_pendingNow || !m_started || !settled())
        return;
    QMetaObject::invokeMethod(
        this,
        [this] {
            if (!m_pendingNow || !m_started || !settled())
                return;
            const PendingNow pending = *std::exchange(m_pendingNow, std::nullopt);
            playNow(pending.key, pending.voice, pending.origin);
        },
        Qt::QueuedConnection);
}

void BackendPlayback::playNow(const QString& key, bool voice, const PlayOrigin& origin)
{
    if (!m_session || !domain::validMusicId(key))
        return;
    if (!m_started || !settled()) {
        // At startup: after the last queue is back, to play on from it.
        log::info(lcUi, "player.play_now_waiting");
        m_pendingNow = PendingNow{key, voice, origin};
        schedulePending();
        return;
    }
    log::info(lcUi, "player.play_now",
              {{"voice", voice}, {"origin", playback::Origin(origin.kind)}});
    if (m_state.queue.isEmpty() || m_state.mode != playback::Queue) {
        startQueue({key}, 0, {origin}, {voice});
        return;
    }
    if (showingKept()) {
        // Held over a session change: what plays on starts with it.
        Kept& kept = *m_kept;
        const qsizetype at = std::clamp<qsizetype>(kept.index + 1, 0, kept.keys.size());
        kept.keys.insert(at, key);
        kept.origins.insert(std::min(at, kept.origins.size()), origin);
        while (kept.voices.size() < at)
            kept.voices.append(false);
        kept.voices.insert(at, voice);
        replay(int(at));
        return;
    }
    loadOrigins();
    loadVoices();
    domain::SongId track{key};
    QList<domain::ProgramId> programs;
    domain::PlayOrigin stored = storedOrigin(origin);
    if (voice) {
        const auto info = m_voices.contains(key) ? std::optional(m_voices.value(key))
                                                 : mapping::KnownVoices::find(key);
        if (!info || !domain::validMusicId(info->trackKey)) {
            log::warn(lcUi, "player.play_now_no_track");
            return;
        }
        track = domain::SongId{info->trackKey};
        programs = {domain::ProgramId{key}};
        stored = podcastOrigin(*info);
        m_voices.insert(key, *info); // before the queue shows it
        saveVoices();
    }
    QSet<QUuid> before;
    for (const auto& entry : m_session->queue().entries)
        before.insert(entry.id);
    if (!m_session->append({track}, true, stored, programs)) {
        log::warn(lcUi, "player.add_refused");
        return;
    }
    QUuid added;
    for (const auto& entry : m_session->queue().entries)
        if (!before.contains(entry.id))
            added = entry.id;
    if (added.isNull())
        return;
    if (origin.kind != playback::NoOrigin) {
        m_origins.insert(added, origin);
        saveOrigins();
    }
    m_session->select(added);
}

void BackendPlayback::clearQueue()
{
    if (!m_session || m_state.mode != playback::Queue)
        return;
    log::info(lcUi, "player.clear", {"count", m_state.queue.size()});
    cancelHeartbeat();
    m_kept.reset();
    m_clearing = true; // the stop it makes is the user's
    m_session->clear();
    m_clearing = false;
    m_kept.reset();
    loadOrigins();
    m_origins.clear();
    saveOrigins();
    update();
}

void BackendPlayback::move(int from, int to)
{
    const int count = int(m_state.queue.size());
    if (!m_session || from < 0 || from >= count || to < 0 || to >= count || from == to)
        return;
    if (showingKept()) {
        Kept& kept = *m_kept;
        kept.keys.move(from, to);
        if (kept.index == from)
            kept.index = to;
        else if (from < kept.index && to >= kept.index)
            --kept.index;
        else if (from > kept.index && to <= kept.index)
            ++kept.index;
        update();
        return;
    }
    if (const QUuid entry = entryAt(from); !entry.isNull())
        m_session->move(entry, to);
}

void BackendPlayback::setSpectrumHandler(SpectrumHandler handler)
{
    m_spectrumHandler = std::move(handler);
    m_spectrum = {};
    if (m_facade)
        m_facade->setPlaybackSpectrumEnabled(bool(m_spectrumHandler));
}

void BackendPlayback::applyVolume()
{
    // Straight to the facade: the session would count it as a user's command, and a
    // queue restored after one is refused.
    if (m_volume && m_facade && settled())
        static_cast<void>(m_facade->setPlaybackVolume(float(*m_volume)));
}

// A setting for the engine, not a user's command: straight to the facade, again on
// every session change (it refuses until ready; the engine ignores a repeat).
void BackendPlayback::applyNormalization()
{
    if (m_normalize && m_facade)
        static_cast<void>(m_facade->setPlaybackNormalization(*m_normalize));
}

BiliAccountState BackendPlayback::biliAccount() const
{
    const auto state = m_runtime.biliAccount();
    return {int(state.status), state.name, state.signedIn};
}

void BackendPlayback::saveBiliCookie(const QString& cookie)
{
    m_runtime.saveBiliCookie(cookie.toUtf8());
}

void BackendPlayback::clearBiliCookie() { m_runtime.clearBiliCookie(); }

void BackendPlayback::beginBiliQrLogin() { m_runtime.beginBiliQrLogin(); }

void BackendPlayback::cancelBiliQrLogin() { m_runtime.cancelBiliQrLogin(); }

void BackendPlayback::setBiliSourceEnabled(bool on)
{
    m_facade->setAllowBiliSource(on);
}

void BackendPlayback::setBiliQuality(int quality)
{
    m_facade->setBiliQuality(domain::AudioQuality(
        std::clamp(quality, int(domain::AudioQuality::Standard),
                   int(domain::AudioQuality::HiRes))));
}

void BackendPlayback::setNormalization(bool on)
{
    m_normalize = on;
    applyNormalization();
}

void BackendPlayback::applyTransition()
{
    if (m_transition && m_facade)
        static_cast<void>(
            m_facade->setPlaybackTransition(m_transition->mode, m_transition->crossfadeMs));
}

void BackendPlayback::setTransition(int mode, int crossfadeSeconds)
{
    // AppSettings::trackTransition holds the backend's TransitionMode.
    using domain::TransitionMode;
    const auto known = mode >= int(TransitionMode::Smart) && mode <= int(TransitionMode::Gapless);
    m_transition = Transition{known ? TransitionMode(mode) : TransitionMode::Smart,
                              qint64(std::clamp(crossfadeSeconds, 1, 12)) * 1000};
    applyTransition();
}

void BackendPlayback::setSkipUnplayable(bool on)
{
    if (m_session)
        m_session->setSkipFailed(on);
}

void BackendPlayback::setVolume(double volume)
{
    m_volume = std::clamp(volume, 0.0, 1.0);
    if (m_session)
        m_session->setVolume(float(*m_volume));
    update();
}

void BackendPlayback::setOrder(playback::Order order)
{
    cancelHeartbeat(); // another mode instead
    if (m_session)
        m_session->setModes(order == playback::Shuffle ? domain::QueueOrder::Shuffle
                                                       : domain::QueueOrder::Sequential,
                            m_session->queue().repeat);
}

void BackendPlayback::setRepeat(playback::Repeat repeat)
{
    cancelHeartbeat();
    if (m_session)
        m_session->setModes(m_session->queue().order,
                            repeat == playback::RepeatAll   ? domain::QueueRepeat::All
                            : repeat == playback::RepeatOne ? domain::QueueRepeat::One
                                                            : domain::QueueRepeat::Off);
}

void BackendPlayback::startFm()
{
    cancelHeartbeat();
    if (m_session)
        m_session->startFm(quality());
}

void BackendPlayback::startHeartbeat(const QString& playlistKey, const QString& title,
                                     const QStringList& keys)
{
    if (!m_session || !m_facade ||
        m_facade->snapshot().phase != domain::SessionPhase::Authenticated ||
        !domain::validMusicId(playlistKey) || m_state.mode != playback::Queue)
        return;
    cancelHeartbeat();
    domain::HeartbeatQuery query;
    query.playlist = {playlistKey};
    QString name = title;
    if (keys.isEmpty()) {
        // From the playing song, over the whole queue (its order before shuffling), as the
        // official app sends its play list (el0/a.java): its first song and its length.
        const auto queue = m_session->queue();
        const auto active = std::find_if(queue.entries.cbegin(), queue.entries.cend(),
                                         [&](const auto& e) { return e.id == queue.active; });
        if (active == queue.entries.cend() || !active->program.value.isEmpty())
            return;
        if (name.isEmpty())
            name = active->origin.name;
        query.anchor = active->song;
        query.start = queue.entries.first().song;
        query.count =
            int(std::min<qsizetype>(queue.entries.size(), domain::HeartbeatQuery::MaximumCount));
    } else {
        QStringList valid;
        for (const QString& key : keys)
            if (domain::validMusicId(key))
                valid.append(key);
        if (valid.isEmpty())
            return;
        query.anchor = query.start = {valid.first()};
        query.count = int(std::min<qsizetype>(valid.size(), domain::HeartbeatQuery::MaximumCount));
        query.fromAll = true;
    }
    if (!query.isValid())
        return;
    log::info(lcUi, "player.heartbeat", {{"from_all", query.fromAll}, {"count", query.count}});
    const HeartbeatAsk ask{playlistKey, name, !query.fromAll,
                           query.fromAll ? query.start.value : QString()};
    m_heartbeatAsk = ask;
    m_heartbeatRequest = m_requests->submit(
        [query](application::BackendFacade& facade) {
            return facade.snapshot().phase == domain::SessionPhase::Authenticated
                       ? facade.heartbeatList(query)
                       : MusicRequests::NeedsSignIn;
        },
        [this, ask](const application::MusicResult& result) {
            heartbeatArrived(ask, std::get_if<domain::HeartbeatList>(&result));
        },
        [this](failure::Kind, std::optional<qint64>) { heartbeatDone(false); });
    update();
}

void BackendPlayback::heartbeatArrived(const HeartbeatAsk& ask, const domain::HeartbeatList* list)
{
    m_heartbeatRequest.release();
    if (!m_session || !list || list->entries.isEmpty())
        return heartbeatDone(false);
    // The playlist's own songs stay from it; the mix's are its "心动推荐" (§7.6).
    const domain::PlayOrigin own = storedOrigin({playback::FromPlaylist, ask.playlist, ask.title});
    domain::PlayOrigin mixed = own;
    mixed.kind = domain::PlayOriginKind::Heartbeat;
    // As the official app (el0/a.java): from the page the playlist's first song plays first,
    // marked "Alg_AI_all_0_redheart"; from a song, that song plays on, marked
    // "Alg_AI_One_<song>_clicksong-RH" (for the liked songs; the app's other kinds differ).
    QList<domain::QueueEntry> mix;
    if (!ask.first.isEmpty())
        mix.append({{}, {ask.first}, own, {}, QStringLiteral("Alg_AI_all_0_redheart")});
    for (const auto& entry : list->entries)
        if (entry.song.value != ask.first)
            mix.append({{},
                        entry.song,
                        entry.recommended ? mixed : own,
                        {},
                        domain::validQueueAlg(entry.alg) ? entry.alg : QString()});
    const auto playing = m_session->queue().active;
    QString activeAlg;
    for (const auto& entry : m_session->queue().entries)
        if (ask.keepPlaying && entry.id == playing)
            activeAlg = QStringLiteral("Alg_AI_One_%1_clicksong-RH").arg(entry.song.value);
    if (!m_session->enterHeartbeat({ask.playlist}, mix, ask.keepPlaying, quality(), activeAlg) ||
        !m_session)
        return heartbeatDone(false);
    // The new entries are reported from the playlist, like its own songs (§7.6); what is in
    // neither queue is no more.
    loadOrigins();
    const auto queue = m_session->queue();
    QSet<QUuid> live;
    for (const auto& entry : queue.entries) {
        live.insert(entry.id);
        if (!m_origins.contains(entry.id))
            m_origins.insert(entry.id, PlayOrigin{playback::FromPlaylist, ask.playlist, ask.title});
    }
    if (queue.heartbeat)
        for (const auto& entry : queue.heartbeat->entries)
            live.insert(entry.id);
    for (auto it = m_origins.begin(); it != m_origins.end();)
        it = live.contains(it.key()) ? std::next(it) : m_origins.erase(it);
    saveOrigins();
    heartbeatDone(true);
}

void BackendPlayback::heartbeatDone(bool ok)
{
    log::info(lcUi, "player.heartbeat_done", {"ok", ok});
    m_heartbeatAsk.reset();
    m_heartbeatRequest.release();
    ++m_heartbeatTries;
    m_heartbeatFailed = !ok;
    update();
}

void BackendPlayback::cancelHeartbeat()
{
    if (!m_heartbeatAsk)
        return;
    log::info(lcUi, "player.heartbeat_canceled");
    m_heartbeatAsk.reset();
    m_heartbeatRequest.cancel();
    update();
}

void BackendPlayback::rememberBefore()
{
    m_before.reset();
    if (!m_session)
        return;
    const auto queue = m_session->queue();
    if (!queue.heartbeat)
        return;
    // What leaving would bring back (PlaybackQueue::setModes), in its play order.
    application::PlaybackQueue left;
    if (!left.restore(queue) || !left.setModes(queue.heartbeat->order, queue.heartbeat->repeat))
        return;
    loadOrigins();
    const auto entries = left.snapshot().entries;
    QHash<QUuid, const domain::QueueEntry*> byId;
    for (const auto& entry : entries)
        byId.insert(entry.id, &entry);
    Before before;
    for (const QUuid& id : left.playOrder()) {
        const auto* entry = byId.value(id);
        if (!entry)
            continue;
        const bool voice = !entry->program.value.isEmpty();
        before.keys.append(voice ? entry->program.value : entry->song.value);
        before.origins.append(m_origins.value(id));
        before.voices.append(voice);
        if (id == left.snapshot().active)
            before.index = int(before.keys.size() - 1);
    }
    m_before = std::move(before);
}

struct BackendLyrics::Job {
    QString key;
    Reply<SongLyrics> reply;
    quint64 generation = 0;
    quint64 query = 0; // the cache's
    Request service;   // the service's
    void finish(const Outcome<SongLyrics>& outcome)
    {
        if (auto r = std::exchange(reply, {}))
            r(outcome);
    }
};

BackendLyrics::BackendLyrics(runtime::BackendRuntime& runtime, QObject* parent)
    : QObject(parent), m_session(&runtime.listening()), m_queries(runtime.resourceQueries()),
      m_requests(new MusicRequests(runtime.facade(), this)), m_facade(&runtime.facade())
{
    if (m_queries)
        connect(m_queries, &cache::CachedMusicQueryService::completed, this,
                &BackendLyrics::completed);
    connect(m_session, &ListeningSession::lyricsChanged, this, &BackendLyrics::sessionLyrics);
    connect(m_facade, &application::BackendFacade::playbackSourceSelected, this,
            [this] { sessionLyrics(); });
    connect(m_facade, &application::BackendFacade::playbackChanged, this,
            [this] { sessionLyrics(); });
}

BackendLyrics::~BackendLyrics() = default;

Request BackendLyrics::lyrics(const QString& songKey, Reply<SongLyrics> reply)
{
    return request(songKey, std::nullopt, std::move(reply));
}

Request BackendLyrics::retryLyrics(const QString& songKey, quint64 generation, Reply<SongLyrics> reply)
{
    return request(songKey, generation, std::move(reply));
}

void BackendLyrics::onPlaybackLyricsReload(QObject* receiver, std::function<void(quint64)> reload)
{
    connect(m_session, &ListeningSession::lyricsChanged, receiver,
            [session = m_session, reload = std::move(reload)](domain::LyricsState state) {
                if (session && state == domain::LyricsState::Loading)
                    reload(session->playback().token.generation);
            });
}

void BackendLyrics::setLyricOffset(quint64 generation, const QString& documentKey, qint64 offset)
{
    if (!generation || !m_session || m_session->playback().token.generation != generation)
        return;
    const auto current = m_session->lyrics();
    if (current && lyricDocumentKey(*current) == documentKey)
        m_session->setLyricOffset(offset);
}

Request BackendLyrics::request(const QString& songKey, std::optional<quint64> retryGeneration,
                               Reply<SongLyrics> reply)
{
    if (!domain::validMusicId(songKey))
        return replyLater(
            this, std::move(reply),
            Outcome<SongLyrics>{std::nullopt, false, Failure{failure::Rejected, std::nullopt}});
    auto job = std::make_shared<Job>(Job{songKey, std::move(reply)});
    QTimer::singleShot(0, this, [this, job, retryGeneration] {
        if (!job->reply)
            return;
        if (retryGeneration) {
            const auto generation = m_facade ? m_facade->playbackLyricGeneration({job->key}) : 0;
            if (*retryGeneration != generation ||
                (generation && (!m_session || m_session->playback().token.generation != generation ||
                                !m_session->retryLyrics(m_session->playback().token)))) {
                job->finish(Outcome<SongLyrics>{std::nullopt, false,
                                               Failure{failure::Rejected, std::nullopt}});
                return;
            }
            job->generation = generation;
        }
        if (job->reply && !routePlayback(job))
            start(job);
    });
    return Request([self = QPointer<BackendLyrics>(this), job] {
        job->reply = {};
        job->service.cancel();
        if (!self)
            return;
        self->m_waiting.removeOne(job);
        if (job->query && self->m_pending.remove(job->query) && self->m_queries)
            self->m_queries->cancel(job->query);
    });
}

bool BackendLyrics::routePlayback(const std::shared_ptr<Job>& job)
{
    const auto generation = m_facade ? m_facade->playbackLyricGeneration({job->key}) : 0;
    if (job->generation && generation != job->generation) {
        job->finish(Outcome<SongLyrics>{std::nullopt, false,
                                       Failure{failure::Rejected, std::nullopt}});
        return true;
    }
    if (!generation)
        return false;
    job->generation = generation;
    if (m_session && m_session->playback().token.generation == generation) {
        const auto own = m_session->lyrics();
        if (own && own->song.value == job->key) {
            log::info(lcUiBackend, "lyrics.session",
                      {{"song", job->key}, {"token", generation},
                       {"provider", m_session->playback().provider},
                       {"standard_lines", own->original.standard.lines.size()},
                       {"standard_availability", own->original.standard.availability},
                       {"enhanced_lines", own->original.enhanced.lines.size()}});
            job->finish(Outcome<SongLyrics>{lyricsOf(*own)});
        }
        else if (m_session->lyricsState() == domain::LyricsState::Loading ||
                 m_session->playback().state == domain::PlaybackState::Resolving)
            m_waiting.append(job);
        else
            job->finish(Outcome<SongLyrics>{std::nullopt, false,
                                           Failure{failure::Rejected, std::nullopt}});
        return true;
    }
    if (!m_facade->playbackSource(generation)) {
        m_waiting.append(job);
        return true;
    }
    job->service.cancel();
    job->service = m_requests->submit(
        [generation](application::BackendFacade& facade) {
            if (!facade.playbackSource(generation))
                return MusicRequests::Refused;
            return facade.playbackLyrics(generation);
        },
        [job](const application::MusicResult& result) {
            if (const auto* lyrics = std::get_if<domain::SongLyrics>(&result))
                job->finish(Outcome<SongLyrics>{lyricsOf(*lyrics)});
            else
                job->finish(Outcome<SongLyrics>{std::nullopt, false,
                                               Failure{failure::Rejected, std::nullopt}});
        },
        [job](failure::Kind kind, std::optional<qint64> retryAfterMs) {
            job->finish(Outcome<SongLyrics>{std::nullopt, false, Failure{kind, retryAfterMs}});
        });
    return true;
}

void BackendLyrics::sessionLyrics()
{
    for (const auto& job : std::exchange(m_waiting, {}))
        if (job->reply && !routePlayback(job))
            job->finish(Outcome<SongLyrics>{std::nullopt, false,
                                           Failure{failure::Rejected, std::nullopt}});
}

void BackendLyrics::start(const std::shared_ptr<Job>& job)
{
    job->query =
        m_queries ? m_queries->lyrics(domain::SongId{job->key}, domain::CacheReadMode::PreferCache)
                  : 0;
    if (job->query)
        m_pending.insert(job->query, job);
    else
        fromService(job); // no cache, or it's busy
}

void BackendLyrics::completed(const cache::CachedMusicResult& result)
{
    const auto job = m_pending.take(result.id);
    if (!job)
        return;
    job->query = 0;
    if (!job->reply || routePlayback(job))
        return;
    if (result.value) {
        if (const auto* lyrics = std::get_if<domain::SongLyrics>(&*result.value)) {
            job->finish(Outcome<SongLyrics>{lyricsOf(*lyrics)});
            return;
        }
        if (const auto* failed = std::get_if<application::MusicFailure>(&*result.value)) {
            if (const auto kind = MusicRequests::kindOf(failed->error)) {
                job->finish(
                    Outcome<SongLyrics>{std::nullopt, false, Failure{*kind, failed->retryAfterMs}});
                return;
            }
        }
    }
    fromService(job); // overtaken by a session change: the service waits for the next
}

void BackendLyrics::fromService(const std::shared_ptr<Job>& job)
{
    if (!job->reply || routePlayback(job))
        return;
    const domain::SongId id{job->key};
    job->service = m_requests->submit(
        [id](application::BackendFacade& facade) { return facade.lyrics(id); },
        [this, job](const application::MusicResult& result) {
            if (!job->reply || routePlayback(job))
                return;
            if (const auto* lyrics = std::get_if<domain::SongLyrics>(&result))
                job->finish(Outcome<SongLyrics>{lyricsOf(*lyrics)});
            else
                job->finish(Outcome<SongLyrics>{std::nullopt, false,
                                                Failure{failure::Rejected, std::nullopt}});
        },
        [job](failure::Kind kind, std::optional<qint64> retryAfterMs) {
            job->finish(Outcome<SongLyrics>{std::nullopt, false, Failure{kind, retryAfterMs}});
        });
}

} // namespace cirrus::ui
