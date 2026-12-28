#include "together_session.h"
#include "listening_session.h"
#include "logging/log.h"
#include <QDateTime>
#include <QHash>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>
#include <QUrlQuery>
#include <algorithm>

namespace cirrus::application
{
using namespace domain;
namespace
{
constexpr qint64 kProgressMax = 604800000;
constexpr int kReplaceTries = 3;       // maximum attempts for one local list
constexpr qint64 kRoomEndedCode = 488; // sync/playlist/get and heartbeat once the room is over
const auto kShareLink = QStringLiteral("https://st.music.163.com/listen-together/share/index.html");

bool playing(const PlaybackSnapshot& s) { return s.intent == TransportIntent::Play; }
// Where the part of a queue longer than kTogetherSongsMax that the room gets starts: the
// room's own part while the active song is in it (so it stays from song to song), else one
// around the active song.
qsizetype windowStart(const QList<SongId>& songs, qsizetype active, const QList<SongId>& room)
{
    if (songs.size() <= kTogetherSongsMax)
        return 0;
    if (room.size() == kTogetherSongsMax) {
        const auto last = std::min(std::max<qsizetype>(active, 0), songs.size() - room.size());
        for (auto at = std::max<qsizetype>(active - room.size() + 1, 0); at <= last; ++at)
            if (std::equal(room.cbegin(), room.cend(), songs.cbegin() + at))
                return at;
    }
    if (active < kTogetherSongsMax)
        return 0;
    return std::min(active - 200, songs.size() - kTogetherSongsMax);
}
QList<SongId> effective(const QList<SongId>& display, const QList<SongId>& random,
                        TogetherPlayMode mode)
{
    return mode == TogetherPlayMode::Random && !random.isEmpty() ? random : display;
}
} // namespace

std::optional<TogetherSession::Invite> TogetherSession::parseInvite(const QString& text)
{
    // The app copies the link inside a sentence ("…一起听歌吧～ https://…&songId=… (@网易云音乐)"):
    // each http(s) URL in the text, up to the first character a share link does not use.
    static const QRegularExpression kLink(
        QStringLiteral(R"(https?://[A-Za-z0-9\-._~:/?#@!$&*+,;=%]+)"));
    if (text.size() > 4096)
        return std::nullopt;
    for (auto it = kLink.globalMatch(text); it.hasNext();) {
        auto link = it.next().captured();
        while (!link.isEmpty() && QStringView(u".,;:!?").contains(link.back()))
            link.chop(1);
        const QUrl url(link, QUrl::StrictMode);
        if (!url.isValid())
            continue;
        const QUrlQuery q(url);
        Invite i{{q.queryItemValue(QStringLiteral("roomId"))},
                 q.queryItemValue(QStringLiteral("inviterId"))};
        if (i.room.isValid() && validTogetherUser(i.inviterId))
            return i;
    }
    return std::nullopt;
}

TogetherSession::TogetherSession(BackendFacade& facade, ListeningSession& player, QObject* parent)
    : QObject(parent), m_facade(facade), m_player(player),
      m_quality([] { return AudioQuality::Standard; }),
      m_clock([] { return QDateTime::currentMSecsSinceEpoch(); })
{
    connect(&m_facade, &BackendFacade::togetherCompleted, this, &TogetherSession::completed);
    connect(&m_facade, &BackendFacade::sessionChanged, this, &TogetherSession::sessionChanged);
    connect(&m_player, &ListeningSession::playbackChanged, this, &TogetherSession::playbackChanged);
    connect(&m_player, &ListeningSession::queueChanged, this, [this] { queueChanged(); });
    connect(&m_facade, &BackendFacade::playbackRequested, this,
            &TogetherSession::playbackRequested);
    connect(&m_facade, &BackendFacade::playbackSourceSelected, this,
            [this](PlaybackSourceSelection source) {
                // A retiring preload can still resolve. Only its promotion would make it
                // current; playbackChanged/queueChanged will then check the promoted load.
                if (m_state != State::Idle && source.token == m_facade.playback().token &&
                    !supportedLocalPlayback())
                    end(Reason::UnsupportedSource, true);
            });
    for (auto* t : {&m_reportTimer, &m_replaceTimer, &m_initialTimer, &m_leaveTimer})
        t->setSingleShot(true);
    connect(&m_pollTimer, &QTimer::timeout, this, &TogetherSession::poll);
    connect(&m_statusTimer, &QTimer::timeout, this, &TogetherSession::status);
    connect(&m_beatTimer, &QTimer::timeout, this, &TogetherSession::heartbeat);
    connect(&m_reportTimer, &QTimer::timeout, this, &TogetherSession::sendLocalPlay);
    connect(&m_replaceTimer, &QTimer::timeout, this, &TogetherSession::sendReplace);
    connect(&m_initialTimer, &QTimer::timeout, this, [this] {
        if (m_state == State::Starting && m_initialPlay)
            end(Reason::Failed, true);
    });
    connect(&m_leaveTimer, &QTimer::timeout, this, [this] {
        if (m_state == State::Leaving)
            end(Reason::Left, false);
    });
    m_local = m_player.playback();
}

TogetherSession::~TogetherSession()
{
    disconnect(&m_facade, nullptr, this, nullptr);
    disconnect(&m_player, nullptr, this, nullptr);
    for (auto it = m_pending.cbegin(); it != m_pending.cend(); ++it)
        m_facade.cancelTogether(it.key());
    m_player.setInRoom(false);
    m_player.setBiliSourcePermitted(true);
}

// ---- requests ----

quint64 TogetherSession::send(TogetherAction action, Handler then)
{
    const auto kind = togetherKind(action);
    TogetherRequest request{QUuid::createUuid(), m_generation, std::move(action)};
    const auto id = request.isValid() ? m_facade.requestTogether(std::move(request)) : 0;
    if (!id) {
        log::warn(lcTogether, "together.not_sent", {"kind", kind});
        return 0;
    }
    m_pending.insert(id, std::move(then));
    return id;
}

void TogetherSession::completed(quint64 id, SessionToken context, const TogetherResult& r)
{
    const auto it = m_pending.find(id);
    if (it == m_pending.end())
        return;
    auto then = std::move(it.value());
    m_pending.erase(it);
    if (context != m_context || r.roomGeneration != m_generation)
        return;
    if (r.outcome != TogetherOutcome::Acknowledged)
        log::debug(lcTogether, "together.result",
                   {{"kind", r.kind},
                    {"outcome", r.outcome},
                    {"error", r.error},
                    log::fieldIf(r.providerCode.has_value(), "code", r.providerCode.value_or(0))});
    if (r.hint && !r.hint->isEmpty() && r.outcome != TogetherOutcome::Acknowledged)
        m_hint = *r.hint;
    then(r);
}

void TogetherSession::sessionChanged(const SessionSnapshot& snapshot)
{
    if (m_state != State::Idle && snapshot.token != m_context)
        end(Reason::SignedOut, false);
}

// ---- starting ----

bool TogetherSession::supportedLocalPlayback() const
{
    const auto queue = m_player.queue();
    const auto current = m_facade.playback();
    const auto selected = m_facade.playbackSource(current.token.generation);
    return current.provider != SourceProvider::Bilibili &&
           (!selected || selected->provider != SourceProvider::Bilibili) &&
           std::none_of(queue.entries.cbegin(), queue.entries.cend(),
                        [](const QueueEntry& entry) { return !entry.program.value.isEmpty(); });
}

bool TogetherSession::canCreate() const
{
    const auto s = m_facade.snapshot();
    return m_state == State::Idle && m_facade.state() == BackendState::Ready &&
           s.phase == SessionPhase::Authenticated && validTogetherUser(s.accountId) &&
           supportedLocalPlayback() && !localList().display.isEmpty();
}

void TogetherSession::begin()
{
    const auto s = m_facade.snapshot();
    ++m_generation;
    m_context = s.token;
    m_me = s.accountId;
    m_state = State::Starting;
    m_resuming = false;
    m_roomMayNeedEnd = false;
    m_room = {};
    m_creator.clear();
    m_hint.clear();
    m_members.clear();
    m_display.clear();
    m_random.clear();
    m_versions.clear();
    m_mode = TogetherPlayMode::OrderLoop;
    m_serverSeq = -1;
    m_unplaced = -1;
    m_replaceTries = 0;
    m_seq = 0;
    m_offset.reset();
    m_expect.reset();
    m_seek.reset();
    m_initialPlay.reset();
    m_out.reset();
    m_replace.reset();
    m_connected = true;
    m_local = m_player.playback();
    m_forceRoomReload = true;
    m_player.setInRoom(true);
    m_player.setBiliSourcePermitted(false);
}

bool TogetherSession::create()
{
    if (!canCreate())
        return false;
    begin();
    if (m_state != State::Starting)
        return false;
    m_joining = false;
    log::info(lcTogether, "together.start", {"join", false});
    emit changed();
    // A room left over (a crash, another device) would refuse the new one: end it first.
    const auto sent = send(TogetherStatus{}, [this](const TogetherResult& r) {
        if (r.outcome == TogetherOutcome::Acknowledged && r.inRoom == true && r.room &&
            send(TogetherEnd{r.room->id}, [this](const TogetherResult&) { createRoom(); }))
            return;
        createRoom();
    });
    if (!sent)
        end(Reason::Failed, false);
    return m_state == State::Starting;
}

void TogetherSession::createRoom()
{
    if (m_state != State::Starting)
        return;
    const auto sent = send(TogetherCreate{}, [this](const TogetherResult& r) {
        if (r.outcome != TogetherOutcome::Acknowledged || !r.room) {
            end(r.outcome == TogetherOutcome::Rejected ? Reason::Rejected : Reason::Failed, false);
            return;
        }
        m_room = r.room->id;
        m_roomMayNeedEnd = true;
        m_creator = r.room->creatorId.value_or(m_me);
        m_members = r.room->members;
        replaceInitial();
    });
    if (!sent)
        end(Reason::Failed, false);
}

void TogetherSession::replaceInitial()
{
    if (!supportedLocalPlayback()) {
        end(Reason::UnsupportedSource, true);
        return;
    }
    const auto list = localList();
    if (list.display.isEmpty()) {
        end(Reason::EmptyRoom, true);
        return;
    }
    // The source-restricted reload clears the position. Carry over the anchor's progress,
    // not the previous track's if the local queue chose a different anchor.
    const auto at = now();
    const bool on = playing(m_local);
    const auto previousLoad = m_local.token;
    const auto loadRevision = m_player.intentRevision().first;
    const TogetherReportedPlay play{
        .status = on ? TogetherPlayStatus::Play : TogetherPlayStatus::Pause,
        .target = list.anchor,
        .progressMs = m_local.song == list.anchor ? m_local.positionMs : 0};
    const QPointer<TogetherSession> self(this);
    const auto generation = m_generation;
    m_initialPlay.emplace(); // catch a local seek even from a synchronous rebuild observer
    const bool ok = rebuild(effective(list.display, list.random, list.mode), list.mode, &play);
    if (!self || generation != m_generation || m_state != State::Starting)
        return;
    if (!ok || m_player.intentRevision().first != loadRevision + 1 ||
        m_local.song != list.anchor || m_local.token == previousLoad || playing(m_local) != on) {
        end(Reason::Failed, true);
        return;
    }
    m_forceRoomReload = false;
    m_seek = PendingSeek{list.anchor, play.progressMs, at, on};
    m_initialPlay->load = m_local.token;
    m_initialTimer.start(m_timing.initialMs);
    m_display = list.display;
    m_random = list.random;
    m_mode = list.mode;
    m_versions = {{m_me, 0}};
    const auto sent = send(
        TogetherReplaceQueue{m_room, list, m_versions, m_seq++}, [this](const TogetherResult& r) {
            if (m_state != State::Starting || !m_initialPlay)
                return;
            if (r.outcome != TogetherOutcome::Acknowledged) {
                end(r.outcome == TogetherOutcome::Rejected ? Reason::Rejected : Reason::Failed,
                    true);
                return;
            }
            m_initialPlay->queueAcknowledged = true;
            advanceInitialPlay();
        });
    if (!self || generation != m_generation || m_state != State::Starting)
        return;
    if (!sent)
        end(Reason::Failed, true);
    else
        advanceInitialPlay();
}

void TogetherSession::advanceInitialPlay()
{
    if (m_state != State::Starting || !m_initialPlay)
        return;
    const auto load = m_initialPlay->load;
    if (m_player.playback().token != load || m_local.state == PlaybackState::Failed ||
        m_local.state == PlaybackState::Ended) {
        end(Reason::Failed, true);
        return;
    }
    const QPointer<TogetherSession> self(this);
    const auto generation = m_generation;
    const bool seekAccepted = seekPending();
    if (!self || generation != m_generation || m_state != State::Starting || !m_initialPlay)
        return;
    if (!seekAccepted || m_player.playback().token != load) {
        end(Reason::Failed, true);
        return;
    }
    // Both the room queue and the reloaded track must be ready. A seek command being
    // accepted is not enough: wait until the new load reports its restored position.
    if (!m_initialPlay->queueAcknowledged || m_seek || m_initialPlay->restore)
        return;

    const auto song = m_local.song;
    const bool on = playing(m_local);
    const auto progress = std::clamp<qint64>(m_local.positionMs, 0, kProgressMax);
    m_initialPlay.reset();
    m_initialTimer.stop();
    m_expect.reset();
    const auto action = on ? TogetherPlayAction::Play : TogetherPlayAction::Pause;
    const auto status = on ? TogetherPlayStatus::Play : TogetherPlayStatus::Pause;
    const bool sent =
        sendPlay({m_room, action, song, song, status, progress, 0, TogetherTrigger::Manual});
    if (!self || generation != m_generation || m_state != State::Starting)
        return;
    if (sent && m_player.playback().token == load)
        activate();
    else
        end(Reason::Failed, true);
}

bool TogetherSession::join(const Invite& invite)
{
    const auto s = m_facade.snapshot();
    if (m_state != State::Idle || m_facade.state() != BackendState::Ready ||
        s.phase != SessionPhase::Authenticated || !validTogetherUser(s.accountId) ||
        !invite.room.isValid() || !validTogetherUser(invite.inviterId) ||
        invite.inviterId == s.accountId)
        return false;
    if (!supportedLocalPlayback())
        return false;
    begin();
    if (m_state != State::Starting)
        return false;
    m_joining = true;
    m_room = invite.room;
    m_inviter = invite.inviterId;
    log::info(lcTogether, "together.start", {"join", true});
    emit changed();
    const auto sent = send(TogetherCheck{m_room}, [this](const TogetherResult& r) {
        if (r.outcome != TogetherOutcome::Acknowledged) {
            end(r.outcome == TogetherOutcome::Rejected ? Reason::Rejected : Reason::Failed, false);
            return;
        }
        if (r.joinable != true) {
            end(Reason::NotJoinable, false);
            return;
        }
        // The acceptance may reach the service even if we cancel while awaiting its reply.
        m_roomMayNeedEnd = true;
        const auto sentJoin =
            send(TogetherJoin{m_room, m_inviter}, [this](const TogetherResult& r) { joined(r); });
        if (!sentJoin)
            end(Reason::Failed, false);
    });
    if (!sent)
        end(Reason::Failed, false);
    return m_state == State::Starting;
}

void TogetherSession::joined(const TogetherResult& r)
{
    if (r.outcome != TogetherOutcome::Acknowledged || !r.room) {
        end(r.outcome == TogetherOutcome::Rejected ? Reason::Rejected : Reason::Failed, false);
        return;
    }
    m_creator = r.room->creatorId.value_or(m_inviter);
    m_members = r.room->members;
    readRoom();
}

bool TogetherSession::resume(const Saved& saved)
{
    const auto s = m_facade.snapshot();
    if (m_state != State::Idle || m_facade.state() != BackendState::Ready ||
        s.phase != SessionPhase::Authenticated || !validTogetherUser(s.accountId) ||
        saved.accountId != s.accountId || !saved.room.isValid())
        return false;
    if (!supportedLocalPlayback())
        return false;
    begin();
    if (m_state != State::Starting)
        return false;
    m_joining = saved.joining;
    m_resuming = true;
    m_room = saved.room;
    m_roomMayNeedEnd = true; // this account was already in the saved room
    log::info(lcTogether, "together.start", {{"join", m_joining}, {"resume", true}});
    emit changed();
    // As the app does after a restart: still in this room, then carry on in it.
    const auto sent = send(TogetherStatus{}, [this](const TogetherResult& r) {
        if (r.outcome != TogetherOutcome::Acknowledged) {
            end(r.outcome == TogetherOutcome::Rejected ? Reason::Rejected : Reason::Failed, false);
            return;
        }
        if (r.inRoom != true || !r.room || r.room->id != m_room) {
            end(Reason::RoomEnded, false);
            return;
        }
        m_creator = r.room->creatorId.value_or(m_joining ? QString() : m_me);
        m_members = r.room->members;
        readRoom();
    });
    if (!sent)
        end(Reason::Failed, false);
    return m_state == State::Starting;
}

void TogetherSession::readRoom()
{
    const auto sent = send(TogetherQueue{m_room, localList()}, [this](const TogetherResult& r) {
        if (r.outcome != TogetherOutcome::Acknowledged || !r.playlist) {
            end(roomOver(r) ? Reason::RoomEnded : Reason::Failed, !roomOver(r));
            return;
        }
        const auto& p = *r.playlist;
        if (effective(p.display, p.random, p.mode.value_or(TogetherPlayMode::OrderLoop))
                .isEmpty()) {
            end(Reason::EmptyRoom, true);
            return;
        }
        const QPointer<TogetherSession> self(this);
        const auto generation = m_generation;
        if (!applyList(p, r.reportedPlay ? &*r.reportedPlay : nullptr) || !self ||
            generation != m_generation || m_state != State::Starting)
            return;
        if (r.reportedPlay)
            applyPlay(*r.reportedPlay, true);
        // Tells the service a member who accepted has the room's list.
        if (!m_resuming)
            send(TogetherSyncNotice{m_room}, [](const TogetherResult&) {});
        activate();
    });
    if (!sent)
        end(Reason::Failed, true);
}

void TogetherSession::activate()
{
    if (m_state != State::Starting)
        return;
    m_state = State::Active;
    m_lastOk = now();
    log::info(lcTogether, "together.active",
              {{"join", m_joining},
               {"resume", m_resuming},
               {"members", m_members.size()},
               {"songs", roomOrder().size()}});
    m_pollTimer.start(m_timing.pollMs);
    m_statusTimer.start(m_timing.statusMs);
    m_beatTimer.start(m_timing.heartbeatMs);
    emit changed();
    QTimer::singleShot(0, this, [this, generation = m_generation] {
        if (m_generation == generation && m_state == State::Active)
            heartbeat();
    });
}

// ---- the loop ----

bool TogetherSession::roomOver(const TogetherResult& r) const
{
    return (r.outcome == TogetherOutcome::Rejected && r.providerCode == kRoomEndedCode) ||
           r.resultType == u"ERROR_ROOM_INVALID";
}

void TogetherSession::readFailed(const TogetherResult& r)
{
    if (roomOver(r)) {
        end(Reason::RoomEnded, false);
        return;
    }
    if (now() - m_lastOk >= m_timing.lostMs) {
        log::warn(lcTogether, "together.connection_lost", {"error", r.error});
        end(Reason::ConnectionLost, true);
        return;
    }
    if (now() - m_lastOk >= 2 * m_timing.pollMs)
        setConnected(false);
}

void TogetherSession::setConnected(bool connected)
{
    if (m_connected == connected)
        return;
    m_connected = connected;
    log::info(lcTogether, "together.connected", {"connected", connected});
    emit changed();
}

void TogetherSession::poll()
{
    if (m_state != State::Active || m_polling)
        return;
    m_polling = send(TogetherQueue{m_room, ownList()}, [this](const TogetherResult& r) {
        m_polling = 0;
        if (m_state != State::Active)
            return;
        if (r.outcome != TogetherOutcome::Acknowledged || !r.playlist) {
            readFailed(r);
            return;
        }
        const QPointer<TogetherSession> self(this);
        const auto generation = m_generation;
        m_lastOk = now();
        setConnected(true);
        if (!self || generation != m_generation || m_state != State::Active)
            return;
        // Only a command still to be applied says where a new list starts.
        const auto& play = r.reportedPlay;
        const bool due = play && play->userId != m_me &&
                         (play->serverSeq > m_serverSeq || play->serverSeq == m_unplaced);
        if (applyList(*r.playlist, due ? &*play : nullptr) && self &&
            generation == m_generation && m_state == State::Active && play)
            applyPlay(*play, false);
    });
    if (!m_polling)
        readFailed({});
}

void TogetherSession::status()
{
    if (m_state != State::Active || m_statusing)
        return;
    m_statusing = send(TogetherStatus{}, [this](const TogetherResult& r) {
        m_statusing = 0;
        if (m_state != State::Active || r.outcome != TogetherOutcome::Acknowledged)
            return;
        if (r.inRoom == false || (r.room && r.room->id != m_room)) {
            end(Reason::RoomEnded, false);
            return;
        }
        if (r.room &&
            (r.room->members != m_members || r.room->creatorId.value_or(m_creator) != m_creator)) {
            m_members = r.room->members;
            m_creator = r.room->creatorId.value_or(m_creator);
            log::info(lcTogether, "together.members", {"count", m_members.size()});
            emit changed();
        }
    });
}

void TogetherSession::heartbeat()
{
    if (m_state != State::Active || m_beating || !supportedLocalPlayback())
        return;
    const auto order = roomOrder();
    SongId song = order.contains(m_local.song) ? m_local.song : SongId{};
    if (song.value.isEmpty() && !order.isEmpty())
        song = order.first();
    if (!validMusicId(song.value))
        return;
    const auto progress =
        song == m_local.song ? std::clamp<qint64>(m_local.positionMs, 0, kProgressMax) : 0;
    m_beatSentAt = now();
    m_beating = send(
        TogetherHeartbeat{m_room, song,
                          playing(m_local) ? TogetherPlayStatus::Play : TogetherPlayStatus::Pause,
                          progress, m_versions},
        [this](const TogetherResult& r) {
            m_beating = 0;
            if (m_state != State::Active)
                return;
            if (roomOver(r)) {
                end(Reason::RoomEnded, false);
                return;
            }
            if (r.serverTimeMs) {
                const auto at = now();
                m_offset = *r.serverTimeMs - (m_beatSentAt + (at - m_beatSentAt) / 2);
            }
        });
}

void TogetherSession::stopAll()
{
    m_player.setInRoom(false);
    for (auto* t : {&m_pollTimer, &m_statusTimer, &m_beatTimer, &m_reportTimer, &m_replaceTimer,
                    &m_initialTimer})
        t->stop();
    for (auto it = m_pending.cbegin(); it != m_pending.cend(); ++it)
        if (it.key() != m_leaving)
            m_facade.cancelTogether(it.key());
    const auto leaving = m_pending.take(m_leaving);
    m_pending.clear();
    if (m_leaving && leaving)
        m_pending.insert(m_leaving, leaving);
    m_polling = m_statusing = m_beating = 0;
    m_expect.reset();
    m_seek.reset();
    m_initialPlay.reset();
    m_out.reset();
    m_replace.reset();
}

void TogetherSession::end(Reason reason, bool sendEnd)
{
    if (m_state == State::Idle)
        return;
    const auto room = m_room;
    const bool canEndRoom = m_roomMayNeedEnd && room.isValid();
    stopAll();
    if (reason == Reason::Left && m_state != State::Leaving && canEndRoom) {
        m_state = State::Leaving;
        m_leaving = send(TogetherEnd{room}, [this](const TogetherResult&) {
            m_leaving = 0;
            m_leaveTimer.stop();
            end(Reason::Left, false);
        });
        if (m_leaving) {
            m_leaveTimer.start(m_timing.leaveMs);
            emit changed();
            return;
        }
    } else if (sendEnd && canEndRoom && reason != Reason::Left) {
        send(TogetherEnd{room}, [](const TogetherResult&) {}); // best effort
    }
    m_leaveTimer.stop();
    m_leaving = 0;
    m_state = State::Idle;
    log::info(lcTogether, "together.end", {"reason", reason});
    // Results still in flight (the best-effort end) belong to the session that ended.
    ++m_generation;
    m_room = {};
    m_roomMayNeedEnd = false;
    m_members.clear();
    m_creator.clear();
    m_connected = true;
    const auto generation = m_generation;
    const QPointer<TogetherSession> self(this);
    m_player.setBiliSourcePermitted(true);
    if (!self || m_generation != generation || m_state != State::Idle)
        return;
    emit changed();
    if (self && m_generation == generation && m_state == State::Idle)
        emit ended(reason);
}

void TogetherSession::leave()
{
    if (m_state == State::Starting || m_state == State::Active)
        end(Reason::Left, true);
}

void TogetherSession::close()
{
    // The official app keeps the room when it goes away; resume() picks it up again.
    if (m_state != State::Idle)
        log::info(lcTogether, "together.close", {"state", m_state});
    disconnect(&m_facade, nullptr, this, nullptr);
    disconnect(&m_player, nullptr, this, nullptr);
    stopAll();
    m_leaveTimer.stop();
    ++m_generation;
    m_player.setBiliSourcePermitted(true);
}

std::optional<TogetherSession::Saved> TogetherSession::saved() const
{
    if (m_state != State::Active || !m_room.isValid() || m_me.isEmpty())
        return std::nullopt;
    return Saved{m_room, m_me, m_joining};
}

QString TogetherSession::shareLink() const
{
    if (m_state != State::Active || !m_room.isValid() || m_me.isEmpty())
        return {};
    QUrl url(kShareLink);
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("roomId"), m_room.value);
    q.addQueryItem(QStringLiteral("inviterId"), m_me);
    if (const auto order = roomOrder(); order.contains(m_local.song))
        q.addQueryItem(QStringLiteral("songId"), m_local.song.value);
    url.setQuery(q);
    return url.toString(QUrl::FullyEncoded);
}

