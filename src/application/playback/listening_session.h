#pragma once
#include "application/backend/backend_facade.h"
#include "listening_history.h"
#include "lyric_timeline.h"
#include "playback_queue.h"
#include <limits>
#include <utility>

namespace cirrus::application
{
class PersonalFmSource;
// Caller-thread Core orchestration over the ASYNC facade; never owns network/decoder objects.
// Facade must outlive this object. Use this as the sole playback command producer when using a
// queue.
class ListeningSession final : public QObject
{
    Q_OBJECT
  public:
    explicit ListeningSession(BackendFacade& backend, QObject* parent = nullptr);
    ListeningSession(BackendFacade& backend, PersonalFmSource& fm, QObject* parent = nullptr);
    ~ListeningSession() override;
    bool startFm(domain::AudioQuality quality = domain::AudioQuality::Standard,
                 domain::TransportIntent intent = domain::TransportIntent::Play);
    bool retryFm();
    // Plays a Personal FM restored at startup (restoredFm()) on: from `entry`, one of its
    // songs so far, or with a null entry from a new song after them (as next() would).
    bool resumeFm(QUuid entry, domain::AudioQuality quality = domain::AudioQuality::Standard);
    [[nodiscard]] domain::ListeningMode mode() const
    {
        return current() ? m_mode : domain::ListeningMode::Queue;
    }
    [[nodiscard]] bool waitingForFm() const
    {
        return mode() == domain::ListeningMode::PersonalFm && m_fmWaiting;
    }
    [[nodiscard]] bool fmBlocked() const { return waitingForFm() && m_fmBlocked; }
    // `origins`: where each song was picked from (one per song, or none), kept for local
    // statistics. `programs` (one per song, or none): the podcast program a song is the
    // track of; such an entry plays the track, has no lyrics and is recorded as the program.
    bool replaceQueue(const QList<domain::SongId>& songs, qsizetype startIndex = 0,
                      domain::AudioQuality quality = domain::AudioQuality::Standard,
                      const QList<domain::PlayOrigin>& origins = {},
                      const QList<domain::ProgramId>& programs = {});
    // Replaces the queue around the active song at `activeIndex` with `order`/`repeat` while
    // keeping the current load undisturbed (used when Listen Together adopts a normalized list
    // containing the song already playing).
    bool replaceQueueKeepingActive(const QList<domain::SongId>& songs, qsizetype activeIndex,
                                   domain::QueueOrder order, domain::QueueRepeat repeat);
    // 心动模式 (docs/tasks/heartbeat-mode.md §7.3, PlaybackQueue::enterHeartbeat): the queue
    // becomes `mix`. `keepPlaying`: the active song stays first and goes on undisturbed;
    // else the mix's first plays. Queue mode only; leaving it is setModes().
    // `activeAlg`: the playing song's mark from now on (keepPlaying).
    bool enterHeartbeat(const domain::PlaylistId& playlist, const QList<domain::QueueEntry>& mix,
                        bool keepPlaying,
                        domain::AudioQuality quality = domain::AudioQuality::Standard,
                        const QString& activeAlg = {});
    // Storage composition only. Never load/play/query during restoration. A Personal FM
    // (`mode`) comes back as its songs so far, shown as queue() until resumeFm() plays it.
    bool restoreQueue(const domain::QueueSnapshot& saved, domain::SessionSnapshot expected,
                      std::pair<quint64, quint64> expectedIntent,
                      domain::ListeningMode mode = domain::ListeningMode::Queue);
    // The restored queue is a Personal FM's (restoreQueue), not played since.
    [[nodiscard]] bool restoredFm() const
    {
        return m_restoredFm && m_mode == domain::ListeningMode::Queue && !current() &&
               queueContextMatches();
    }
    [[nodiscard]] domain::SessionToken queueContext() const { return m_queueContext; }
    bool append(const QList<domain::SongId>& songs, bool playNext = false,
                const domain::PlayOrigin& origin = {},
                const QList<domain::ProgramId>& programs = {});
    // `skipFailed` false: it stays when it can't play, whatever setSkipFailed() says (going
    // back: skipping on would return to the song the user came from).
    bool select(QUuid entry, bool skipFailed = true);
    bool remove(QUuid entry);
    // Moves an entry to place `to` of playOrder(); playback goes on.
    bool move(QUuid entry, qsizetype to);
    bool clear();
    bool next();
    bool previous();
    bool pause();
    bool resume();
    bool stop();
    void setBiliSourcePermitted(bool permit);
    bool seek(qint64 clipPositionMs);
    bool setVolume(float linear);
    bool setModes(domain::QueueOrder order, domain::QueueRepeat repeat);
    bool retryLyrics(domain::LoadToken expected);
    // Queue mode: skip unplayable songs up to the shared consecutive failure limit.
    // After a song that ended any failure skips; a song the user picked, and those
    // reached by skipping it, only for a failure of its own (domain::songUnplayable) and
    // while it was to play.
    // Off: a failed song stays. A setting, not a user's command; from the next failure on.
    void setSkipFailed(bool on) { m_skipFailed = on; }
    // Listening together: a song picked here or by another member stays when it can't play,
    // as skipping it would take it from everybody in the room.
    void setInRoom(bool on) { m_inRoom = on; }
    bool setLyricOffset(qint64 offsetMs);
    void clearHistory();
    void finishHistoryForStorage(); // composition shutdown only; never changes playback
    // Internal provenance/clock seam: NEVER serialize this session fingerprint.
    [[nodiscard]] domain::SessionSnapshot observationSource() const
    {
        return current() ? m_sourceSession : domain::SessionSnapshot{};
    }
    [[nodiscard]] std::optional<qint64> positionObservedAtMs() const
    {
        return current() ? m_positionObservedAt : std::nullopt;
    }
    [[nodiscard]] qint64 lyricOffsetMs() const { return m_userOffset; }
    [[nodiscard]] std::pair<quint64, quint64> intentRevision() const
    {
        return {m_revision, m_controlRevision};
    }
    [[nodiscard]] bool canGoNext() const;
    [[nodiscard]] bool canGoPrevious() const;
    [[nodiscard]] QList<domain::ListeningRecord> history() const
    {
        return m_backend.state() == BackendState::Ready &&
                       m_history.context() == m_backend.snapshot().token
                   ? m_history.records()
                   : QList<domain::ListeningRecord>{};
    }
    [[nodiscard]] domain::QueueSnapshot queue() const
    {
        return m_mode == domain::ListeningMode::Queue &&
                       (!m_queueContext.isValid() || queueContextMatches())
                   ? m_queue.snapshot()
                   : domain::QueueSnapshot{};
    }
    // Personal FM's songs so far, oldest first, the one playing (or the last one, while the
    // next is fetched) active; read on fmChanged. Empty outside Personal FM.
    [[nodiscard]] domain::QueueSnapshot fmQueue() const
    {
        return mode() == domain::ListeningMode::PersonalFm ? m_queue.snapshot()
                                                           : domain::QueueSnapshot{};
    }
    // queue()'s entry ids in play order; read on queueChanged. Empty when queue() is.
    [[nodiscard]] QList<QUuid> playOrder() const
    {
        return m_mode == domain::ListeningMode::Queue &&
                       (!m_queueContext.isValid() || queueContextMatches())
                   ? m_queue.playOrder()
                   : QList<QUuid>{};
    }
    [[nodiscard]] domain::PlaybackSnapshot playback() const
    {
        return current() ? m_playback : domain::PlaybackSnapshot{};
    }
    [[nodiscard]] domain::LyricsState lyricsState() const
    {
        return current() ? m_lyricsState : domain::LyricsState::None;
    }
    [[nodiscard]] std::optional<domain::SongLyrics> lyrics() const
    {
        return current() ? m_lyrics : std::nullopt;
    }
    [[nodiscard]] domain::LyricCursors cursors() const
    {
        return current() ? m_cursors : domain::LyricCursors{};
    }
  signals:
    void historyChanged(); // notification only, owning-thread getter; never a reporting event
    void
    listeningRecordChanged(cirrus::domain::StoredListeningRecord record); // private local store
    void reportingRecordChanged(cirrus::domain::StoredListeningRecord record,
                                cirrus::domain::SourceProvider provider);
    void failureStreakExceeded();
    void historyCleared(cirrus::domain::SessionSnapshot source);
    void historyStorageOverflow(); // explicit gap, not silent durable retention
    void fmChanged();              // notification only; read current mode/waiting/blocked getters
    void queueChanged(cirrus::domain::QueueSnapshot queue);
    void queueCleared(cirrus::domain::SessionSnapshot source); // explicit user clear, not reset
    void playbackChanged(cirrus::domain::PlaybackSnapshot snapshot);
    void lyricsChanged(cirrus::domain::LyricsState state);
    void lyricsFailed(cirrus::application::MusicFailure failure);
    void cursorsChanged(cirrus::domain::LyricCursors cursors);
    void lyricOffsetChanged(qint64 offsetMs);
    void
    advanceStopped(bool failed); // false=end of queue; true=bounded failure/busy, no retry loop
    // Queue mode: a song that can't play was skipped; `stopped`: after skipping some, the
    // last one failed too and playback stays there (with advanceStopped(true)).
    void failureSkipped(bool stopped);

