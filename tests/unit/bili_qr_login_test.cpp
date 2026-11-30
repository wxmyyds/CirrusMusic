#include "infrastructure/bilibili/bili_qr_login.h"
#include "../support/synthetic_bilibili.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QSignalSpy>
#include <QTest>

#include <algorithm>

using namespace cirrus;
using namespace cirrus::bilibili;
using domain::BiliQrError;
using domain::BiliQrPhase;
using domain::BiliQrState;

namespace
{
const QByteArray kGenerate = R"({"code":0,"data":{"url":"https://passport.bilibili.com/h5-app/passport/login/scan?navhide=1&qrcode_key=synthetic-key","qrcode_key":"synthetic-key"}})";
const QByteArray kSuccess = R"({"code":0,"data":{"code":0,"url":"https://passport.bilibili.com/login?SESSDATA=from-url"}})";
const QByteArray kTicket = R"({"code":0,"data":{"code":0,"url":"https://passport.biligame.com/x/passport-login/web/crossDomain?ticket=synthetic-ticket"}})";
const QByteArray kSession = "SESSDATA=from-header; Domain=.bilibili.com; Path=/; Secure; HttpOnly";

struct Clock {
    qint64 ms = 0;
    QDateTime utc = QDateTime::fromString(QStringLiteral("2030-01-01T00:00:00Z"), Qt::ISODate);
    QrLogin::Options options(int expiryMs = 180000)
    {
        QrLogin::Options result;
        result.pollMs = 1;
        result.expiryMs = expiryMs;
        result.monotonicMs = [this] { return ms; };
        result.utcNow = [this] { return utc; };
        return result;
    }
};

test::Plan response(QByteArray body, const QList<QByteArray>& cookies = {})
{
    auto result = test::biliJson(body);
    result.headers.clear();
    for (const auto& cookie : cookies)
        result.headers.append({"Set-Cookie", cookie});
    return result;
}

BiliQrState lastState(const QSignalSpy& spy)
{
    return qvariant_cast<BiliQrState>(spy.last().first());
}

bool terminal(const QSignalSpy& spy)
{
    if (spy.isEmpty())
        return false;
    const auto phase = lastState(spy).phase;
    return phase == BiliQrPhase::Expired || phase == BiliQrPhase::Failed;
}

// Completes only when instructed, even after abort(), to model a stale transport event.
class ControlledReply final : public QNetworkReply
{
  public:
    explicit ControlledReply(const QNetworkRequest& request, QObject* parent) : QNetworkReply(parent)
    {
        setRequest(request);
        setUrl(request.url());
        open(QIODevice::ReadOnly);
    }
    void abort() override { aborted = true; }
    void complete(const QByteArray& body, const QList<QByteArray>& cookies = {})
    {
        m_body = body;
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
        QHttpHeaders headers;
        for (const auto& cookie : cookies)
            headers.append("Set-Cookie", cookie);
        setHeaders(std::move(headers));
        emit readyRead();
        setFinished(true);
        emit finished();
    }
    qint64 bytesAvailable() const override
    {
        return m_body.size() + QIODevice::bytesAvailable();
    }
    bool aborted = false;

  protected:
    qint64 readData(char* data, qint64 maximum) override
    {
        const auto size = std::min<qint64>(maximum, m_body.size());
        if (size <= 0)
            return 0;
        std::memcpy(data, m_body.constData(), size_t(size));
        m_body.remove(0, size);
        return size;
    }

  private:
    QByteArray m_body;
};

class ControlledManager final : public QNetworkAccessManager
{
  public:
    QList<QPointer<ControlledReply>> replies;

  protected:
    QNetworkReply* createRequest(Operation operation, const QNetworkRequest& request, QIODevice*) override
    {
        Q_ASSERT(operation == GetOperation);
        auto* reply = new ControlledReply(request, this);
        replies.append(reply);
        return reply;
    }
};
} // namespace