// ---- the room's state applied locally ----

qint64 TogetherSession::sinceServer(qint64 serverSeq, bool first) const
{
    // serverSeq is the service's clock when it took the command (2026-11-22 observed). The
    // command a room is joined or resumed at may be old, and comes before the first heartbeat
    // tells the offset: the local clock stands in then (a position past the song's end is
    // not sought).
    if (serverSeq <= 0 || (!m_offset && !first))
        return 0;
    return std::clamp<qint64>(now() + m_offset.value_or(0) - serverSeq, 0,
                              first ? kProgressMax : 10000);
}

QList<SongId> TogetherSession::roomOrder() const { return effective(m_display, m_random, m_mode); }
bool TogetherSession::inStep() const
{
    return localOrder() == roomOrder().mid(0, kTogetherSongsMax);
}

bool TogetherSession::applyList(const TogetherPlaylist& p, const TogetherReportedPlay* play)
{
    // A REPLACE this client sent and the service has not taken yet: the read is older.
    for (const auto& v : p.versions)
        for (const auto& mine : std::as_const(m_versions))
            if (v.userId == m_me && mine.userId == m_me && v.version < mine.version)
                return false;
    // A failed REPLACE is reconciled on the next read; don't undo an in-flight edit.
    if (m_replace) {
        if (!m_replace->outcome)
            return false;
        const bool taken = *m_replace->outcome == TogetherOutcome::Unknown &&
                           std::any_of(p.versions.cbegin(), p.versions.cend(), [this](auto& v) {
                               return v.userId == m_me && v.version >= m_replace->version;
                           });
        if (taken) {
            // A matching read can omit both lists. Start with the exact request the
            // server accepted, then apply any explicit changes in this reply.
            const QPointer<TogetherSession> self(this);
            const auto generation = m_generation;
            confirmReplace();
            if (!self || generation != m_generation || m_state != State::Active)
                return false;
        } else {
            const auto& list = m_replace->list;
            const bool edited = localOrder() != effective(list.display, list.random, list.mode);
            const bool rejected = *m_replace->outcome == TogetherOutcome::Rejected;
            m_replace.reset();
            if (edited)
                m_replaceTries = 0;
            if (edited || (!rejected && m_replaceTries < kReplaceTries)) {
                m_replaceTimer.start(m_timing.replaceMs);
                return false;
            }
            // Rejected or exhausted: follow the room, never report the unsent song.
            m_replaceTries = 0;
            m_out.reset();
            m_reportTimer.stop();
        }
    }
    // A newer local edit must reach the service before a read can replace it.
    if (m_replaceTimer.isActive() || (m_out && !inStep()))
        return false;
    if (!p.versions.isEmpty())
        m_versions = p.versions;
    // An unchanged list may come back empty: keep the last one then.
    if (p.displayChanged || !p.display.isEmpty())
        m_display = p.display;
    if (p.randomChanged || !p.random.isEmpty())
        m_random = p.random;
    const bool modeChanged = p.mode && *p.mode != m_mode;
    if (p.mode)
        m_mode = *p.mode;
    // The local queue holds the first kTogetherSongsMax songs of a longer list.
    const auto order = roomOrder().mid(0, kTogetherSongsMax);
    if (!order.isEmpty() && (order != localOrder() || m_forceRoomReload)) {
        const QPointer<TogetherSession> self(this);
        const auto generation = m_generation;
        const auto state = m_state;
        const bool ok = rebuild(order, m_mode, play);
        if (!self || generation != m_generation || state != m_state)
            return false;
        if (!ok) {
            end(Reason::Failed, true);
            return false;
        }
        m_forceRoomReload = false;
    } else if (modeChanged) {
        // The same songs: only the repeat may differ.
        const auto q = m_player.queue();
        const bool one = m_mode == TogetherPlayMode::SingleLoop;
        if (one != (q.repeat == QueueRepeat::One) && !q.heartbeat) {
            m_rebuilding = true;
            const QPointer<TogetherSession> self(this);
            m_player.setModes(q.order, one ? QueueRepeat::One : QueueRepeat::All);
            if (!self)
                return false;
            m_rebuilding = false;
        }
    }
    return true;
}

