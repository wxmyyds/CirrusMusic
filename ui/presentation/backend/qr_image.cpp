#include "qr_image.h"

#include <qrcodegen.hpp>

namespace cirrus::ui
{
QImage loginQrImage(const QUrl& url)
{
    if (url.isEmpty())
        return {};
    try {
        const auto code = qrcodegen::QrCode::encodeText(url.toEncoded().constData(),
                                                       qrcodegen::QrCode::Ecc::MEDIUM);
        constexpr int border = 2;
        const int size = code.getSize();
        QImage image(size + 2 * border, size + 2 * border, QImage::Format_RGB32);
        image.fill(Qt::white);
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
                if (code.getModule(x, y))
                    image.setPixel(x + border, y + border, qRgb(0, 0, 0));
        return image;
    } catch (const qrcodegen::data_too_long&) {
        return {};
    }
}
} // namespace cirrus::ui