class BiliQrLoginTest : public QObject
{
    Q_OBJECT
  private slots:
    void scanConfirmAndHeaderSuccess()
    {
        Clock clock;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        fake->plans = {response(kGenerate), response(R"({"code":0,"data":{"code":86101}})"),
                       response(R"({"code":0,"data":{"code":86101}})"),
                       response(R"({"code":0,"data":{"code":86090}})"),
                       response(R"({"code":0,"data":{"code":86090}})"),
                       response(kSuccess, {kSession, "bili_jct=jct; Domain=.bilibili.com; Path=/"})};
        QrLogin qr(std::move(manager), clock.options());
        QSignalSpy states(&qr, &QrLogin::changed);
        QSignalSpy authorized(&qr, &QrLogin::authorized);
        qr.begin(42);
        QTRY_COMPARE(authorized.count(), 1);
        QCOMPARE(authorized.first().at(0).toULongLong(), quint64(42));
        QCOMPARE(authorized.first().at(1).toByteArray(), QByteArray("SESSDATA=from-header; bili_jct=jct"));
        QCOMPARE(states.count(), 4);
        QCOMPARE(qvariant_cast<BiliQrState>(states.at(0).first()).phase, BiliQrPhase::Loading);
        QCOMPARE(qvariant_cast<BiliQrState>(states.at(1).first()).phase, BiliQrPhase::WaitingForScan);
        QCOMPARE(qvariant_cast<BiliQrState>(states.at(2).first()).phase, BiliQrPhase::WaitingForConfirmation);
        QCOMPARE(lastState(states).phase, BiliQrPhase::Confirming);
        QVERIFY(lastState(states).loginUrl.isEmpty());
        QCOMPARE(fake->requests.size(), 6);
        for (const auto& request : fake->requests) {
            QVERIFY(!request.hasRawHeader("Cookie"));
            QCOMPARE(request.attribute(QNetworkRequest::CookieSaveControlAttribute).toInt(),
                     int(QNetworkRequest::Manual));
        }
        QCoreApplication::processEvents();
        QCOMPARE(authorized.count(), 1);
        QCOMPARE(fake->requests.size(), 6);
    }

    void currentScanAddressIsAccepted()
    {
        Clock clock;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto object = QJsonDocument::fromJson(kGenerate).object();
        auto data = object.value("data").toObject();
        data.insert("url", "https://account.bilibili.com/h5/account-h5/auth/scan-web?navhide=1&callback=close&qrcode_key=synthetic-key");
        object.insert("data", data);
        manager->plans = {response(QJsonDocument(object).toJson()), response(kSuccess, {kSession})};
        QrLogin qr(std::move(manager), clock.options());
        QSignalSpy authorized(&qr, &QrLogin::authorized);
        qr.begin(43);
        QTRY_COMPARE(authorized.count(), 1);
        QCOMPARE(authorized.first().at(0).toULongLong(), quint64(43));
    }

