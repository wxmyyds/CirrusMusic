#include "infrastructure/bilibili/bili_http_client.h"
#include "../support/synthetic_bilibili.h"

#include <QSignalSpy>
#include <QTest>

using namespace cirrus;
using namespace cirrus::bilibili;

class BiliHttpTest : public QObject
{
    Q_OBJECT
  private slots:
    void passportHasAnIndependentBoundary()
    {
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        HttpClient client(std::move(manager));
        for (const auto* raw : {
                 "https://passport.bilibili.com/x/passport-login/web/qrcode/generate",
                 "https://passport.bilibili.com/x/passport-login/web/qrcode/poll?qrcode_key=synthetic"}) {
            const QUrl url(QString::fromLatin1(raw));
            QCOMPARE(client.get(url, "SESSDATA=must-not-send", true), quint64(0));
            QVERIFY(client.get(url, "SESSDATA=must-not-send", true, 15000, 4096, {}, HttpScope::Passport));
            QVERIFY(!fake->requests.last().hasRawHeader("Cookie"));
            QCOMPARE(fake->requests.last().attribute(QNetworkRequest::CookieLoadControlAttribute).toInt(),
                     int(QNetworkRequest::Manual));
            QCOMPARE(fake->requests.last().attribute(QNetworkRequest::CookieSaveControlAttribute).toInt(),
                     int(QNetworkRequest::Manual));
            QCOMPARE(fake->requests.last().attribute(QNetworkRequest::RedirectPolicyAttribute).toInt(),
                     int(QNetworkRequest::ManualRedirectPolicy));
        }
        for (const auto* raw : {
                 "https://api.bilibili.com/x/web-interface/nav", "https://cn.bilivideo.com/a",
                 "https://aisubtitle.hdslb.com/a", "https://passport.bilibili.com/other",
                 "https://passport.bilibili.com/x/passport-login/web/qrcode/generate?extra=1",
                 "https://passport.bilibili.com/x/passport-login/web/qrcode/poll",
                 "https://passport.bilibili.com/x/passport-login/web/qrcode/poll?qrcode_key=a&qrcode_key=b",
                 "https://passport.bilibili.com/x/passport-login/web/qrcode/poll?qrcode_key=",
                 "https://passport.bilibili.com/x/passport-login/web/qrcode/poll?qrcode_key=a&url=https://evil.example/",
                 "http://passport.bilibili.com/x/passport-login/web/qrcode/generate",
                 "https://user@passport.bilibili.com/x/passport-login/web/qrcode/generate",
                 "https://passport.bilibili.com:443/x/passport-login/web/qrcode/generate",
                 "https://passport.bilibili.com/x/passport-login/web/qrcode/generate#fragment",
                 "https://passport.biligame.com/x/passport-login/web/qrcode/generate",
                 "https://passport.biligame.com/x/passport-login/web/crossDomain?ticket=synthetic",
                 "https://passport.bilibili.com/x/passport-login/web/crossDomain?ticket=a",
                 "https://passport.biligame.com/x/passport-login/web/crossDomain?ticket=",
                 "https://passport.biligame.com/x/passport-login/web/crossDomain?ticket=a&ticket=b",
                 "https://passport.biligame.com/x/passport-login/web/crossDomain?ticket=a&redirect=https://evil.example/"})
            QCOMPARE(client.get(QUrl(QString::fromLatin1(raw)), {}, false, 15000, 4096, {}, HttpScope::Passport),
                     quint64(0));
        QCOMPARE(fake->requests.size(), 2);
    }

    void onlyPassportReturnsCookies_data()
    {
        QTest::addColumn<QString>("url");
        QTest::addColumn<int>("scope");
        QTest::addColumn<int>("cookieCount");
        QTest::newRow("passport")
            << QStringLiteral("https://passport.bilibili.com/x/passport-login/web/qrcode/generate")
            << int(HttpScope::Passport) << 3;
        QTest::newRow("provider") << QStringLiteral("https://api.bilibili.com/a") << int(HttpScope::Provider) << 0;
        QTest::newRow("cdn") << QStringLiteral("https://cn.bilivideo.com/a") << int(HttpScope::Provider) << 0;
        QTest::newRow("subtitle") << QStringLiteral("https://aisubtitle.hdslb.com/a") << int(HttpScope::Subtitle) << 0;
    }

