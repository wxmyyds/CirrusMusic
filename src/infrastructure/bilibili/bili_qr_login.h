#pragma once

#include "bili_http_client.h"
#include "domain/account/bili_qr_types.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QMap>
#include <QTimer>

#include <functional>

namespace cirrus::bilibili
{
// WEB QR transport only. Account owns nav validation, persistence and activation.
class QrLogin final : public QObject
{
    Q_OBJECT
  public:
    struct Options {
        int pollMs = 2000;
        int expiryMs = 180000;
        // Optional clocks for deterministic protocol/deletion tests; never persisted.
        std::function<qint64()> monotonicMs;
        std::function<QDateTime()> utcNow;
    };

    explicit QrLogin(QObject* parent = nullptr);
    explicit QrLogin(std::unique_ptr<QNetworkAccessManager> manager, QObject* parent = nullptr);
    QrLogin(std::unique_ptr<QNetworkAccessManager> manager, Options options,
            QObject* parent = nullptr);
    ~QrLogin() override;

    void begin(quint64 attempt);
    void cancel();

  signals:
    void changed(cirrus::domain::BiliQrState state);
    void authorized(quint64 attempt, QByteArray cookie);

  private:
    enum class Stage { Generate, Poll };
    void request(const QUrl& url, Stage stage);
    void completed(quint64 id, HttpOutcome outcome);
    void poll();
    void publish(domain::BiliQrPhase phase, domain::BiliQrError error = domain::BiliQrError::None);
    void terminate(domain::BiliQrPhase phase, domain::BiliQrError error);
    void deliver();
    bool collect(const QList<QNetworkCookie>& cookies);
    bool expired() const;
    qint64 nowMs() const;
    QByteArray cookieHeader() const;

    HttpClient m_http;
    Options m_options;
    QTimer m_pollTimer;
    QTimer m_expiryTimer;
    QElapsedTimer m_elapsed;
    QMap<QByteArray, QNetworkCookie> m_cookies;
    domain::BiliQrState m_state;
    QByteArray m_key;
    quint64 m_generation = 0;
    quint64 m_requestGeneration = 0;
    quint64 m_requestId = 0;
    qint64 m_started = 0;
    Stage m_stage = Stage::Generate;
    bool m_active = false;
};
} // namespace cirrus::bilibili