    void generateFailures_data()
    {
        QTest::addColumn<QByteArray>("body");
        QTest::newRow("malformed") << QByteArray("{broken");
        QTest::newRow("array") << QByteArray("[]");
        QTest::newRow("missing-outer") << QByteArray(R"({"data":{}})");
        QTest::newRow("string-outer") << QByteArray(R"({"code":"0","data":{}})");
        QTest::newRow("fractional-outer") << QByteArray(R"({"code":0.1,"data":{}})");
        QTest::newRow("outer-is-not-event") << QByteArray(R"({"code":86101,"data":{"code":0}})");
        const auto base = QJsonDocument::fromJson(kGenerate).object();
        for (const auto* unsafe : {
                 "http://passport.bilibili.com/h5-app/passport/login/scan?qrcode_key=synthetic-key",
                 "https://evil.example/h5-app/passport/login/scan?qrcode_key=synthetic-key",
                 "https://passport.bilibili.com.evil.example/h5-app/passport/login/scan?qrcode_key=synthetic-key",
                 "https://u@passport.bilibili.com/h5-app/passport/login/scan?qrcode_key=synthetic-key",
                 "https://passport.bilibili.com:443/h5-app/passport/login/scan?qrcode_key=synthetic-key",
                 "https://passport.bilibili.com/other?qrcode_key=synthetic-key",
                 "https://passport.bilibili.com/h5/account-h5/auth/scan-web?qrcode_key=synthetic-key",
                 "https://account.bilibili.com/h5-app/passport/login/scan?qrcode_key=synthetic-key",
                 "https://account.bilibili.com/h5/account-h5/auth/scan-web?qrcode_key=different",
                 "https://account.bilibili.com/h5/account-h5/auth/scan-web?qrcode_key=synthetic-key&qrcode_key=synthetic-key",
                 "https://passport.bilibili.com/h5-app/passport/login/scan?qrcode_key=synthetic-key#f",
                 "https://passport.bilibili.com/h5-app/passport/login/scan?qrcode_key=different",
                 "https://passport.bilibili.com/h5-app/passport/login/scan?qrcode_key=synthetic-key&qrcode_key=synthetic-key"}) {
            auto object = base;
            auto data = object.value("data").toObject();
            data.insert("url", QString::fromLatin1(unsafe));
            object.insert("data", data);
            QTest::newRow(unsafe) << QJsonDocument(object).toJson(QJsonDocument::Compact);
        }
        for (const auto& key : {QString(), QString(1025, QLatin1Char('a'))}) {
            auto object = base;
            auto data = object.value("data").toObject();
            data.insert("qrcode_key", key);
            object.insert("data", data);
            QTest::newRow(key.isEmpty() ? "empty-key" : "long-key")
                << QJsonDocument(object).toJson(QJsonDocument::Compact);
        }
    }

    void generateFailures()
    {
        QFETCH(QByteArray, body);
        Clock clock;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        fake->plans = {response(body)};
        QrLogin qr(std::move(manager), clock.options());
        QSignalSpy states(&qr, &QrLogin::changed);
        QSignalSpy authorized(&qr, &QrLogin::authorized);
        qr.begin(1);
        QTRY_VERIFY(terminal(states));
        QCOMPARE(lastState(states).error, BiliQrError::Protocol);
        QVERIFY(lastState(states).loginUrl.isEmpty());
        QCOMPARE(authorized.count(), 0);
        QCOMPARE(fake->requests.size(), 1);
    }

    void pollFailures_data()
    {
        QTest::addColumn<QByteArray>("body");
        QTest::addColumn<int>("phase");
        QTest::addColumn<int>("error");
        QTest::newRow("expired") << QByteArray(R"({"code":0,"data":{"code":86038}})")
                                 << int(BiliQrPhase::Expired) << int(BiliQrError::None);
        for (const auto& body : {QByteArray("{}"), QByteArray("[0]"),
                                QByteArray(R"({"code":86101,"data":{"code":0}})"),
                                QByteArray(R"({"code":0,"data":{}})"),
                                QByteArray(R"({"code":0,"data":{"code":"0"}})"),
                                QByteArray(R"({"code":0,"data":{"code":86102}})"),
                                QByteArray(R"({"code":0,"data":{"code":0.2}})"), kSuccess})
            QTest::newRow(body.constData()) << body << int(BiliQrPhase::Failed) << int(BiliQrError::Protocol);
    }

    void pollFailures()
    {
        QFETCH(QByteArray, body);
        QFETCH(int, phase);
        QFETCH(int, error);
        Clock clock;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        fake->plans = {response(kGenerate), response(body)};
        QrLogin qr(std::move(manager), clock.options());
        QSignalSpy states(&qr, &QrLogin::changed);
        QSignalSpy authorized(&qr, &QrLogin::authorized);
        qr.begin(2);
        QTRY_VERIFY(terminal(states));
        QCOMPARE(int(lastState(states).phase), phase);
        QCOMPARE(int(lastState(states).error), error);
        QVERIFY(lastState(states).loginUrl.isEmpty());
        QCOMPARE(authorized.count(), 0);
        QCOMPARE(fake->requests.size(), 2);
    }