    void onlyPassportReturnsCookies()
    {
        QFETCH(QString, url);
        QFETCH(int, scope);
        QFETCH(int, cookieCount);
        auto manager = std::make_unique<test::FakeGetManager>();
        test::Plan plan;
        plan.headers = {{"Set-Cookie", "SESSDATA=old; Domain=.bilibili.com; Path=/; HttpOnly"},
                        {"set-cookie", "bili_jct=j; Domain=.bilibili.com; Path=/; Expires=Tue, 01 Jan 2041 00:00:00 GMT"},
                        {"Set-Cookie", "SESSDATA=new; Domain=.bilibili.com; Path=/"}};
        manager->plans = {plan};
        HttpClient client(std::move(manager));
        QSignalSpy spy(&client, &HttpClient::completed);
        QVERIFY(client.get(QUrl(url), {}, false, 15000, 4096, {}, HttpScope(scope)));
        QTRY_COMPARE(spy.count(), 1);
        const auto outcome = qvariant_cast<HttpOutcome>(spy.first().at(1));
        QVERIFY(outcome.ok);
        QCOMPARE(outcome.cookies.size(), cookieCount);
        if (cookieCount) {
            QCOMPARE(outcome.cookies.at(0).value(), QByteArray("old"));
            QVERIFY(outcome.cookies.at(0).isHttpOnly());
            QCOMPARE(outcome.cookies.at(1).name(), QByteArray("bili_jct"));
            QCOMPARE(outcome.cookies.at(2).value(), QByteArray("new"));
        }
    }

    void cookieOriginsAreValidated()
    {
        auto manager = std::make_unique<test::FakeGetManager>();
        test::Plan plan;
        plan.headers = {{"Set-Cookie", "SESSDATA=valid; Domain=.bilibili.com; Path=/"},
                        {"Set-Cookie", "SESSDATA=sibling; Domain=api.bilibili.com; Path=/"},
                        {"Set-Cookie", "SESSDATA=game; Domain=.biligame.com; Path=/"},
                        {"Set-Cookie", "SESSDATA=invalid; Domain=com; Path=/"},
                        {"Set-Cookie", "sid=host-only; Path=/"}};
        manager->plans = {plan};
        HttpClient client(std::move(manager));
        QSignalSpy spy(&client, &HttpClient::completed);
        QVERIFY(client.get(QUrl("https://passport.bilibili.com/x/passport-login/web/qrcode/generate"),
                           {}, false, 15000, 4096, {}, HttpScope::Passport));
        QTRY_COMPARE(spy.size(), 1);
        const auto outcome = qvariant_cast<HttpOutcome>(spy.first().at(1));
        QVERIFY(outcome.ok);
        QCOMPARE(outcome.cookies.size(), 2);
        QCOMPARE(outcome.cookies.first().value(), QByteArray("valid"));
        QCOMPARE(outcome.cookies.last().value(), QByteArray("host-only"));
    }

    void passportCookieParsingIsBounded_data()
    {
        QTest::addColumn<int>("kind");
        QTest::newRow("count") << 0;
        QTest::newRow("single-header") << 1;
        QTest::newRow("total-header-bytes") << 2;
    }

    void passportCookieParsingIsBounded()
    {
        QFETCH(int, kind);
        auto manager = std::make_unique<test::FakeGetManager>();
        test::Plan plan;
        plan.headers.clear();
        if (kind == 0) {
            for (int i = 0; i < 65; ++i)
                plan.headers.append({"Set-Cookie", "sid=" + QByteArray::number(i) + "; Domain=.bilibili.com; Path=/"});
        } else if (kind == 1) {
            plan.headers.append({"Set-Cookie", "sid=" + QByteArray(8193, 'a')});
        } else {
            for (int i = 0; i < 5; ++i)
                plan.headers.append({"Set-Cookie", "sid=" + QByteArray(7000, 'a')});
        }
        manager->plans = {plan};
        HttpClient client(std::move(manager));
        QSignalSpy spy(&client, &HttpClient::completed);
        QVERIFY(client.get(QUrl("https://passport.bilibili.com/x/passport-login/web/qrcode/generate"),
                           {}, false, 15000, 4096, {}, HttpScope::Passport));
        QTRY_COMPARE(spy.count(), 1);
        const auto outcome = qvariant_cast<HttpOutcome>(spy.first().at(1));
        QVERIFY(!outcome.ok);
        QCOMPARE(outcome.error, QStringLiteral("too-large"));
        QVERIFY(outcome.cookies.isEmpty());
    }

    void redirectsRemainFailures_data()
    {
        QTest::addColumn<QString>("url");
        QTest::addColumn<int>("scope");
        QTest::newRow("passport")
            << QStringLiteral("https://passport.bilibili.com/x/passport-login/web/qrcode/generate")
            << int(HttpScope::Passport);
        QTest::newRow("provider") << QStringLiteral("https://api.bilibili.com/a") << int(HttpScope::Provider);
        QTest::newRow("subtitle") << QStringLiteral("https://aisubtitle.hdslb.com/a") << int(HttpScope::Subtitle);
    }

    void redirectsRemainFailures()
    {
        QFETCH(QString, url);
        QFETCH(int, scope);
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        test::Plan plan;
        plan.status = 302;
        plan.headers = {{"Location", "https://evil.example/target"}};
        manager->plans = {plan};
        HttpClient client(std::move(manager));
        QSignalSpy spy(&client, &HttpClient::completed);
        QVERIFY(client.get(QUrl(url), {}, false, 15000, 4096, {}, HttpScope(scope)));
        QTRY_COMPARE(spy.count(), 1);
        const auto outcome = qvariant_cast<HttpOutcome>(spy.first().at(1));
        QVERIFY(!outcome.ok);
        QCOMPARE(outcome.error, QStringLiteral("status"));
        QCOMPARE(fake->requests.size(), 1);
    }

