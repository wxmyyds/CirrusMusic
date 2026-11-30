#include "bili_qr_login.h"

#include <QByteArrayList>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QUrlQuery>

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>

namespace cirrus::bilibili
{
namespace
{
using domain::BiliQrError;
using domain::BiliQrPhase;

std::optional<int> integer(const QJsonValue& value)
{
    if (!value.isDouble())
        return std::nullopt;
    const auto number = value.toDouble();
    if (number < std::numeric_limits<int>::min() || number > std::numeric_limits<int>::max())
        return std::nullopt;
    const int result = static_cast<int>(number);
    return number == result ? std::optional<int>(result) : std::nullopt;
}

bool token(const QString& value, qsizetype maximum)
{
    const auto bytes = value.toUtf8();
    if (bytes.isEmpty() || bytes.size() > maximum)
        return false;
    return std::all_of(bytes.begin(), bytes.end(), [](unsigned char c) { return c >= 0x21 && c <= 0x7e; });
}

bool challengeUrl(const QUrl& url, const QString& key)
{
    if (!url.isValid() || url.isRelative() || url.scheme() != QStringLiteral("https") ||
        url.port(-1) != -1 || !url.userInfo().isEmpty() || url.hasFragment() ||
        url.toEncoded().size() > 8192)
        return false;
    const auto host = url.host();
    const auto path = url.path(QUrl::FullyEncoded);
    if (!((host == QStringLiteral("passport.bilibili.com") &&
           path == QStringLiteral("/h5-app/passport/login/scan")) ||
          (host == QStringLiteral("account.bilibili.com") &&
           path == QStringLiteral("/h5/account-h5/auth/scan-web"))))
        return false;
    const auto values = QUrlQuery(url).allQueryItemValues(QStringLiteral("qrcode_key"), QUrl::FullyDecoded);
    return values.size() == 1 && values.first() == key;
}

bool allowedCookieName(const QByteArray& name)
{
    return name == "SESSDATA" || name == "bili_jct" || name == "DedeUserID" ||
           name == "DedeUserID__ckMd5" || name == "sid";
}

bool cookieValue(const QByteArray& value)
{
    // RFC 6265 cookie-octet: prevent header injection and ambiguous separators.
    return value.size() <= 4096 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return c == 0x21 || (c >= 0x23 && c <= 0x2b) || (c >= 0x2d && c <= 0x3a) ||
               (c >= 0x3c && c <= 0x5b) || (c >= 0x5d && c <= 0x7e);
    });
}
} // namespace

QrLogin::QrLogin(QObject* parent)
    : QrLogin(std::make_unique<QNetworkAccessManager>(), Options{}, parent)
{
}

QrLogin::QrLogin(std::unique_ptr<QNetworkAccessManager> manager, QObject* parent)
    : QrLogin(std::move(manager), Options{}, parent)
{
}

QrLogin::QrLogin(std::unique_ptr<QNetworkAccessManager> manager, Options options, QObject* parent)
    : QObject(parent), m_http(std::move(manager), this), m_options(std::move(options)),
      m_pollTimer(this), m_expiryTimer(this)
{
    m_options.pollMs = std::clamp(m_options.pollMs, 1, 60000);
    m_options.expiryMs = std::clamp(m_options.expiryMs, 1, 180000);
    m_pollTimer.setTimerType(Qt::PreciseTimer);
    m_expiryTimer.setTimerType(Qt::PreciseTimer);
    m_pollTimer.setSingleShot(true);
    m_expiryTimer.setSingleShot(true);
    connect(&m_http, &HttpClient::completed, this, &QrLogin::completed);
    connect(&m_pollTimer, &QTimer::timeout, this, &QrLogin::poll);
    connect(&m_expiryTimer, &QTimer::timeout, this, [this] {
        if (m_active)
            terminate(BiliQrPhase::Expired, BiliQrError::None);
    });
}

QrLogin::~QrLogin()
{
    cancel();
}