qsizetype TogetherSession::placeOf(const QList<SongId>& order) const
{
    // A song may be in the list more than once: the place whose neighbours are the same as
    // here, then the one nearest to the place here.
    const auto window = localWindow();
    const auto active = m_player.queue().active;
    const auto here = std::distance(
        window.cbegin(), std::find_if(window.cbegin(), window.cend(),
                                      [&](const QueueEntry& e) { return e.id == active; }));
    const auto same = [&](qsizetype at, qsizetype step) {
        const auto a = here + step, b = at + step;
        return a >= 0 && a < window.size() && b >= 0 && b < order.size() &&
               window.at(a).song == order.at(b);
    };
    qsizetype best = -1;
    int bestSame = 0;
    for (auto at = order.indexOf(m_local.song); at >= 0; at = order.indexOf(m_local.song, at + 1)) {
        const int neighbours = int(same(at, -1)) + int(same(at, 1));
        if (best < 0 || neighbours > bestSame ||
            (neighbours == bestSame && std::abs(at - here) < std::abs(best - here))) {
            best = at;
            bestSame = neighbours;
        }
    }
    return best;
}

bool TogetherSession::rebuild(const QList<SongId>& order, TogetherPlayMode mode,
                              const TogetherReportedPlay* play)
{
    qsizetype start = 0;
    if (play && order.contains(play->target))
        start = order.indexOf(play->target);
    else if (order.contains(m_local.song))
        start = placeOf(order);
    const auto repeat = mode == TogetherPlayMode::SingleLoop ? QueueRepeat::One : QueueRepeat::All;
    if (m_seek && m_seek->song != order[start])
        m_seek.reset();
    const QPointer<TogetherSession> self(this);
    const auto generation = m_generation;
    const auto state = m_state;
    // Entry must retire even a matching load: it could still resolve to Bilibili.
    // Later room edits can keep the source-restricted load and its position.
    if (!m_forceRoomReload && validMusicId(m_local.song.value) && order[start] == m_local.song) {
        m_rebuilding = true;
        const bool kept =
            m_player.replaceQueueKeepingActive(order, start, QueueOrder::Sequential, repeat);
        if (!self)
            return false;
        m_rebuilding = false;
        if (generation != m_generation || state != m_state)
            return false;
        if (kept) {
            log::info(lcTogether, "together.list",
                      {{"songs", order.size()}, {"mode", int(mode)}, {"keep", true}});
            return true;
        }
    }
    // replaceQueue plays; the command (applied next) or the earlier state decides. The
    // player reports what it does at once, so the expectation comes first.
    const bool on = play ? play->status == TogetherPlayStatus::Play : playing(m_local);
    m_expect = Expect{.song = order[start], .playing = on, .until = now() + m_timing.settleMs};
    log::info(lcTogether, "together.list", {{"songs", order.size()}, {"mode", int(mode)}});
    m_rebuilding = true;
    // Creating a room from a long queue sends only a window. Reload the anchor under
    // the room's source policy without discarding the rest or reshuffling the queue.
    const auto queue = m_player.queue();
    const bool reloadAnchor = m_initialPlay && queue.entries.size() > kTogetherSongsMax &&
                              !queue.heartbeat && m_player.mode() == ListeningMode::Queue &&
                              m_local.song == order[start] && !queue.active.isNull();
    const bool ok = reloadAnchor ? m_player.select(queue.active)
                                 : m_player.replaceQueue(order, start, m_quality());
    if (!self)
        return false;
    if (generation != m_generation || state != m_state) {
        m_rebuilding = false;
        return false;
    }
    if (ok)
        m_player.setModes(reloadAnchor ? queue.order : QueueOrder::Sequential, repeat);
    if (!self)
        return false;
    m_rebuilding = false;
    if (generation != m_generation || state != m_state)
        return false;
    if (!ok) {
        log::warn(lcTogether, "together.list_not_applied", {"songs", order.size()});
        return false;
    }
    if (!on)
        m_player.pause();
    return self && generation == m_generation && state == m_state;
}