  private:
    // What a load's failure does in Queue mode (setSkipFailed()): it stays, is skipped when
    // the song can't play, or is skipped whatever it is. Songs reached by skipping keep it.
    enum class OnFailure { Stay, SkipUnplayable, SkipAny };
    bool begin(PlaybackQueue candidate, domain::TransportIntent intent,
               domain::AudioQuality quality, bool automatic, bool fm = false,
               OnFailure onFailure = OnFailure::SkipUnplayable);
    // Takes `candidate` as the queue playing m_backend.playback() (accepted load).
    void commit(PlaybackQueue candidate, domain::TransportIntent intent,
                domain::AudioQuality quality, bool automatic, bool fm,
                domain::SessionSnapshot sourceSession, quint64 revision, OnFailure onFailure);
    // The next song is handed to the backend ahead of time so it follows without a gap
    // (docs/tasks/audio-engine.md §4.5); redone when the queue changes.
    void refreshPreload();
    // Personal FM's: the next of its songs so far after going back, else the supply's
    // first, looked at and taken only once it plays (docs/tasks/automix.md §7).
    void refreshFmPreload();
    [[nodiscard]] PlaybackQueue fmQueueWith(const domain::SongId& song) const;
    void requestPreload(domain::SongId song, QUuid entry, PlaybackQueue queue, bool fromFm);
    void adoptAdvance();
    bool enterFmWait(bool automatic, bool stopMedia);
    void scheduleFm();
    void consumeFm();
    void blockFm();
    void clearFmState();
    // The Personal FM song `step` places from the active one in fmQueue(), or null.
    [[nodiscard]] QUuid fmNeighbour(int step) const;
    bool playFm(QUuid entry, bool automatic);
    bool acceptLoadCommand(quint64 id, quint64 revision);
    bool stopPlayback(bool keepFmQueue);
    void receive(domain::PlaybackSnapshot snapshot);
    // Whether playback goes on after this load failed (setSkipFailed()).
    [[nodiscard]] bool skipsFailure() const;
    void advance(bool naturalEnd);
    void reset();
    void cancelLyrics();
    void requestLyrics();
    bool requestCurrentLyrics(const domain::PlaybackSourceSelection& selection, bool retry = false);
    void sourceSelected(domain::PlaybackSourceSelection selection);
    void refreshCursors();
    bool notifyHistory(bool notifyView = true);
    bool current() const;
    bool queueContextMatches() const { return m_queueContext == m_backend.snapshot().token; }
    void recordControlIntent()
    {
        if (m_controlRevision != std::numeric_limits<quint64>::max())
            ++m_controlRevision; // saturate: the native bridge refuses exhausted epochs
    }
    BackendFacade& m_backend;
    PersonalFmSource* m_fm = nullptr; // injected source and facade must outlive this session
    domain::ListeningMode m_mode = domain::ListeningMode::Queue;
    std::optional<domain::Song> m_fmPending;
    quint64 m_fmScheduledRevision = 0;
    static constexpr int FailureLimit = 10;
    int m_failureStreak = 0;
    qint64 m_lastObservedPlayedMs = 0;
    bool m_heard = false;
    bool m_permitBiliSource = true;
    bool m_failureStopNotified = false;
    std::optional<quint64> m_pendingFailureStop;
    void stopForFailures(quint64 revision);
    bool m_fmWaiting = false, m_fmBlocked = false;
    bool m_restoredFm = false; // the restored queue is a Personal FM's
    PlaybackQueue m_queue;
    ListeningHistory m_history;
    LyricTimeline m_timeline;
    domain::PlaybackSnapshot m_playback;
    domain::LoadToken m_token;
    domain::SessionToken m_queueContext;
    domain::SessionSnapshot m_sourceSession;
    std::optional<qint64> m_positionObservedAt;
    domain::AudioQuality m_quality{};
    domain::TransportIntent m_intent{};
    domain::LyricsState m_lyricsState{};
    std::optional<domain::SongLyrics> m_lyrics;
    domain::LyricCursors m_cursors;
    qint64 m_userOffset = 0;
    quint64 m_lyricRequest = 0, m_revision = 0, m_controlRevision = 0;
    quint64 m_preloadLyricRequest = 0; // the preloaded song's: its sung lines, for transitions
    std::optional<domain::PlaybackSourceSelection> m_lyricSource;
    quint64 m_lyricSourceRevision = 0;
    void cancelPreloadLyrics();
    quint64 m_historyClearEpoch = 0;
    QSet<QUuid> m_autoVisited;
    struct Preload {
        quint64 generation = 0; // the load it plays under
        QUuid entry;
        domain::SongId song;
        PlaybackQueue queue; // the queue once it plays
        bool fromFm = false; // Personal FM's supply's next: taken from it when it plays
        std::optional<domain::PlaybackSourceSelection> lyricSource;
        quint64 lyricSourceRevision = 0;
    };
    std::optional<Preload> m_preload;
    bool m_preloadChecked = false; // refreshPreload() ran for this load
    bool m_starting = false, m_auto = false, m_terminalHandled = false;
    bool m_skipFailed = true, m_inRoom = false;
    OnFailure m_onFailure = OnFailure::SkipUnplayable; // this load's
};
} // namespace cirrus::application
