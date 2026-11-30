#pragma once
#include "bili_http_client.h"
#include "domain/account/bili_account_types.h"
#include "infrastructure/secrets/secret_store.h"

#include <memory>

namespace cirrus::bilibili
{
class Account final : public QObject
{
    Q_OBJECT
  public:
    explicit Account(secrets::SecretStore& store, QObject* parent = nullptr);
    Account(secrets::SecretStore& store, std::unique_ptr<QNetworkAccessManager> manager,
            QObject* parent = nullptr);
    void restore();
    // Returns false while another account operation is in progress or closing.
    bool save(QByteArray cookie);
    void cancelSave();
    [[nodiscard]] bool busy() const { return m_phase != Phase::Idle; }
    void clear();
    void close();
    [[nodiscard]] QByteArray cookie() const { return m_cookie; }

  signals:
    void changed(cirrus::domain::BiliAccountState state);
    void cookieChanged();
    void saveFinished(cirrus::domain::BiliAccountStatus status);

  private:
    enum class Phase { Idle, Reading, Validating, Writing, RollingBack, Removing };
    void rollbackCanceledSave();
    void check(QByteArray cookie, bool restored);
    void received(quint64 id, HttpOutcome outcome);
    void activate(QByteArray cookie, QString name);
    void remove(domain::BiliAccountStatus status);
    void finish(domain::BiliAccountStatus status);
    void publish(domain::BiliAccountStatus status);
    secrets::SecretStore& m_store;
    std::unique_ptr<HttpClient> m_http;
    QByteArray m_cookie;
    QByteArray m_storedCookie; // last known committed entry, even when nav could not validate it
    QString m_name;
    QByteArray m_candidate; // used only for nav until validated and securely saved
    quint64 m_httpId = 0;
    Phase m_phase = Phase::Idle;
    bool m_restored = false;
    bool m_storageKnown = false;
    bool m_saving = false;
    bool m_saveCanceled = false;
    bool m_clearRequested = false;
    bool m_closing = false;
};
} // namespace cirrus::bilibili
