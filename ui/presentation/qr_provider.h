#pragma once

#include <QQuickImageProvider>

namespace cirrus::ui
{

class Session;
class Player;

// `image://qr/<serial>` is NetEase; `image://qr/bilibili/<serial>` is Bilibili.
// Scale the current code without smoothing so modules stay sharp.
class QrProvider : public QQuickImageProvider
{
  public:
    explicit QrProvider(const Session* session, const Player* player);
    QImage requestImage(const QString& id, QSize* size, const QSize& requestedSize) override;

  private:
    const Session* m_session;
    const Player* m_player;
};

} // namespace cirrus::ui
