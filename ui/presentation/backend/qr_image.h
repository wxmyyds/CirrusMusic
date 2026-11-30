#pragma once

#include <QImage>
#include <QUrl>

namespace cirrus::ui
{
// Black on white, with the same quiet zone for every provider's login code.
[[nodiscard]] QImage loginQrImage(const QUrl& url);
} // namespace cirrus::ui