qint64 QrLogin::nowMs() const
{
    return m_options.monotonicMs ? m_options.monotonicMs() : m_elapsed.elapsed();
}

bool QrLogin::expired() const
{
    return nowMs() - m_started >= m_options.expiryMs;
}

void QrLogin::cancel()
{
    ++m_generation;
    m_active = false;
    m_pollTimer.stop();
    m_expiryTimer.stop();
    const auto id = std::exchange(m_requestId, quint64(0));
    if (id)
        m_http.cancel(id);
    m_key.clear();
    m_cookies.clear();
    m_state.loginUrl.clear();
}

void QrLogin::begin(quint64 attempt)
{
    cancel();
    m_state = {attempt, BiliQrPhase::Loading, {}, BiliQrError::None};
    m_active = true;
    m_elapsed.start();
    m_started = nowMs();
    m_expiryTimer.start(m_options.expiryMs);
    const auto generation = m_generation;
    emit changed(m_state);
    if (m_active && generation == m_generation)
        request(QUrl(QStringLiteral("https://passport.bilibili.com/x/passport-login/web/qrcode/generate")),
                Stage::Generate);
}

void QrLogin::publish(BiliQrPhase phase, BiliQrError error)
{
    if (m_state.phase == phase && m_state.error == error)
        return;
    m_state.phase = phase;
    m_state.error = error;
    emit changed(m_state);
}

void QrLogin::terminate(BiliQrPhase phase, BiliQrError error)
{
    const auto attempt = m_state.attempt;
    cancel();
    m_state = {attempt, phase, {}, error};
    emit changed(m_state);
}

void QrLogin::request(const QUrl& url, Stage stage)
{
    if (!m_active || m_requestId)
        return;
    if (expired()) {
        terminate(BiliQrPhase::Expired, BiliQrError::None);
        return;
    }
    m_stage = stage;
    m_requestGeneration = m_generation;
    const auto remaining = m_options.expiryMs - (nowMs() - m_started);
    m_requestId = m_http.get(url, {}, false, int(std::min<qint64>(15000, remaining)),
                            64 * 1024, {}, HttpScope::Passport);
    if (!m_requestId)
        terminate(BiliQrPhase::Failed, BiliQrError::Protocol);
}