void TogetherSession::applyPlay(const TogetherReportedPlay& c, bool force)
{
    const auto order = localOrder();
    const bool placed = order.contains(c.target);
    // One seen before is due once its song is in the list.
    if (!force && c.serverSeq <= m_serverSeq && !(c.serverSeq == m_unplaced && placed))
        return;
    m_unplaced = -1;
    m_serverSeq = std::max(m_serverSeq, c.serverSeq);
    // Forced (joining or resuming) the last command is the room's state, whoever sent it.
    if (!force && (c.userId == m_me || c.serverSeq <= 0))
        return;
    if (!placed)
        m_unplaced = c.serverSeq; // its list is still to come
    const auto target = placed ? c.target : m_local.song;
    if (!validMusicId(target.value))
        return;
    const bool on = c.status == TogetherPlayStatus::Play;
    const auto position = std::clamp<qint64>(
        c.progressMs + (on ? sinceServer(c.serverSeq, force) : 0), 0, kProgressMax);
    log::debug(lcTogether, "together.apply",
               {{"action", c.action}, {"play", on}, {"song_changes", target != m_local.song}});
    m_expect = Expect{.song = target, .playing = on, .until = now() + m_timing.settleMs};
    if (target != m_local.song) {
        const auto q = m_player.queue();
        const auto playOrder = m_player.playOrder();
        for (const auto& id : playOrder) {
            const auto e = std::find_if(q.entries.cbegin(), q.entries.cend(),
                                        [&](const QueueEntry& x) { return x.id == id; });
            if (e != q.entries.cend() && e->song == target) {
                if (e->id != q.active)
                    m_player.select(e->id);
                break;
            }
        }
        m_seek = PendingSeek{target, position, now(), on};
    } else if (placed || force) { // the position is the target's
        const auto drift = std::abs(m_local.positionMs - position);
        if (c.action == TogetherPlayAction::Progress || drift > m_timing.correctMs)
            m_seek = PendingSeek{target, position, now(), on};
    }
    if (on && !playing(m_local))
        m_player.resume();
    else if (!on && playing(m_local))
        m_player.pause();
    seekPending();
}