    void cookieCannotReachCdn()
    {
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        HttpClient client(std::move(manager));
        QSignalSpy spy(&client, &HttpClient::completed);
        QVERIFY(client.get(QUrl("https://cn.bilivideo.com/a"), "SESSDATA=synthetic", true));
        QVERIFY(!fake->requests.first().hasRawHeader("Cookie"));
        QCOMPARE(fake->requests.first().attribute(QNetworkRequest::CookieLoadControlAttribute).toInt(),
                 int(QNetworkRequest::Manual));
        QTRY_COMPARE(spy.count(), 1);
    }

    void subtitleScopeCannotSendCookieOrFetchAudio()
    {
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        HttpClient client(std::move(manager));
        QVERIFY(client.get(QUrl("https://aisubtitle.hdslb.com/a"), "SESSDATA=synthetic", true,
                           15000, 4096, {}, HttpScope::Subtitle));
        QVERIFY(!fake->requests.first().hasRawHeader("Cookie"));
        QCOMPARE(client.get(QUrl("https://cn.bilivideo.com/a"), {}, false, 15000, 4096, {},
                            HttpScope::Subtitle), quint64(0));
        QCOMPARE(client.get(QUrl("https://api.bilibili.com/a"), {}, false, 15000, 4096, {},
                            HttpScope::Subtitle), quint64(0));
        QCOMPARE(client.get(QUrl("https://aisubtitle.hdslb.com/a"), {}, false), quint64(0));
        QCOMPARE(fake->requests.size(), 1);
    }

    void unsafeUrlsNeverDispatch()
    {
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        HttpClient client(std::move(manager));
        for (const auto* raw : {"https://evil.example/a", "file:///tmp/a",
                                "https://user@api.bilibili.com/a", "http://api.bilibili.com/a",
                                "https://evilbilivideo.com/a", "https://cn.bilivideo.com/a#frag"})
            QCOMPARE(client.get(QUrl(QString::fromLatin1(raw)), "secret", true), quint64(0));
        QCOMPARE(fake->requests.size(), 0);
    }

    void timeoutHasItsOwnFailure()
    {
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        test::Plan hanging;
        hanging.delayMs = -1;
        fake->plans = {hanging};
        HttpClient client(std::move(manager));
        QSignalSpy spy(&client, &HttpClient::completed);
        client.get(QUrl("https://api.bilibili.com/a"), {}, false, 5);
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(qvariant_cast<HttpOutcome>(spy.first().at(1)).error, QStringLiteral("timeout"));
    }

    void sizeHeaders_data()
    {
        QTest::addColumn<QByteArray>("contentRange");
        QTest::addColumn<QByteArray>("encoding");
        QTest::addColumn<qint64>("expected");
        QTest::newRow("valid") << QByteArray("bytes 0-0/4800000") << QByteArray() << qint64(4800000);
        QTest::newRow("malformed") << QByteArray("anything/4800000") << QByteArray() << qint64(-1);
        QTest::newRow("inverted") << QByteArray("bytes 2-1/4800000") << QByteArray() << qint64(-1);
        QTest::newRow("outside") << QByteArray("bytes 0-5/5") << QByteArray() << qint64(-1);
        QTest::newRow("encoded") << QByteArray("bytes 0-0/4800000") << QByteArray("gzip") << qint64(-1);
    }

    void sizeHeaders()
    {
        QFETCH(QByteArray, contentRange);
        QFETCH(QByteArray, encoding);
        QFETCH(qint64, expected);
        auto manager = std::make_unique<test::FakeGetManager>();
        test::Plan plan;
        plan.status = 206;
        plan.body = "x";
        plan.headers = {{"Content-Range", contentRange}, {"Content-Encoding", encoding}};
        manager->plans = {plan};
        HttpClient client(std::move(manager));
        QSignalSpy spy(&client, &HttpClient::completed);
        client.get(QUrl("https://cn.bilivideo.com/a"), {}, false, 1000, 4096, "bytes=0-0");
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(qvariant_cast<HttpOutcome>(spy.first().at(1)).resourceBytes, expected);
    }

    void cancelSuppressesCompletion()
    {
        auto manager = std::make_unique<test::FakeGetManager>();
        test::Plan hanging;
        hanging.delayMs = -1;
        manager->plans = {hanging};
        HttpClient client(std::move(manager));
        QSignalSpy spy(&client, &HttpClient::completed);
        client.cancel(client.get(QUrl("https://api.bilibili.com/a"), {}, false));
        QCoreApplication::processEvents();
        QCOMPARE(spy.count(), 0);
    }
};

QTEST_GUILESS_MAIN(BiliHttpTest)
#include "bili_http_test.moc"
