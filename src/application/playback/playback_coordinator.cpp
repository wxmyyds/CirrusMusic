#include "playback_coordinator.h"
#include "logging/log.h"
#include <QPointer>
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <variant>

namespace cirrus::application
{
using namespace domain;
PlaybackCoordinator::PlaybackCoordinator(SessionCoordinator& session, IStreamResolver& resolver,
                                         IPlaybackBackend& backend, QObject* parent)
    : QObject(parent), m_session(session), m_resolver(resolver), m_backend(backend)
{
    Q_ASSERT(session.thread() == thread() && resolver.thread() == thread() &&
             backend.thread() == thread());
    m_deadline.setSingleShot(true);
    connect(&m_deadline, &QTimer::timeout, this, [this] {
        if (current(m_snapshot.token) && !m_ready)
            fail({PlaybackError::Timeout});
    });
    connect(&session, &SessionCoordinator::changed, this, [this](SessionSnapshot value) {
        if (m_snapshot.token.session != value.token)
            stop();
    });
    connect(&resolver, &IStreamResolver::completed, this, &PlaybackCoordinator::resolved);
    connect(&backend, &IPlaybackBackend::event, this, &PlaybackCoordinator::receive);
}
PlaybackCoordinator::~PlaybackCoordinator()
{
    disconnect(&m_backend, nullptr, this, nullptr);
    disconnect(&m_resolver, nullptr, this, nullptr);
    retire();
}
namespace
{
// The source when `result` is a usable address for `song`, else why not.
std::variant<StreamSource, PlaybackFailure> usable(StreamResult result, const SongId& song)
{
    if (const auto* failure = std::get_if<PlaybackFailure>(&result))
        return *failure;
    auto source = std::get<StreamSource>(std::move(result));
    if (source.song != song)
        return PlaybackFailure{PlaybackError::InvalidResponse};
    if (source.validUntil.isForever() || source.validUntil.hasExpired())
        return PlaybackFailure{PlaybackError::Expired};
    return source;
}
// Refresh resumes a partially consumed stream. A different provider/page/encoding
// must be a new load, never a replacement URL for the old cache and lyric binding.
bool sameStream(const MediaSource& a, const MediaSource& b)
{
    return a.provider == b.provider && a.identity == b.identity && a.bili == b.bili &&
           a.size == b.size && a.format == b.format && a.actualQuality == b.actualQuality &&
           a.preview.has_value() == b.preview.has_value() &&
           (!a.preview ||
            (a.preview->startMs == b.preview->startMs && a.preview->endMs == b.preview->endMs));
}
} // namespace

void PlaybackCoordinator::resolved(quint64 id, SessionToken context, StreamResult result)
{
    if (!id)
        return;
    if (m_next && id == m_next->request) {
        m_next->request = 0;
        if (context != m_next->token.session || !current(m_snapshot.token))
            dropNext();
        else
            preloaded(std::move(result));
        return;
    }
    for (qsizetype i = 0; i < m_refreshes.size(); ++i) {
        if (m_refreshes[i].request != id)
            continue;
        const auto refresh = m_refreshes.takeAt(i);
        if (context != refresh.token.session || !current(m_snapshot.token))
            return;
        const bool forCurrent = refresh.token == m_snapshot.token;
        const bool forNext = m_next && m_next->loaded && refresh.token == m_next->token;
        if (!forCurrent && !forNext)
            return;
        auto source = usable(std::move(result), refresh.query.song);
        const auto* accepted = forCurrent ? (m_source ? &*m_source : nullptr) : &m_next->source;
        if (const auto* fresh = std::get_if<StreamSource>(&source);
            fresh && (!accepted || !sameStream(*accepted, *fresh)))
            source = PlaybackFailure{PlaybackError::Expired};
        if (const auto* failure = std::get_if<PlaybackFailure>(&source))
            log::warn(lcPlayback, "load.refresh_failed",
                      {{"token", refresh.token.generation},
                       {"song", refresh.query.song.value},
                       {"err", failure->error},
                       {"code", failure->providerCode.value_or(0)}});
        else
            log::info(lcPlayback, "load.refreshed", {"token", refresh.token.generation});
        if (auto* fresh = std::get_if<StreamSource>(&source)) {
            MediaSource physical = std::move(*fresh);
            m_backend.refresh(refresh.token, std::move(physical));
        }
        return; // no address: the backend fails the load as Expired in its own time
    }
    if (id != m_request)
        return;
    const auto token = m_snapshot.token;
    m_request = 0;
    if (!current(token) || context != token.session) {
        fail({PlaybackError::StaleContext});
        return;
    }
    auto checked = usable(std::move(result), m_snapshot.song);
    if (const auto* failure = std::get_if<PlaybackFailure>(&checked)) {
        fail(*failure);
        return;
    }
    auto& source = std::get<StreamSource>(checked);
    log::debug(lcPlayback, "load.resolved",
               {{"token", token.generation},
                {"song", m_snapshot.song.value},
                {"quality", source.actualQuality},
                {"preview", source.preview.has_value()},
                {"bytes", source.size},
                {"ms", m_loadClock.elapsed()}});
    m_source = source;
    m_snapshot.actualQuality = source.actualQuality;
    m_snapshot.preview = source.preview;
    m_snapshot.provider = source.provider;
    m_snapshot.state = PlaybackState::Loading;
    const QPointer<PlaybackCoordinator> guard(this);
    emit sourceSelected({token, source.song, source.provider, source.bili});
    if (!guard || !current(token))
        return;
    emit changed(m_snapshot);
    if (guard && current(token)) {
        MediaSource physical = std::move(source); // retire the song envelope here
        m_backend.load(std::move(physical), token);
        if (guard && token == m_snapshot.token && !m_vocals.isEmpty())
            m_backend.setVocals(token, std::exchange(m_vocals, {}));
    }
}

bool PlaybackCoordinator::preload(LoadToken currentToken, LoadToken next,
                                  std::optional<StreamQuery> query)
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (currentToken != m_snapshot.token || !current(currentToken))
        return false;
    if (!query) {
        dropNext();
        return true;
    }
    if (next.session != currentToken.session || next.generation <= m_lastGeneration ||
        !validMusicId(query->song.value) || qualityName(query->quality).isEmpty())
        return false;
    dropNext();
    m_lastGeneration = next.generation;
    log::debug(
        lcPlayback, "preload.start",
        {{"token", next.generation}, {"song", query->song.value}, {"quality", query->quality}});
    m_next = Next{next, *query};
    const auto request = m_resolver.resolve(next.session, *query);
    if (!request) {
        m_next.reset(); // the song is loaded the usual way when this one ends
        return true;
    }
    if (m_next && m_next->token == next)
        m_next->request = request;
    return true;
}