bool TogetherSession::seekPending()
{
    if (!m_seek || m_local.song != m_seek->song || !m_local.seekable ||
        (m_local.state != PlaybackState::Playing && m_local.state != PlaybackState::Paused &&
         m_local.state != PlaybackState::Ready))
        return true;
    // The coordinator needs the duration to apply a seek. During creation use the same
    // duration when deciding whether a restoration target is still within the new clip.
    const bool initial = m_state == State::Starting && m_initialPlay.has_value();
    if (initial && !m_local.durationMs)
        return true;
    const auto target = m_seek->positionMs + (m_seek->playing ? now() - m_seek->at : 0);
    m_seek.reset();
    if (m_local.durationMs && target >= *m_local.durationMs)
        return true;
    if (std::abs(m_local.positionMs - target) <= 300)
        return true;
    if (initial) {
        const auto position = std::max<qint64>(target, 0);
        m_initialPlay->restore = InitialPlay::Restore{position};
        return m_player.seek(position);
    }
    if (!m_expect)
        m_expect = Expect{.song = m_local.song, .playing = playing(m_local)};
    m_expect->until = now() + m_timing.settleMs;
    m_expect->seeking = true;
    // No command is emitted on refusal, so the current expectation is still ours.
    if (m_player.seek(std::max<qint64>(target, 0)))
        return true;
    m_expect->seeking = false;
    return false;
}

