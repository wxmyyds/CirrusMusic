#include "qr_provider.h"

#include "session.h"
#include "player.h"
#include "sources.h"

namespace cirrus::ui
{

QrProvider::QrProvider(const Session* session, const Player* player)
    : QQuickImageProvider(QQuickImageProvider::Image), m_session(session), m_player(player)
{
}

QImage QrProvider::requestImage(const QString& id, QSize* size, const QSize& requestedSize)
{
    QImage image;
    if (id.startsWith(QStringLiteral("bilibili/")))
        image = m_player->biliQrPixels();
    else if (const SessionSource* source = m_session->source())
        image = source->snapshot().qrImage;
    if (!image.isNull() && requestedSize.isValid())
        image = image.scaled(requestedSize, Qt::KeepAspectRatio, Qt::FastTransformation);
    if (size)
        *size = image.size();
    return image;
}

} // namespace cirrus::ui