void PlaybackCoordinator::preloaded(StreamResult result)
{
    auto checked = usable(std::move(result), m_next->query.song);
    if (const auto* failure = std::get_if<PlaybackFailure>(&checked)) {
        log::debug(lcPlayback, "preload.unresolved",
                   {{"token", m_next->token.generation},
                    {"err", failure->error},
                    {"code", failure->providerCode.value_or(0)}});
        m_next.reset(); // loaded the usual way later, where a failure shows
        return;
    }
    auto& source = std::get<StreamSource>(checked);
    m_next->source = source;
    m_next->loaded = true;
    const auto token = m_next->token;
    const QPointer<PlaybackCoordinator> guard(this);
    emit sourceSelected({token, source.song, source.provider, source.bili});
    if (!guard || !m_next || m_next->token != token)
        return;
    log::debug(lcPlayback, "preload.resolved",
               {{"token", m_next->token.generation},
                {"quality", source.actualQuality},
                {"preview", source.preview.has_value()}});
    MediaSource physical = std::move(source);
    m_backend.preload(std::move(physical), token);
    if (guard && m_next && m_next->token == token && !m_next->vocals.isEmpty())
        m_backend.setVocals(m_next->token, std::exchange(m_next->vocals, {}));
}

void PlaybackCoordinator::dropNext()
{
    if (!m_next)
        return;
    const auto next = *std::exchange(m_next, std::nullopt);
    if (next.request)
        m_resolver.cancel(next.request);
    for (qsizetype i = m_refreshes.size(); i > 0; --i)
        if (m_refreshes.at(i - 1).token == next.token)
            m_resolver.cancel(m_refreshes.takeAt(i - 1).request);
    if (next.loaded)
        m_backend.preload({}, {});
}