// ---- local changes reported ----

bool TogetherSession::expecting() const { return m_expect && now() < m_expect->until; }
void TogetherSession::settle(const PlaybackSnapshot& s)
{
    // Done once the player shows the song in the state asked for, with no seek to come.
    if (m_expect && s.song == m_expect->song && playing(s) == m_expect->playing &&
        !m_expect->seeking && !m_seek &&
        (s.state == PlaybackState::Playing || s.state == PlaybackState::Paused))
        m_expect.reset();
}

void TogetherSession::playbackRequested(const PlaybackCommand& command)
{
    if (m_state != State::Starting || !m_initialPlay || command.action != PlaybackAction::Seek)
        return;
    // The facade emits locally accepted seeks synchronously, before the engine can coalesce
    // them. Only seekPending() arms a submission; any other local seek supersedes the opening.
    auto& restore = m_initialPlay->restore;
    if (restore && !restore->submitted && command.token == m_initialPlay->load &&
        command.positionMs == restore->targetMs) {
        restore->submitted = true;
        return;
    }
    end(Reason::Failed, true);
}

void TogetherSession::playbackChanged(const PlaybackSnapshot& s)
{
    const auto old = m_local;
    m_local = s;
    if (m_state != State::Idle && !supportedLocalPlayback()) {
        end(Reason::UnsupportedSource, true);
        return;
    }
    if (m_state == State::Starting && m_initialPlay) {
        if (!m_initialPlay->load.generation)
            return; // the synchronous rebuild has not yet handed us its new load
        auto& restore = m_initialPlay->restore;
        // A same-load revision can also come from the engine reopening an audio device.
        if (restore && restore->submitted && s.token == m_initialPlay->load &&
            s.token == old.token && s.seekRevision > old.seekRevision &&
            s.positionMs == restore->targetMs)
            restore.reset();
        advanceInitialPlay();
        return;
    }
    if (m_state != State::Active)
        return;
    seekPending();
    if (!validMusicId(s.song.value))
        return;
    if (!expecting())
        m_expect.reset();
    std::optional<TogetherPlayAction> action;
    auto trigger = TogetherTrigger::Manual;
    if (s.song != old.song) {
        // Ended, or played on into the preloaded next song (gapless) near its end.
        const auto order = localOrder();
        const auto at = order.indexOf(old.song);
        const bool ended = old.state == PlaybackState::Ended ||
                           (at >= 0 && order.value((at + 1) % order.size()) == s.song &&
                            old.durationMs && old.positionMs >= *old.durationMs - 3000);
        action = ended ? TogetherPlayAction::Next : TogetherPlayAction::Goto;
        trigger = ended ? TogetherTrigger::Auto : TogetherTrigger::Manual;
    } else if (playing(s) != playing(old))
        action = playing(s) ? TogetherPlayAction::Play : TogetherPlayAction::Pause;
    else if (s.token == old.token && s.seekRevision > old.seekRevision)
        action = TogetherPlayAction::Progress;
    if (!action) {
        if (m_expect)
            settle(s);
        return;
    }
    if (expecting()) {
        // What this session asked the player to do: the song, play/pause or the position.
        const bool same = s.song == m_expect->song;
        bool absorbed = false;
        if (*action == TogetherPlayAction::Goto || *action == TogetherPlayAction::Next)
            absorbed = same;
        else if (*action == TogetherPlayAction::Progress)
            absorbed = same && std::exchange(m_expect->seeking, false);
        else
            absorbed = same && playing(s) == m_expect->playing;
        if (absorbed) {
            settle(s);
            return;
        }
    }
    m_expect.reset();
    m_unplaced = -1; // the user's own choice is newer
    // A song of a new local list is sent after that list (sendLocalPlay).
    if (!roomOrder().contains(s.song) && !localOrder().contains(s.song))
        return;
    const auto former = m_out && (m_out->action == TogetherPlayAction::Goto ||
                                  m_out->action == TogetherPlayAction::Next)
                            ? m_out->former
                            : (validMusicId(old.song.value) ? old.song : s.song);
    m_out = TogetherPlay{m_room,
                         *action,
                         former,
                         s.song,
                         playing(s) ? TogetherPlayStatus::Play : TogetherPlayStatus::Pause,
                         std::clamp<qint64>(s.song == old.song ? s.positionMs : 0, 0, kProgressMax),
                         0,
                         trigger};
    m_reportTimer.start(m_timing.reportMs);
}