void QrLogin::poll()
{
    if (!m_active || m_requestId || m_key.isEmpty())
        return;
    QUrl url(QStringLiteral("https://passport.bilibili.com/x/passport-login/web/qrcode/poll"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("qrcode_key"), QString::fromUtf8(m_key));
    url.setQuery(query);
    request(url, Stage::Poll);
}

bool QrLogin::collect(const QList<QNetworkCookie>& cookies)
{
    const auto now = m_options.utcNow ? m_options.utcNow() : QDateTime::currentDateTimeUtc();
    for (const auto& cookie : cookies) {
        if (!allowedCookieName(cookie.name()))
            continue;
        auto domain = cookie.domain().toLower();
        if (domain.startsWith(QLatin1Char('.')))
            domain.remove(0, 1);
        // Only credentials applicable to the API root can enter the account store.
        if (domain != QStringLiteral("bilibili.com") || cookie.path() != QStringLiteral("/"))
            continue;
        if (!cookieValue(cookie.value()))
            return false;
        const auto identity = cookie.name();
        if (cookie.value().isEmpty() || (!cookie.isSessionCookie() && cookie.expirationDate() <= now)) {
            m_cookies.remove(identity);
        } else {
            // Same accepted name/domain/path is replaced in wire order; deletion wins
            // when it is the final occurrence. HttpOnly is intentionally accepted.
            m_cookies.insert(identity, cookie);
        }
    }
    qsizetype bytes = 0;
    for (const auto& cookie : m_cookies)
        bytes += cookie.name().size() + cookie.value().size() + 3;
    return bytes <= 16 * 1024;
}

QByteArray QrLogin::cookieHeader() const
{
    const auto now = m_options.utcNow ? m_options.utcNow() : QDateTime::currentDateTimeUtc();
    QByteArrayList pairs;
    bool session = false;
    for (const auto& cookie : m_cookies) {
        if (!cookie.isSessionCookie() && cookie.expirationDate() <= now)
            continue;
        session = session || cookie.name() == "SESSDATA";
        pairs.append(cookie.name() + '=' + cookie.value());
    }
    return session ? pairs.join("; ") : QByteArray{};
}

void QrLogin::deliver()
{
    auto cookie = cookieHeader();
    if (cookie.isEmpty()) {
        terminate(BiliQrPhase::Failed, BiliQrError::Protocol);
        return;
    }
    const auto attempt = m_state.attempt;
    cancel(); // consume once before calling Account, which may synchronously reenter
    emit authorized(attempt, std::move(cookie));
}

void QrLogin::completed(quint64 id, HttpOutcome outcome)
{
    if (!m_active || id != m_requestId || m_requestGeneration != m_generation)
        return;
    m_requestId = 0;
    if (expired()) {
        terminate(BiliQrPhase::Expired, BiliQrError::None);
        return;
    }
    if (outcome.riskControl) {
        terminate(BiliQrPhase::Failed, BiliQrError::RiskControl);
        return;
    }
    if (!outcome.ok) {
        const bool network = outcome.error == QStringLiteral("network") ||
                             outcome.error == QStringLiteral("timeout");
        terminate(BiliQrPhase::Failed, network ? BiliQrError::Network : BiliQrError::Protocol);
        return;
    }
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(outcome.body, &error);
    const auto root = document.object();
    const auto outer = integer(root.value(QStringLiteral("code")));
    if (error.error != QJsonParseError::NoError || !document.isObject() || !outer ||
        *outer != 0 || !root.value(QStringLiteral("data")).isObject()) {
        const bool risk = outer && (*outer == -412 || *outer == 412);
        terminate(BiliQrPhase::Failed, risk ? BiliQrError::RiskControl : BiliQrError::Protocol);
        return;
    }
    const auto data = root.value(QStringLiteral("data")).toObject();
    if (m_stage == Stage::Generate) {
        const auto key = data.value(QStringLiteral("qrcode_key")).toString();
        const QUrl url(data.value(QStringLiteral("url")).toString(), QUrl::StrictMode);
        if (!token(key, 1024) || !challengeUrl(url, key)) {
            terminate(BiliQrPhase::Failed, BiliQrError::Protocol);
            return;
        }
        m_key = key.toUtf8();
        m_state.loginUrl = url;
        const auto generation = m_generation;
        publish(BiliQrPhase::WaitingForScan);
        if (m_active && generation == m_generation)
            m_pollTimer.start(m_options.pollMs);
        return;
    }

    const auto code = integer(data.value(QStringLiteral("code")));
    if (!code) {
        terminate(BiliQrPhase::Failed, BiliQrError::Protocol);
        return;
    }
    if (*code == 86101 || *code == 86090) {
        const auto generation = m_generation;
        publish(*code == 86101 ? BiliQrPhase::WaitingForScan : BiliQrPhase::WaitingForConfirmation);
        if (m_active && generation == m_generation)
            m_pollTimer.start(m_options.pollMs);
        return;
    }
    if (*code == 86038) {
        terminate(BiliQrPhase::Expired, BiliQrError::None);
        return;
    }
    if (*code != 0) {
        terminate(BiliQrPhase::Failed, BiliQrError::Protocol);
        return;
    }

    m_pollTimer.stop();
    m_key.clear();
    m_state.loginUrl.clear();
    const auto generation = m_generation;
    publish(BiliQrPhase::Confirming);
    if (!m_active || generation != m_generation)
        return;
    if (!collect(outcome.cookies)) {
        terminate(BiliQrPhase::Failed, BiliQrError::Protocol);
        return;
    }
    // The poll response is the sole supported credential source. A ticket URL
    // without API-scoped cookies needs a separately verified exchange protocol.
    deliver();
}
} // namespace cirrus::bilibili