void PlaybackCoordinator::advance()
{
    // The backend went on into the preloaded load: it is the current one now.
    const auto next = *std::exchange(m_next, std::nullopt);
    for (const auto& refresh : std::exchange(m_refreshes, {}))
        if (refresh.token == next.token)
            m_refreshes.append(refresh);
        else
            m_resolver.cancel(refresh.request);
    PlaybackSnapshot snapshot;
    snapshot.token = next.token;
    snapshot.song = next.query.song;
    snapshot.intent = m_snapshot.intent;
    snapshot.state =
        m_snapshot.intent == TransportIntent::Play ? PlaybackState::Playing : PlaybackState::Paused;
    m_source = next.source;
    snapshot.actualQuality = next.source.actualQuality;
    snapshot.preview = next.source.preview;
    snapshot.provider = next.source.provider;
    snapshot.volumeLinear = m_snapshot.volumeLinear;
    m_snapshot = std::move(snapshot);
    m_query = next.query;
    m_ready = true;
    m_loadClock.start();
    log::info(lcPlayback, "load.advanced",
              {{"token", next.token.generation}, {"song", next.query.song.value}});
    m_seek.reset();
    m_deadline.stop();
}

void PlaybackCoordinator::expired(LoadToken token)
{
    StreamQuery query;
    const MediaSource* pinned = nullptr;
    if (token == m_snapshot.token && m_source) {
        query = m_query;
        pinned = &*m_source;
    } else if (m_next && m_next->loaded && token == m_next->token) {
        query = m_next->query;
        pinned = &m_next->source;
    } else {
        return;
    }
    for (const auto& refresh : m_refreshes)
        if (refresh.token == token)
            return; // already asking
    log::info(lcPlayback, "load.refresh",
              {{"token", token.generation}, {"song", query.song.value}});
    const auto request = m_resolver.refresh(token.session, query, *pinned);
    if (request)
        m_refreshes.append({token, std::move(query), request});
}