void TogetherSession::sendLocalPlay()
{
    if (!m_out || m_state != State::Active)
        return;
    // Keep a single, coalesced command even when the list is still in flight. The
    // acknowledgement wakes it up only after the newest queue has reached the room.
    if (m_replace || m_replaceTimer.isActive())
        return;
    if (!inStep()) {
        m_replaceTimer.start(m_timing.replaceMs);
        return;
    }
    auto p = *std::exchange(m_out, std::nullopt);
    if (m_local.song != p.target || !roomOrder().contains(p.target))
        return;
    if (p.action != TogetherPlayAction::Goto && p.action != TogetherPlayAction::Next)
        p.progressMs = std::clamp<qint64>(m_local.positionMs, 0, kProgressMax);
    sendPlay(p);
}

bool TogetherSession::sendPlay(TogetherPlay p)
{
    if (!supportedLocalPlayback())
        return false;
    p.clientSeq = m_seq++;
    log::debug(lcTogether, "together.report", {{"action", p.action}, {"seq", p.clientSeq}});
    return send(p, [](const TogetherResult&) {}) != 0;
}

void TogetherSession::queueChanged()
{
    if (m_state != State::Idle && !supportedLocalPlayback()) {
        end(Reason::UnsupportedSource, true);
        return;
    }
    if (m_state != State::Active || m_rebuilding)
        return;
    const auto order = localOrder();
    if (order.isEmpty() || order == roomOrder().mid(0, kTogetherSongsMax))
        return;
    m_unplaced = -1;
    if (m_replace) // compare the latest queue with the sent snapshot when it settles
        return;
    m_replaceTries = 0;
    m_replaceTimer.start(m_timing.replaceMs);
}