    void transportFailure_data()
    {
        QTest::addColumn<int>("status");
        QTest::addColumn<int>("networkError");
        QTest::addColumn<int>("expectedError");
        QTest::newRow("risk") << 412 << int(QNetworkReply::NoError) << int(BiliQrError::RiskControl);
        QTest::newRow("network") << 0 << int(QNetworkReply::ConnectionRefusedError) << int(BiliQrError::Network);
        QTest::newRow("timeout") << 0 << int(QNetworkReply::TimeoutError) << int(BiliQrError::Network);
        QTest::newRow("server") << 500 << int(QNetworkReply::NoError) << int(BiliQrError::Protocol);
    }

    void transportFailure()
    {
        QFETCH(int, status);
        QFETCH(int, networkError);
        QFETCH(int, expectedError);
        Clock clock;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        auto failure = response(kSuccess, {kSession});
        failure.status = status;
        failure.error = QNetworkReply::NetworkError(networkError);
        fake->plans = {response(kGenerate), failure};
        QrLogin qr(std::move(manager), clock.options());
        QSignalSpy states(&qr, &QrLogin::changed);
        QSignalSpy authorized(&qr, &QrLogin::authorized);
        qr.begin(3);
        QTRY_VERIFY(terminal(states));
        QCOMPARE(lastState(states).phase, BiliQrPhase::Failed);
        QCOMPARE(int(lastState(states).error), expectedError);
        QCOMPARE(authorized.count(), 0);
        QCOMPARE(fake->requests.size(), 2);
    }

    void cookies_data()
    {
        QTest::addColumn<QList<QByteArray>>("headers");
        QTest::addColumn<QByteArray>("expected");
        QTest::newRow("http-only") << QList<QByteArray>{kSession} << QByteArray("SESSDATA=from-header");
        QTest::newRow("last-replaces")
            << QList<QByteArray>{kSession, "SESSDATA=new; Domain=bilibili.com; Path=/; HttpOnly"}
            << QByteArray("SESSDATA=new");
        QTest::newRow("deletion")
            << QList<QByteArray>{kSession, "SESSDATA=gone; Max-Age=0; Domain=.bilibili.com; Path=/"}
            << QByteArray();
        QTest::newRow("deletion-before-set")
            << QList<QByteArray>{"SESSDATA=gone; Max-Age=0; Domain=.bilibili.com; Path=/", kSession}
            << QByteArray("SESSDATA=from-header");
        QTest::newRow("wrong-domain")
            << QList<QByteArray>{"SESSDATA=wrong; Domain=.bilibili.com.evil.example; Path=/"} << QByteArray();
        QTest::newRow("host-only-passport") << QList<QByteArray>{"SESSDATA=wrong; Path=/"} << QByteArray();
        QTest::newRow("wrong-path")
            << QList<QByteArray>{"SESSDATA=wrong; Domain=.bilibili.com; Path=/x"} << QByteArray();
        QTest::newRow("missing-path")
            << QList<QByteArray>{"SESSDATA=wrong; Domain=.bilibili.com"} << QByteArray();
        QTest::newRow("expired")
            << QList<QByteArray>{"SESSDATA=old; Domain=.bilibili.com; Path=/; Expires=Wed, 01 Jan 2020 00:00:00 GMT"}
            << QByteArray();
        QTest::newRow("future")
            << QList<QByteArray>{"SESSDATA=future; Domain=.bilibili.com; Path=/; Expires=Tue, 01 Jan 2041 00:00:00 GMT"}
            << QByteArray("SESSDATA=future");
        QTest::newRow("too-long")
            << QList<QByteArray>{"SESSDATA=" + QByteArray(4097, 'a') + "; Domain=.bilibili.com; Path=/"}
            << QByteArray();
        QTest::newRow("invalid-value")
            << QList<QByteArray>{"SESSDATA=bad value; Domain=.bilibili.com; Path=/"} << QByteArray();
        QTest::newRow("total-size-limit")
            << QList<QByteArray>{"SESSDATA=" + QByteArray(4096, 'a') + "; Domain=.bilibili.com; Path=/",
                                "bili_jct=" + QByteArray(4096, 'b') + "; Domain=.bilibili.com; Path=/",
                                "DedeUserID=" + QByteArray(4096, 'c') + "; Domain=.bilibili.com; Path=/",
                                "sid=" + QByteArray(4096, 'd') + "; Domain=.bilibili.com; Path=/"}
            << QByteArray();
        QTest::newRow("sibling-domain-rejected")
            << QList<QByteArray>{"SESSDATA=api; Domain=api.bilibili.com; Path=/", kSession}
            << QByteArray("SESSDATA=from-header");
        QTest::newRow("missing-session")
            << QList<QByteArray>{"bili_jct=j; Domain=.bilibili.com; Path=/"} << QByteArray();
        QTest::newRow("allowlist")
            << QList<QByteArray>{kSession, "unrelated=secret; Domain=.bilibili.com; Path=/",
                                "sid=id; Domain=.bilibili.com; Path=/",
                                "DedeUserID=123; Domain=.bilibili.com; Path=/",
                                "DedeUserID__ckMd5=md5; Domain=.bilibili.com; Path=/"}
            << QByteArray("DedeUserID=123; DedeUserID__ckMd5=md5; SESSDATA=from-header; sid=id");
        QTest::newRow("unrelated-deletion")
            << QList<QByteArray>{kSession, "SESSDATA=gone; Max-Age=0; Domain=.biligame.com; Path=/"}
            << QByteArray("SESSDATA=from-header");
        QTest::newRow("distinct-domain-deletion")
            << QList<QByteArray>{kSession, "SESSDATA=gone; Max-Age=0; Domain=api.bilibili.com; Path=/"}
            << QByteArray("SESSDATA=from-header");
    }