bool PlaybackCoordinator::current(LoadToken token) const
{
    return token == m_snapshot.token && token.generation && m_session.accepts(token.session) &&
           m_snapshot.state != PlaybackState::Empty && m_snapshot.state != PlaybackState::Failed &&
           m_snapshot.state != PlaybackState::Ended;
}
bool PlaybackCoordinator::acceptsLyrics(LoadToken token) const
{
    return current(token) ||
           (current(m_snapshot.token) && m_next && m_next->loaded && m_next->token == token);
}
void PlaybackCoordinator::retire()
{
    m_source.reset();
    m_ready = false;
    m_vocals.clear();
    m_deadline.stop();
    m_seek.reset();
    const auto id = std::exchange(m_request, 0);
    if (id)
        m_resolver.cancel(id);
    if (m_next && m_next->request)
        m_resolver.cancel(m_next->request);
    m_next.reset();
    for (const auto& refresh : std::exchange(m_refreshes, {}))
        m_resolver.cancel(refresh.request);
    m_backend.stop(); // drops the preloaded load too
}
void PlaybackCoordinator::stop(LoadToken token)
{
    m_snapshot = {};
    m_snapshot.token = token;
    m_lastGeneration = qMax(m_lastGeneration, token.generation);
    retire();
    emit changed(m_snapshot);
}
bool PlaybackCoordinator::start(LoadToken token, StreamQuery query, TransportIntent intent)
{
    Q_ASSERT(QThread::currentThread() == thread());
    const auto session = m_session.snapshot();
    if ((intent != TransportIntent::Play && intent != TransportIntent::Pause) ||
        !m_session.accepts(token.session) || token.generation <= m_lastGeneration ||
        !validMusicId(query.song.value) || qualityName(query.quality).isEmpty() ||
        (session.phase != SessionPhase::Guest && session.phase != SessionPhase::Authenticated)) {
        log::warn(lcPlayback, "load.refused",
                  {{"token", token.generation},
                   {"song", query.song.value},
                   {"intent", intent},
                   {"stale_token", token.generation <= m_lastGeneration},
                   {"session", m_session.accepts(token.session)}});
        return false;
    }
    m_lastGeneration = token.generation;
    m_loadClock.start();
    log::info(lcPlayback, "load.start",
              {{"token", token.generation},
               {"song", query.song.value},
               {"quality", query.quality},
               {"intent", intent}});
    // Invalidate prior state BEFORE cancel/stop (adapters may synchronously emit on abort).
    m_snapshot = {};
    retire();
    m_snapshot.token = token;
    m_snapshot.song = query.song;
    m_snapshot.state = PlaybackState::Resolving;
    m_snapshot.intent = intent;
    m_query = query;
    emit changed(m_snapshot);
    if (!current(token))
        return true;
    m_deadline.start(75000);
    m_request = m_resolver.resolve(token.session, std::move(query));
    if (!m_request)
        fail({PlaybackError::Unavailable});
    return true;
}
void PlaybackCoordinator::fail(PlaybackFailure failure)
{
    const bool expected =
        failure.error == PlaybackError::Canceled || failure.error == PlaybackError::StaleContext;
    if (expected)
        log::debug(lcPlayback, "load.ended",
                   {{"token", m_snapshot.token.generation}, {"err", failure.error}});
    else
        log::warn(lcPlayback, "load.failed",
                  {{"token", m_snapshot.token.generation},
                   {"song", m_snapshot.song.value},
                   {"err", failure.error},
                   {"code", failure.providerCode.value_or(0)},
                   {"state", m_snapshot.state},
                   {"ms", m_loadClock.elapsed()}});
    m_snapshot.spectrum = {};
    m_snapshot.state = PlaybackState::Failed;
    m_snapshot.failure = failure;
    m_snapshot.seekable = false;
    retire();
    emit changed(m_snapshot);
}
bool PlaybackCoordinator::pause()
{
    if (!current(m_snapshot.token))
        return false;
    m_snapshot.intent = TransportIntent::Pause;
    m_snapshot.spectrum = {};
    // Keep actual state until media feedback; accepting Pause is only intent.
    const auto token = m_snapshot.token;
    emit changed(m_snapshot);
    if (current(token))
        m_backend.pause();
    return true;
}
bool PlaybackCoordinator::resume()
{
    if (!current(m_snapshot.token))
        return false;
    m_snapshot.intent = TransportIntent::Play;
    const auto token = m_snapshot.token;
    emit changed(m_snapshot);
    if (current(token))
        applyIntent();
    return true;
}
bool PlaybackCoordinator::seek(qint64 positionMs)
{
    if (!current(m_snapshot.token) || positionMs < 0 || positionMs > 7LL * 24 * 60 * 60 * 1000)
        return false;
    m_seek = positionMs; // coalesce while resolving/loading/not seekable
    applyIntent();
    return true;
}
void PlaybackCoordinator::applyIntent()
{
    if (!m_ready)
        return;
    const auto token = m_snapshot.token;
    if (m_seek && m_snapshot.seekable && m_snapshot.durationMs) {
        const auto position =
            std::clamp<qint64>(*m_seek, 0, qMax<qint64>(0, *m_snapshot.durationMs - 1));
        m_seek.reset();
        m_backend.seek(position);
        if (!current(token))
            return;
    }
    if (m_snapshot.intent == TransportIntent::Play)
        m_backend.play();
    else
        m_backend.pause();
}
void PlaybackCoordinator::setVolume(float linear) { m_backend.setVolume(linear); }
void PlaybackCoordinator::setSpectrumEnabled(bool on) { m_backend.setSpectrumEnabled(on); }
void PlaybackCoordinator::setNormalization(bool on) { m_backend.setNormalization(on); }

void PlaybackCoordinator::setTransition(domain::TransitionMode mode, qint64 crossfadeMs)
{
    m_backend.setTransition(mode, crossfadeMs);
}