void TogetherSession::sendReplace()
{
    if (m_state != State::Active || m_replace || !supportedLocalPlayback())
        return;
    const auto list = localList();
    if (list.display.isEmpty() ||
        effective(list.display, list.random, list.mode) == roomOrder().mid(0, kTogetherSongsMax)) {
        if (list.display.isEmpty())
            m_out.reset();
        else if (!m_reportTimer.isActive())
            sendLocalPlay();
        return;
    }
    auto versions = m_versions;
    const auto mine = std::find_if(versions.begin(), versions.end(),
                                   [&](const TogetherVersion& v) { return v.userId == m_me; });
    qint64 version = 0;
    if (mine != versions.end())
        version = ++mine->version;
    else
        versions.append({m_me, version});

    m_replace = PendingReplace{list, versions, version, std::nullopt};
    ++m_replaceTries;
    log::info(lcTogether, "together.replace", {"songs", list.display.size()});
    const auto sent = send(TogetherReplaceQueue{m_room, list, versions, m_seq++},
                           [this](const TogetherResult& r) {
                               if (m_state != State::Active || !m_replace)
                                   return;
                               if (r.outcome == TogetherOutcome::Acknowledged) {
                                   confirmReplace();
                                   return;
                               }
                               log::warn(lcTogether, "together.replace_failed",
                                         {{"outcome", r.outcome}, {"error", r.error}});
                               m_replace->outcome = r.outcome;
                           });
    // A full facade queue returns zero without a completion. Wait for a successful
    // poll before trying again, just as for an asynchronous NotSent result.
    if (!sent)
        m_replace->outcome = TogetherOutcome::NotSent;
}

void TogetherSession::confirmReplace()
{
    m_display = m_replace->list.display;
    m_random = m_replace->list.random;
    m_mode = m_replace->list.mode;
    m_versions = m_replace->versions;
    m_replace.reset();
    m_replaceTries = 0;
    if (!inStep())
        m_replaceTimer.start(m_timing.replaceMs);
    else if (m_out && !m_reportTimer.isActive())
        m_reportTimer.start(0);
    emit listSent();
}

// ---- the local queue described ----

QList<QueueEntry> TogetherSession::localWindow() const
{
    const auto q = m_player.queue();
    QHash<QUuid, qsizetype> byEntry;
    for (qsizetype i = 0; i < q.entries.size(); ++i)
        byEntry.insert(q.entries.at(i).id, i);
    QList<QueueEntry> entries;
    QList<SongId> songs;
    qsizetype active = -1;
    for (const auto& id : m_player.playOrder()) {
        const auto i = byEntry.value(id, -1);
        if (i < 0 || !validMusicId(q.entries.at(i).song.value))
            continue;
        if (id == q.active)
            active = entries.size();
        entries.append(q.entries.at(i));
        songs.append(q.entries.at(i).song);
    }
    const auto room = m_replace ? effective(m_replace->list.display, m_replace->list.random,
                                             m_replace->list.mode)
                                : roomOrder();
    return entries.mid(windowStart(songs, active, room), kTogetherSongsMax);
}

QList<SongId> TogetherSession::localOrder() const
{
    QList<SongId> out;
    for (const auto& e : localWindow())
        out.append(e.song);
    return out;
}

TogetherList TogetherSession::localList() const
{
    const auto q = m_player.queue();
    const auto window = localWindow();
    // SingleLoop has no separate random order on the wire. When the user came from
    // shuffle, send the actual play window as display, including its anchor index.
    const bool shuffled = q.order == QueueOrder::Shuffle && q.repeat != QueueRepeat::One;
    QSet<QUuid> sent;
    if (shuffled)
        for (const auto& e : window)
            sent.insert(e.id);
    TogetherList list;
    for (const auto& e : shuffled ? q.entries : window) {
        if (shuffled && !sent.contains(e.id))
            continue;
        if (e.id == q.active) {
            list.anchor = e.song;
            list.anchorPosition = list.display.size();
        }
        list.display.append(e.song);
    }
    if (list.anchor.value.isEmpty() && !list.display.isEmpty()) {
        list.anchor = list.display.first();
        list.anchorPosition = 0;
    }
    if (q.repeat == QueueRepeat::One)
        list.mode = TogetherPlayMode::SingleLoop;
    else if (shuffled) {
        list.mode = TogetherPlayMode::Random;
        for (const auto& e : window)
            list.random.append(e.song);
    }
    return list; // send() validates the list; never silently change its play mode
}

TogetherList TogetherSession::ownList() const
{
    // In step with the room: its lists, at the song playing here.
    if (inStep() && !m_display.isEmpty()) {
        TogetherList list;
        list.display = m_display.mid(0, kTogetherSongsMax);
        list.random = m_random.size() == list.display.size() ? m_random : QList<SongId>{};
        list.mode = m_mode;
        const auto i = list.display.indexOf(m_local.song);
        if (i >= 0) {
            list.anchor = m_local.song;
            list.anchorPosition = i;
        }
        if (!validTogetherList(list))
            list.random.clear();
        if (validTogetherList(list))
            return list;
    }
    return localList();
}
} // namespace cirrus::application
