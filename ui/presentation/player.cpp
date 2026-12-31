#include "player.h"
#include "notice.h"

#include "app_settings.h"
#include "song_detail_loader.h"
#include "song_list_model.h"
#include "sources.h"

#include <algorithm>
#include <utility>

namespace cirrus::ui
{

Player::Player(PlaybackSource* source, AppSettings* settings, QObject* parent)
    : QObject(parent), m_source(source), m_settings(settings), m_queue(new SongListModel(this)),
      m_queueDetails(new SongDetailLoader(m_queue, this))
{
    connect(m_queueDetails, &SongDetailLoader::filled, this, [this] {
        updateCurrent();
        updateUpcoming();
    });
    if (!m_source)
        return;
    m_source->setBiliAccountHandler([this] { emit biliAccountChanged(); });
    m_source->setBiliQrHandler([this] { emit biliQrChanged(); });
    m_source->setChangedHandler([this]() { update(); });
    m_source->setNoticeHandler([this](const QString& text) { emit notice(text); });
    if (m_settings) {
        m_source->setVolume(std::clamp(m_settings->volume(), 0.0, 1.0));
        m_source->setBiliSourceEnabled(m_settings->biliFallback());
        connect(m_settings, &AppSettings::biliFallbackChanged, this,
                [this] { m_source->setBiliSourceEnabled(m_settings->biliFallback()); });
        m_source->setBiliQuality(m_settings->biliQuality());
        connect(m_settings, &AppSettings::biliQualityChanged, this,
                [this] { m_source->setBiliQuality(m_settings->biliQuality()); });
        m_source->setNormalization(m_settings->normalizeVolume());
        connect(m_settings, &AppSettings::normalizeVolumeChanged, this,
                [this] { m_source->setNormalization(m_settings->normalizeVolume()); });
        const auto transition = [this] {
            m_source->setTransition(m_settings->trackTransition(), m_settings->crossfadeSeconds());
        };
        transition();
        connect(m_settings, &AppSettings::trackTransitionChanged, this, transition);
        connect(m_settings, &AppSettings::crossfadeSecondsChanged, this, transition);
        m_source->setSkipUnplayable(m_settings->skipUnplayable());
        connect(m_settings, &AppSettings::skipUnplayableChanged, this,
                [this] { m_source->setSkipUnplayable(m_settings->skipUnplayable()); });
    }
    update();
}

int Player::biliStatus() const { return m_source ? m_source->biliAccount().status : 0; }

bool Player::biliSignedIn() const { return m_source && m_source->biliAccount().signedIn; }

QString Player::biliAccountName() const
{
    return m_source ? m_source->biliAccount().name : QString();
}

void Player::saveBiliCookie(const QString& cookie)
{
    if (m_source)
        m_source->saveBiliCookie(cookie);
}

void Player::clearBiliCookie()
{
    if (m_source)
        m_source->clearBiliCookie();
}

int Player::biliQrPhase() const
{
    return m_source ? int(m_source->biliQrLogin().phase) : int(account::NoQr);
}

QString Player::biliQrImage() const
{
    if (!m_source)
        return {};
    const auto state = m_source->biliQrLogin();
    return state.image.isNull() ? QString()
                               : QStringLiteral("image://qr/bilibili/%1").arg(state.serial);
}

QString Player::biliQrError() const
{
    return m_source ? m_source->biliQrLogin().error : QString();
}

QImage Player::biliQrPixels() const
{
    return m_source ? m_source->biliQrLogin().image : QImage();
}

void Player::beginBiliQrLogin()
{
    if (m_source)
        m_source->beginBiliQrLogin();
}

void Player::cancelBiliQrLogin()
{
    if (m_source)
        m_source->cancelBiliQrLogin();
}

void Player::setSpectrumEnabled(bool enabled)
{
    if (!m_source || m_spectrumEnabled == enabled)
        return;
    m_spectrumEnabled = enabled;
    if (enabled) {
        m_source->setSpectrumHandler([this](QList<qreal> levels) {
            m_spectrum = std::move(levels);
            emit spectrumChanged();
        });
    } else {
        m_source->setSpectrumHandler({});
        m_spectrum.clear();
        emit spectrumChanged();
    }
    emit spectrumEnabledChanged();
}

void Player::applyModes()
{
    // A heartbeat mix plays in its own order; the settings keep the modes from before it.
    if (!m_settings || m_snapshot.mode != playback::Queue || m_snapshot.heartbeat ||
        m_snapshot.heartbeatLoading)
        return;
    const int order = m_settings->playOrder();
    const int repeat = m_settings->playRepeat();
    if (m_snapshot.order != order && (order == playback::Sequential || order == playback::Shuffle))
        m_source->setOrder(playback::Order(order));
    if (m_snapshot.repeat != repeat && repeat >= playback::RepeatOff &&
        repeat <= playback::RepeatOne)
        m_source->setRepeat(playback::Repeat(repeat));
}

void Player::update()
{
    const PlaybackSnapshot& next = m_source->snapshot();
    const bool queueChanged = next.queue != m_snapshot.queue;
    if (m_snapshot.heartbeat && !next.heartbeat && m_leavingHeartbeat)
        emit notice(noticed("player.heartbeat_left", tr("已恢复原来的播放列表")));
    if (!next.heartbeat)
        m_leavingHeartbeat = false;
    if (next.heartbeatTries > m_snapshot.heartbeatTries)
        emit notice(next.heartbeatFailed
                        ? noticed("player.heartbeat_failed", tr("心动歌曲加载失败"))
                        : noticed("player.heartbeat", tr("播放列表已替换为心动歌曲")));
    if (next.skips > m_snapshot.skips)
        emit notice(next.skipStopped
                        ? noticed("player.skip_stopped", tr("接下来的歌也无法播放，已停止"))
                        : noticed("player.skipped", tr("有歌曲无法播放，已自动跳过")));
    const bool moved = queueChanged || next.queueIndex != m_snapshot.queueIndex;
    m_snapshot = next;
    const SongInfo& current = m_snapshot.current;
    const bool detailed = !current.key.isEmpty() && !current.title.isEmpty();
    if (queueChanged) {
        // Details come as views ask; those known already stay (a reorder keeps them).
        // Voices come with the snapshot: they are never asked for as songs.
        QList<SongInfo> known = m_queue->loadedSongs();
        if (detailed)
            known.append(current);
        known += m_snapshot.voices;
        m_queueDetails->clear();
        m_queue->reset(m_snapshot.queue, known);
    } else if (detailed && !m_queue->songAt(m_snapshot.queueIndex)) {
        m_queue->fill({current.key}, {current});
    }
    // The songs either side, ahead of a switch: their titles and covers show at once.
    if (moved && m_snapshot.queueIndex >= 0)
        ensureQueueLoaded(m_snapshot.queueIndex - 1, m_snapshot.queueIndex + 1);
    updateCurrent();
    emit changed();
    updateUpcoming();
    noticePreview();
    applyModes();
}

void Player::updateCurrent()
{
    SongInfo info = m_snapshot.current;
    if (!info.key.isEmpty() && info.title.isEmpty()) {
        // The source is still getting its details; the queue may have them.
        if (const auto row = m_queue->songAt(m_snapshot.queueIndex); row && row->key == info.key)
            info = *row;
    }
    SongItem current(info);
    if (current != m_current) {
        m_current = std::move(current);
        emit currentChanged();
    }
}

void Player::updateUpcoming()
{
    const int count = int(m_snapshot.queue.size());
    int row = m_snapshot.queueIndex + 1;
    if (row >= count && m_snapshot.repeat == playback::RepeatAll)
        row = 0;
    QString key;
    if (m_snapshot.queueIndex >= 0 && row != m_snapshot.queueIndex)
        if (const auto song = m_queue->songAt(row))
            key = song->coverKey;
    if (key != m_upcomingCoverKey) {
        m_upcomingCoverKey = key;
        emit upcomingChanged();
    }
}

void Player::noticePreview()
{
    // Whether it is a preview is known once it plays. Said once for a run of previews,
    // not for every song of a queue a guest plays.
    const QString& key = m_snapshot.current.key;
    if (key.isEmpty() || key == m_previewKnownKey ||
        (m_snapshot.status != playback::Playing && m_snapshot.status != playback::Paused))
        return;
    const bool preview = m_snapshot.previewStartMs >= 0;
    const bool before = m_previewKnown;
    m_previewKnownKey = key;
    m_previewKnown = preview;
    if (preview && !before)
        emit notice(noticed("player.preview_only", tr("这首歌只能试听片段")));
}

QString Player::failureMessage() const
{
    if (m_snapshot.status != playback::Failed)
        return {};
    if (m_snapshot.current.unavailable)
        return tr("这首歌暂时无法播放");
    switch (m_snapshot.failure ? m_snapshot.failure->kind : failure::Unknown) {
    case failure::Network:
    case failure::Timeout:
        return tr("网络连接失败，无法播放");
    case failure::SignedOut:
        return tr("登录后才能播放");
    case failure::Rejected:
        return tr("这首歌暂时无法播放");
    default:
        return tr("播放失败");
    }
}

void Player::playSongs(const QStringList& keys, int index, int origin, const QString& originId,
                       const QString& originName)
{
    if (m_source && index >= 0 && index < keys.size())
        m_source->playSongs(keys, index, PlayOrigin{origin, originId, originName});
}

void Player::playNow(const QString& key, bool voice)
{
    if (m_source && !key.isEmpty())
        m_source->playNow(key, voice);
}

void Player::addSongs(const QStringList& keys, bool next, int origin, const QString& originId,
                      const QString& originName)
{
    if (!m_source || keys.isEmpty())
        return;
    if (m_snapshot.mode == playback::PersonalFm) {
        emit notice(noticed("player.fm_no_queue", tr("私人 FM 不能加入队列")));
        return;
    }
    const bool playing = !m_snapshot.queue.isEmpty();
    if (m_source->addSongs(keys, next, PlayOrigin{origin, originId, originName}) && playing)
        emit notice(
            next ? (keys.size() > 1 ? noticed("player.play_next",
                                              tr("%1 首歌将在这首之后播放").arg(keys.size()))
                                    : noticed("player.play_next", tr("将在这首之后播放")))
                 : (keys.size() > 1
                        ? noticed("player.queued", tr("已把 %1 首歌加到播放队列").arg(keys.size()))
                        : noticed("player.queued", tr("已加到播放队列"))));
}

void Player::clearQueue()
{
    if (m_source && m_snapshot.mode == playback::Queue)
        m_source->clearQueue();
}

void Player::playVoices(const QStringList& keys, int index)
{
    if (canPlayVoices() && index >= 0 && index < keys.size())
        m_source->playVoices(keys, index);
}

bool Player::canPlayVoices() const { return m_source && m_source->canPlayVoices(); }

void Player::playPause()
{
    if (m_source)
        m_source->playPause();
}

void Player::next()
{
    if (m_source)
        m_source->next();
}

void Player::previous()
{
    if (m_source)
        m_source->previous();
}

void Player::seek(qint64 positionMs)
{
    if (m_source && m_snapshot.seekable)
        m_source->seek(std::max<qint64>(positionMs, 0));
}

void Player::playAt(int index)
{
    if (m_source && index >= 0 && index < m_snapshot.queue.size())
        m_source->playAt(index);
}

void Player::removeAt(int index)
{
    if (!m_source || m_snapshot.mode != playback::Queue || index < 0 ||
        index >= m_snapshot.queue.size())
        return;
    // The rows change now; the snapshot that follows then matches them (no reset).
    m_queue->removeAt(index);
    m_snapshot.queue.removeAt(index);
    if (index < m_snapshot.queueIndex)
        --m_snapshot.queueIndex;
    m_source->removeAt(index);
    emit changed();
}

void Player::moveQueue(int from, int to)
{
    const int count = int(m_snapshot.queue.size());
    if (!m_source || m_snapshot.mode != playback::Queue || from < 0 || from >= count || to < 0 ||
        to >= count || from == to)
        return;
    m_queue->moveRow(from, to);
    m_snapshot.queue.move(from, to);
    // The current song moves with its row.
    int& current = m_snapshot.queueIndex;
    if (from == current)
        current = to;
    else if (from < current && to >= current)
        --current;
    else if (from > current && to <= current)
        ++current;
    m_source->move(from, to);
    emit changed();
}

void Player::ensureQueueLoaded(int first, int last)
{
    const int count = m_queue->rowCount();
    if (count == 0)
        return;
    m_queueDetails->ensureLoaded(std::clamp(first, 0, count - 1), std::clamp(last, 0, count - 1));
}

void Player::setVolume(double volume)
{
    volume = std::clamp(volume, 0.0, 1.0);
    if (m_settings)
        m_settings->setVolume(volume);
    if (m_source)
        m_source->setVolume(volume);
}

bool Player::heartbeatAvailable() const
{
    return !m_likedPlaylist.isEmpty() && m_snapshot.mode == playback::Queue &&
           (m_snapshot.heartbeat || m_snapshot.currentPlaylist == m_likedPlaylist);
}

void Player::setLikedPlaylist(const QString& key)
{
    if (key == m_likedPlaylist)
        return;
    m_likedPlaylist = key;
    emit changed();
}

int Player::playMode() const
{
    if (m_snapshot.heartbeat || m_snapshot.heartbeatLoading)
        return 4;
    if (m_snapshot.repeat == playback::RepeatOne)
        return 1;
    if (m_snapshot.order == playback::Shuffle)
        return 2;
    return m_snapshot.repeat == playback::RepeatAll ? 0 : 3;
}

void Player::setPlayMode(int mode)
{
    switch (mode) {
    case 0:
        setOrder(playback::Sequential);
        setRepeat(playback::RepeatAll);
        break;
    case 1:
        setRepeat(playback::RepeatOne);
        break;
    case 2:
        setOrder(playback::Shuffle);
        setRepeat(playback::RepeatAll);
        break;
    case 3:
        setOrder(playback::Sequential);
        setRepeat(playback::RepeatOff);
        break;
    case 4:
        startHeartbeat();
        break;
    default:
        break;
    }
}

void Player::cyclePlayMode()
{
    const int next = playMode() + 1;
    setPlayMode(next == 4 && !heartbeatAvailable() ? 0 : next % 5);
}

void Player::startHeartbeat()
{
    if (m_source && heartbeatAvailable() && !m_snapshot.heartbeat)
        m_source->startHeartbeat(m_likedPlaylist, QString());
}

void Player::stopHeartbeat()
{
    if (!m_snapshot.heartbeat && !m_snapshot.heartbeatLoading)
        return;
    // The settings keep the modes from before it (applyModes leaves them alone meanwhile).
    setOrder(m_settings ? m_settings->playOrder() : int(playback::Sequential));
    setRepeat(m_settings ? m_settings->playRepeat() : int(playback::RepeatAll));
}

void Player::startHeartbeatWith(const QStringList& keys, const QString& title)
{
    if (m_source && !m_likedPlaylist.isEmpty() && !keys.isEmpty())
        m_source->startHeartbeat(m_likedPlaylist, title, keys);
}

void Player::setOrder(int order)
{
    if (order != playback::Sequential && order != playback::Shuffle)
        return;
    m_leavingHeartbeat = m_leavingHeartbeat || m_snapshot.heartbeat;
    if (m_settings)
        m_settings->setPlayOrder(order);
    if (m_source)
        m_source->setOrder(playback::Order(order));
}

void Player::setRepeat(int repeat)
{
    if (repeat < playback::RepeatOff || repeat > playback::RepeatOne)
        return;
    m_leavingHeartbeat = m_leavingHeartbeat || m_snapshot.heartbeat;
    if (m_settings)
        m_settings->setPlayRepeat(repeat);
    if (m_source)
        m_source->setRepeat(playback::Repeat(repeat));
}

void Player::startFm()
{
    if (m_source)
        m_source->startFm();
}

} // namespace cirrus::ui