void PlaybackCoordinator::setVocals(domain::LoadToken token, const QList<domain::VocalSpan>& spans)
{
    // The backend knows a load only once it has it: until then they wait here.
    if (token == m_snapshot.token && m_request) {
        m_vocals = spans;
        return;
    }
    if (m_next && token == m_next->token && !m_next->loaded) {
        m_next->vocals = spans;
        return;
    }
    m_backend.setVocals(token, spans);
}
void PlaybackCoordinator::receive(PlaybackEvent event)
{
    using Kind = PlaybackEvent::Kind;
    if (event.kind == Kind::Advanced) {
        if (!m_next || !m_next->loaded || event.token != m_next->token ||
            !current(m_snapshot.token) || !m_session.accepts(event.token.session))
            return;
        advance();
        emit changed(m_snapshot);
        return;
    }
    if (event.kind == Kind::SourceExpired) {
        if (current(m_snapshot.token) && m_session.accepts(event.token.session))
            expired(event.token);
        return;
    }
    if (!current(event.token))
        return;
    switch (event.kind) {
    case Kind::Failure:
        fail(event.failure);
        return;
    case Kind::Ready:
        if (m_ready)
            return;
        m_ready = true;
        m_deadline.stop();
        // load.resolved and the engine's records are debug: this is the song's one line.
        log::info(lcPlayback, "load.ready",
                  {{"token", event.token.generation},
                   {"song", m_snapshot.song.value},
                   {"quality", m_snapshot.actualQuality},
                   {"preview", m_snapshot.preview.has_value()},
                   {"ms", m_loadClock.elapsed()}});
        m_snapshot.state = m_snapshot.intent == TransportIntent::Play ? PlaybackState::Ready
                                                                      : PlaybackState::Paused;
        break;
    case Kind::State:
        if (!m_ready)
            return;
        if (event.state == PlaybackState::Playing && m_snapshot.intent == TransportIntent::Play)
            m_snapshot.state = event.state;
        else if (event.state == PlaybackState::Paused &&
                 m_snapshot.intent == TransportIntent::Pause)
            m_snapshot.state = event.state;
        else
            return;
        break;
    case Kind::Observation:
        if (!m_ready || !event.observed || event.observed->playedMs < 0 ||
            event.observed->playedMs > ObservedPlayback::MaximumMs ||
            (event.observed->capped && event.observed->playedMs != ObservedPlayback::MaximumMs) ||
            (m_snapshot.observed && (event.observed->playedMs < m_snapshot.observed->playedMs ||
                                     (m_snapshot.observed->capped && !event.observed->capped))) ||
            m_snapshot.observed == event.observed)
            return;
        m_snapshot.observed = event.observed;
        break;
    case Kind::OutputIdle:
        if (m_snapshot.spectrum == PlaybackSpectrum{})
            return;
        m_snapshot.spectrum = {};
        break;
    case Kind::SeekConfirmed:
    case Kind::Position:
        if (event.value < 0 || event.value > ObservedPlayback::MaximumMs)
            return;
        if (m_snapshot.positionRevision == std::numeric_limits<quint64>::max() ||
            (event.kind == Kind::SeekConfirmed &&
             m_snapshot.seekRevision == std::numeric_limits<quint64>::max())) {
            fail({PlaybackError::InvalidResponse});
            return;
        }
        ++m_snapshot.positionRevision;
        if (event.kind == Kind::SeekConfirmed)
            ++m_snapshot.seekRevision;
        if (event.kind == Kind::Position && m_snapshot.state == PlaybackState::Playing &&
            m_snapshot.intent == TransportIntent::Play && m_snapshot.volumeLinear != 0.f)
            m_snapshot.spectrum = event.spectrum;
        else
            m_snapshot.spectrum = {};
        m_snapshot.positionMs = event.value;
        if (m_snapshot.durationMs)
            m_snapshot.positionMs = qMin(m_snapshot.positionMs, *m_snapshot.durationMs);
        break;
    case Kind::Volume:
        if (!event.volumeLinear || !std::isfinite(*event.volumeLinear) || *event.volumeLinear < 0 ||
            *event.volumeLinear > 1)
            return;
        m_snapshot.volumeLinear = event.volumeLinear;
        if (*event.volumeLinear == 0)
            m_snapshot.spectrum = {};
        break;
    case Kind::Duration:
        if (event.value <= 0 || event.value > 7LL * 24 * 60 * 60 * 1000)
            return;
        m_snapshot.durationMs = event.value;
        if (m_snapshot.preview)
            m_snapshot.durationMs =
                qMin(event.value, m_snapshot.preview->endMs - m_snapshot.preview->startMs);
        break;
    case Kind::Seekable:
        m_snapshot.seekable = event.value != 0;
        break;
    case Kind::Advanced:
    case Kind::SourceExpired:
        return; // handled above
    case Kind::Ended:
        m_snapshot.spectrum = {};
        m_snapshot.state = PlaybackState::Ended;
        m_snapshot.seekable = false;
        retire(); // releases temporary media, repeated Ended is ignored
        break;
    }
    emit changed(m_snapshot);
    if (current(event.token) &&
        (event.kind == Kind::Ready || event.kind == Kind::Seekable || event.kind == Kind::Duration))
        applyIntent();
}
} // namespace cirrus::application