    void cookies()
    {
        QFETCH(QList<QByteArray>, headers);
        QFETCH(QByteArray, expected);
        Clock clock;
        auto manager = std::make_unique<test::FakeGetManager>();
        manager->plans = {response(kGenerate), response(kSuccess, headers)};
        QrLogin qr(std::move(manager), clock.options());
        QSignalSpy states(&qr, &QrLogin::changed);
        QSignalSpy authorized(&qr, &QrLogin::authorized);
        qr.begin(4);
        QTRY_VERIFY(!authorized.isEmpty() || terminal(states));
        QCOMPARE(authorized.count(), expected.isEmpty() ? 0 : 1);
        if (!expected.isEmpty())
            QCOMPARE(authorized.first().at(1).toByteArray(), expected);
        else
            QCOMPARE(lastState(states).phase, BiliQrPhase::Failed);
    }

    void ticketWithoutCookiesCannotAuthorize()
    {
        Clock clock;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        fake->plans = {response(kGenerate), response(kTicket)};
        QrLogin qr(std::move(manager), clock.options());
        QSignalSpy states(&qr, &QrLogin::changed);
        QSignalSpy authorized(&qr, &QrLogin::authorized);
        qr.begin(5);
        QTRY_VERIFY(terminal(states));
        QCOMPARE(lastState(states).error, BiliQrError::Protocol);
        QCOMPARE(authorized.count(), 0);
        QCOMPARE(fake->requests.size(), 2);
    }

    void cancelAndRefreshIgnoreLateReplies()
    {
        Clock clock;
        auto manager = std::make_unique<ControlledManager>();
        auto* fake = manager.get();
        QrLogin qr(std::move(manager), clock.options());
        QSignalSpy states(&qr, &QrLogin::changed);
        QSignalSpy authorized(&qr, &QrLogin::authorized);
        qr.begin(10);
        auto* old = fake->replies.first().data();
        qr.begin(11);
        QVERIFY(old->aborted);
        old->complete(kGenerate); // synchronous late completion from canceled generation
        QCOMPARE(states.count(), 2);
        fake->replies.last()->complete(kGenerate);
        QTRY_COMPARE(fake->replies.size(), 3); // the refreshed attempt's poll
        QCOMPARE(lastState(states).attempt, quint64(11));
        auto* pendingPoll = fake->replies.last().data();
        qr.cancel();
        QVERIFY(pendingPoll->aborted);
        pendingPoll->complete(kSuccess, {kSession});
        const auto count = states.count();
        QCoreApplication::processEvents();
        QCOMPARE(states.count(), count);
        QCOMPARE(authorized.count(), 0);
        QCOMPARE(fake->replies.size(), 3);
    }

