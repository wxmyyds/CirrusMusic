#include "bili_account.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <utility>

namespace cirrus::bilibili
{
using namespace domain;
namespace
{
const QString kCookieKey = QStringLiteral("bilibili.cookie");

bool validCookie(const QByteArray& cookie)
{
    if (cookie.size() > 16384 || cookie.contains('\r') || cookie.contains('\n') ||
        cookie.contains('\0'))
        return false;
    for (const auto& pair : cookie.split(';')) {
        const auto field = pair.trimmed();
        if (field.startsWith("SESSDATA=") && !field.mid(9).trimmed().isEmpty())
            return true;
    }
    return false;
}
} // namespace

Account::Account(secrets::SecretStore& store, QObject* parent)
    : QObject(parent), m_store(store), m_http(std::make_unique<HttpClient>())
{
    connect(m_http.get(), &HttpClient::completed, this, &Account::received);
}

Account::Account(secrets::SecretStore& store, std::unique_ptr<QNetworkAccessManager> manager,
                 QObject* parent)
    : QObject(parent), m_store(store), m_http(std::make_unique<HttpClient>(std::move(manager)))
{
    connect(m_http.get(), &HttpClient::completed, this, &Account::received);
}

void Account::publish(BiliAccountStatus status)
{
    if (!m_closing)
        emit changed({status, m_name, !m_cookie.isEmpty()});
}

void Account::finish(BiliAccountStatus status)
{
    m_phase = Phase::Idle;
    m_candidate.clear();
    m_saveCanceled = false;
    const bool saving = std::exchange(m_saving, false);
    publish(status);
    if (saving)
        emit saveFinished(status);
}

void Account::activate(QByteArray cookie, QString name)
{
    m_name = std::move(name);
    if (m_cookie == cookie)
        return;
    m_cookie = std::move(cookie);
    emit cookieChanged();
}

void Account::restore()
{
    if (m_closing || m_phase != Phase::Idle || !m_cookie.isEmpty())
        return;
    m_phase = Phase::Reading;
    publish(BiliAccountStatus::Checking);
    m_store.read(kCookieKey, this, [this](secrets::SecretResult result) {
        if (std::exchange(m_clearRequested, false))
            return remove(BiliAccountStatus::LoggedOut);
        if (m_closing)
            return finish(BiliAccountStatus::LoggedOut);
        if (result.error == secrets::SecretError::NotFound) {
            m_storedCookie.clear();
            m_storageKnown = true;
            return finish(BiliAccountStatus::LoggedOut);
        }
        if (!result.ok())
            return finish(BiliAccountStatus::StorageError);
        m_storedCookie = result.data;
        m_storageKnown = true;
        if (!validCookie(result.data))
            return remove(BiliAccountStatus::InvalidCookie);
        check(result.data.trimmed(), true);
    });
}

bool Account::save(QByteArray cookie)
{
    if (m_closing || m_phase != Phase::Idle)
        return false;
    m_saving = true;
    if (!validCookie(cookie)) {
        finish(BiliAccountStatus::InvalidCookie);
        return true;
    }
    cookie = cookie.trimmed();
    if (m_storageKnown) {
        check(std::move(cookie), false);
        return true;
    }
    // Capture the exact prior entry before replacing it, including an entry whose
    // nav request failed earlier. Cancellation must not erase an unvalidated login.
    m_phase = Phase::Reading;
    publish(BiliAccountStatus::Checking);
    m_store.read(kCookieKey, this, [this, cookie = std::move(cookie)](secrets::SecretResult result) mutable {
        if (std::exchange(m_clearRequested, false))
            return remove(BiliAccountStatus::LoggedOut);
        if (m_saveCanceled || m_closing)
            return finish(m_cookie.isEmpty() ? BiliAccountStatus::LoggedOut : BiliAccountStatus::LoggedIn);
        if (!result.ok() && result.error != secrets::SecretError::NotFound)
            return finish(BiliAccountStatus::StorageError);
        m_storedCookie = result.ok() ? result.data : QByteArray{};
        m_storageKnown = true;
        check(std::move(cookie), false);
    });
    return true;
}

void Account::cancelSave()
{
    if (!m_saving)
        return;
    if (m_phase == Phase::Writing || m_phase == Phase::Reading) {
        m_saveCanceled = true;
        return; // settle the store operation before allowing another save
    }
    if (m_phase != Phase::Validating)
        return;
    if (const auto id = std::exchange(m_httpId, 0))
        m_http->cancel(id);
    finish(m_cookie.isEmpty() ? BiliAccountStatus::LoggedOut : BiliAccountStatus::LoggedIn);
}

void Account::rollbackCanceledSave()
{
    m_phase = Phase::RollingBack;
    m_candidate.clear();
    const auto settled = [this](secrets::SecretError error) {
        if (std::exchange(m_clearRequested, false))
            return remove(BiliAccountStatus::LoggedOut);
        if (error != secrets::SecretError::None && error != secrets::SecretError::NotFound) {
            m_storageKnown = false;
            return finish(BiliAccountStatus::StorageError);
        }
        finish(m_cookie.isEmpty() ? BiliAccountStatus::LoggedOut : BiliAccountStatus::LoggedIn);
    };
    if (m_storedCookie.isEmpty())
        m_store.remove(kCookieKey, this, settled);
    else
        m_store.write(kCookieKey, m_storedCookie, this, settled);
}

void Account::clear()
{
    if (m_closing || m_phase == Phase::Removing)
        return;
    // Never leave the old credential active while waiting for the keyring.
    // An already submitted keyring read/write must settle before removing its entry.
    if (m_phase == Phase::Reading || m_phase == Phase::Writing || m_phase == Phase::RollingBack) {
        m_clearRequested = true;
        if (!m_cookie.isEmpty()) {
            activate({}, {});
            publish(BiliAccountStatus::Checking);
        }
        return;
    }
    if (const auto id = std::exchange(m_httpId, 0))
        m_http->cancel(id);
    remove(BiliAccountStatus::LoggedOut);
}

void Account::remove(BiliAccountStatus status)
{
    const bool notify = m_phase == Phase::Idle || !m_cookie.isEmpty();
    m_phase = Phase::Removing;
    m_candidate.clear();
    activate({}, {});
    if (notify)
        publish(BiliAccountStatus::Checking);
    m_store.remove(kCookieKey, this, [this, status](secrets::SecretError error) {
        if (error == secrets::SecretError::None || error == secrets::SecretError::NotFound) {
            m_storedCookie.clear();
            m_storageKnown = true;
        } else {
            m_storageKnown = false;
        }
        finish(error == secrets::SecretError::None || error == secrets::SecretError::NotFound
                   ? status : BiliAccountStatus::StorageError);
    });
}

void Account::close()
{
    cancelSave();
    m_closing = true;
    m_candidate.clear();
    if (const auto id = std::exchange(m_httpId, 0))
        m_http->cancel(id);
}

void Account::check(QByteArray cookie, bool restored)
{
    const bool alreadyChecking = m_phase == Phase::Reading;
    m_phase = Phase::Validating;
    m_restored = restored;
    m_candidate = std::move(cookie);
    m_httpId = m_http->get(QUrl(QStringLiteral("https://api.bilibili.com/x/web-interface/nav")),
                           m_candidate, true);
    if (!m_httpId)
        return finish(BiliAccountStatus::NetworkError);
    if (!restored && !alreadyChecking)
        publish(BiliAccountStatus::Checking);
}

void Account::received(quint64 id, HttpOutcome outcome)
{
    if (id != m_httpId || m_closing)
        return;
    m_httpId = 0;
    if (!outcome.ok)
        return finish(BiliAccountStatus::NetworkError);
    const auto root = QJsonDocument::fromJson(outcome.body).object();
    const auto code = root.value(QStringLiteral("code"));
    const auto data = root.value(QStringLiteral("data")).toObject();
    const auto login = data.value(QStringLiteral("isLogin"));
    // nav can return -101 for an unauthenticated request. Require an explicit
    // boolean in a nav login envelope; malformed or unrelated errors prove nothing.
    if (code.isDouble() && login.isBool() && !login.toBool() &&
        (code.toDouble() == 0 || code.toDouble() == -101)) {
        if (m_restored || m_candidate == m_cookie)
            return remove(BiliAccountStatus::CredentialRejected);
        return finish(BiliAccountStatus::CredentialRejected);
    }
    if (!code.isDouble() || code.toDouble() != 0 || !login.isBool() || !login.toBool())
        return finish(BiliAccountStatus::NetworkError);

    auto name = data.value(QStringLiteral("uname")).toString();
    if (m_restored) {
        activate(std::exchange(m_candidate, {}), std::move(name));
        if (m_phase == Phase::Validating)
            finish(BiliAccountStatus::LoggedIn);
        return;
    }
    m_phase = Phase::Writing;
    m_store.write(kCookieKey, m_candidate, this,
                  [this, name = std::move(name)](secrets::SecretError error) mutable {
        if (std::exchange(m_clearRequested, false))
            return remove(BiliAccountStatus::LoggedOut);
        if (error != secrets::SecretError::None) {
            m_storageKnown = false;
            return finish(BiliAccountStatus::StorageError);
        }
        if (m_saveCanceled)
            return rollbackCanceledSave();
        if (m_closing)
            return finish(BiliAccountStatus::LoggedOut);
        m_storedCookie = m_candidate;
        activate(std::exchange(m_candidate, {}), std::move(name));
        if (std::exchange(m_clearRequested, false))
            return remove(BiliAccountStatus::LoggedOut);
        finish(BiliAccountStatus::LoggedIn);
    });
}
} // namespace cirrus::bilibili