    void cancelSuppressesQueuedCompletion()
    {
        Clock clock;
        auto manager = std::make_unique<ControlledManager>();
        auto* fake = manager.get();
        QrLogin qr(std::move(manager), clock.options());
        QSignalSpy states(&qr, &QrLogin::changed);
        qr.begin(20);
        fake->replies.first()->complete(kGenerate); // HttpClient queues completed delivery
        qr.cancel();
        QCoreApplication::processEvents();
        QCOMPARE(states.count(), 1);
        QCOMPARE(fake->replies.size(), 1);
    }

    void refreshSuppressesQueuedAuthorization()
    {
        Clock clock;
        auto manager = std::make_unique<ControlledManager>();
        auto* fake = manager.get();
        QrLogin qr(std::move(manager), clock.options());
        QSignalSpy states(&qr, &QrLogin::changed);
        QSignalSpy authorized(&qr, &QrLogin::authorized);
        qr.begin(21);
        fake->replies.first()->complete(kGenerate);
        QTRY_COMPARE(fake->replies.size(), 2);
        fake->replies.last()->complete(kSuccess, {kSession});
        qr.begin(22); // old success is queued inside HttpClient, but not delivered
        QCoreApplication::processEvents();
        QCOMPARE(authorized.count(), 0);
        QCOMPARE(lastState(states).attempt, quint64(22));
        QCOMPARE(lastState(states).phase, BiliQrPhase::Loading);
        QCOMPARE(fake->replies.size(), 3);
    }

    void deadlineAndSingleFlight()
    {
        Clock clock;
        auto manager = std::make_unique<ControlledManager>();
        auto* fake = manager.get();
        QrLogin qr(std::move(manager), clock.options());
        QSignalSpy states(&qr, &QrLogin::changed);
        QSignalSpy authorized(&qr, &QrLogin::authorized);
        qr.begin(30);
        fake->replies.first()->complete(kGenerate);
        QTRY_COMPARE(fake->replies.size(), 2);
        QCoreApplication::processEvents();
        QCOMPARE(fake->replies.size(), 2); // an in-flight poll cannot schedule another poll
        clock.ms = 180001;
        fake->replies.last()->complete(kSuccess, {kSession});
        QTRY_VERIFY(terminal(states));
        QCOMPARE(lastState(states).phase, BiliQrPhase::Expired);
        QCOMPARE(authorized.count(), 0);
        QCOMPARE(fake->replies.size(), 2);
    }

    void totalDeadlineAbortsHangingGenerate()
    {
        Clock clock;
        auto manager = std::make_unique<ControlledManager>();
        auto* fake = manager.get();
        QrLogin qr(std::move(manager), clock.options(10));
        QSignalSpy states(&qr, &QrLogin::changed);
        qr.begin(31);
        // The injected timer interval is 10 ms; no real service or 180-second wait.
        clock.ms = 11;
        QTRY_VERIFY(terminal(states));
        QCOMPARE(lastState(states).phase, BiliQrPhase::Expired);
        QCOMPARE(fake->replies.size(), 1);
    }

    void changedCanCancelSynchronously()
    {
        Clock clock;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        fake->plans = {response(kGenerate)};
        QrLogin qr(std::move(manager), clock.options());
        connect(&qr, &QrLogin::changed, &qr, [&qr](BiliQrState state) {
            if (state.phase == BiliQrPhase::WaitingForScan)
                qr.cancel();
        });
        QSignalSpy states(&qr, &QrLogin::changed);
        qr.begin(40);
        QTRY_COMPARE(states.count(), 2);
        QCoreApplication::processEvents();
        QCOMPARE(fake->requests.size(), 1);
    }
};

QTEST_GUILESS_MAIN(BiliQrLoginTest)
#include "bili_qr_login_test.moc"
