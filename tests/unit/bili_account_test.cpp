#include "infrastructure/bilibili/bili_account.h"
#include "../support/fake_secret_store.h"
#include "../support/synthetic_bilibili.h"

#include <QSignalSpy>
#include <QTest>

using namespace cirrus;
using namespace cirrus::bilibili;
using namespace cirrus::domain;

class BiliAccountTest : public QObject
{
    Q_OBJECT
  private slots:
    void storedCookieRestoresAndClears()
    {
        test::FakeSecretStore store;
        QVERIFY(secrets::SecretStore::validKey("bilibili.cookie"));
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        fake->plans = {test::biliJson("{\"code\":0,\"data\":{\"isLogin\":true,\"uname\":\"user\"}}")};
        Account account(store, std::move(manager));
        QSignalSpy states(&account, &Account::changed);
        QSignalSpy applied(&account, &Account::cookieChanged);
        account.save("SESSDATA=synthetic");
        QVERIFY(account.cookie().isEmpty());
        QTRY_COMPARE(states.size(), 2);
        QCOMPARE(store.entries.value("bilibili.cookie"), QByteArray("SESSDATA=synthetic"));
        QCOMPARE(account.cookie(), QByteArray("SESSDATA=synthetic"));
        QCOMPARE(qvariant_cast<BiliAccountState>(states.last().first()).status,
                 BiliAccountStatus::LoggedIn);
        QCOMPARE(fake->requests.size(), 1);
        QCOMPARE(fake->requests.first().rawHeader("Cookie"), QByteArray("SESSDATA=synthetic"));
        account.clear();
        QTRY_COMPARE(states.size(), 4);
        QVERIFY(account.cookie().isEmpty());
        QVERIFY(!store.entries.contains("bilibili.cookie"));
        QCOMPARE(applied.size(), 2);
        account.restore();
        QTRY_COMPARE(states.size(), 6);
        QCOMPARE(qvariant_cast<BiliAccountState>(states.last().first()).status,
                 BiliAccountStatus::LoggedOut);
    }
    void clearSupersedesPendingRestore()
    {
        test::FakeSecretStore store;
        store.entries.insert("bilibili.cookie", "SESSDATA=synthetic");
        store.hold = true;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        Account account(store, std::move(manager));
        account.restore();
        account.clear();
        store.release();
        store.release();
        QVERIFY(!store.entries.contains("bilibili.cookie"));
        QVERIFY(account.cookie().isEmpty());
        QCOMPARE(fake->requests.size(), 0);
    }
    void clearDuringWriteStillDrainsWhenClosing()
    {
        test::FakeSecretStore store;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        fake->plans = {test::biliJson(R"({"code":0,"data":{"isLogin":true,"uname":"old-user"}})")};
        Account account(store, std::move(manager));
        account.restore();
        QTRY_VERIFY(!account.busy());
        store.hold = true;
        account.save("SESSDATA=synthetic");
        QTRY_COMPARE(store.writes, 1);
        QVERIFY(account.cookie().isEmpty());
        account.clear();
        account.close();
        store.release();
        store.release();
        QVERIFY(!store.entries.contains("bilibili.cookie"));
        QVERIFY(account.cookie().isEmpty());
        QCOMPARE(fake->requests.size(), 1);
        QCOMPARE(store.maxInFlight, 1);
    }
    void storageFailureNeverAppliesCookie()
    {
        test::FakeSecretStore store;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        fake->plans = {test::biliJson(R"({"code":0,"data":{"isLogin":true,"uname":"old-user"}})")};
        Account account(store, std::move(manager));
        account.restore();
        QTRY_VERIFY(!account.busy());
        store.failWith = secrets::SecretError::Unavailable;
        QSignalSpy states(&account, &Account::changed);
        account.save("SESSDATA=synthetic");
        QTRY_COMPARE(states.size(), 2);
        QCOMPARE(qvariant_cast<BiliAccountState>(states.last().first()).status,
                 BiliAccountStatus::StorageError);
        QVERIFY(store.entries.isEmpty());
        QVERIFY(account.cookie().isEmpty());
        QCOMPARE(fake->requests.size(), 1); // nav passed, but the keyring write did not
    }
    void replacementRequiresValidationAndKeyringCommit()
    {
        test::FakeSecretStore store;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        const auto valid = test::biliJson(R"({"code":0,"data":{"isLogin":true,"uname":"old-user"}})");
        const auto rejection = test::biliJson(R"({"code":-101,"data":{"isLogin":false}})");
        fake->plans = {valid, rejection,
                       test::biliJson(R"({"code":0,"data":{"isLogin":"false"}})"), valid, rejection};
        Account account(store, std::move(manager));
        QSignalSpy states(&account, &Account::changed);
        QSignalSpy applied(&account, &Account::cookieChanged);
        account.save("SESSDATA=old");
        QTRY_COMPARE(applied.size(), 1);
        QCOMPARE(store.writes, 1);
        account.save("SESSDATA=rejected");
        QCOMPARE(account.cookie(), QByteArray("SESSDATA=old"));
        QTRY_COMPARE(qvariant_cast<BiliAccountState>(states.last().first()).status,
                     BiliAccountStatus::CredentialRejected);
        const auto state = qvariant_cast<BiliAccountState>(states.last().first());
        QVERIFY(state.signedIn);
        QCOMPARE(state.name, QString("old-user"));
        QCOMPARE(store.entries.value("bilibili.cookie"), QByteArray("SESSDATA=old"));
        account.save("SESSDATA=unverified");
        QTRY_COMPARE(qvariant_cast<BiliAccountState>(states.last().first()).status,
                     BiliAccountStatus::NetworkError);
        QCOMPARE(store.writes, 1);
        QCOMPARE(applied.size(), 1);
        QCOMPARE(account.cookie(), QByteArray("SESSDATA=old"));

        store.hold = true;
        account.save("SESSDATA=new");
        QTRY_COMPARE(store.writes, 2);
        QCOMPARE(account.cookie(), QByteArray("SESSDATA=old"));
        QCOMPARE(store.entries.value("bilibili.cookie"), QByteArray("SESSDATA=old"));
        QCOMPARE(applied.size(), 1);
        store.release();
        QCOMPARE(applied.size(), 2);
        QCOMPARE(account.cookie(), QByteArray("SESSDATA=new"));
        QCOMPARE(store.entries.value("bilibili.cookie"), QByteArray("SESSDATA=new"));
        QCOMPARE(fake->requests.size(), 4);
        QCOMPARE(fake->requests.at(1).rawHeader("Cookie"), QByteArray("SESSDATA=rejected"));

        // Revalidating the exact active cookie is not a failed replacement: the server
        // has rejected that credential, so it must be retired and removed.
        store.hold = false;
        account.save("SESSDATA=new");
        QTRY_COMPARE(qvariant_cast<BiliAccountState>(states.last().first()).status,
                     BiliAccountStatus::CredentialRejected);
        QVERIFY(!qvariant_cast<BiliAccountState>(states.last().first()).signedIn);
        QVERIFY(account.cookie().isEmpty());
        QVERIFY(!store.entries.contains("bilibili.cookie"));
    }
    void restoreOnlyRemovesAnExplicitlyRejectedOrMalformedCredential_data()
    {
        QTest::addColumn<QByteArray>("stored");
        QTest::addColumn<QByteArray>("reply");
        QTest::addColumn<int>("httpStatus");
        QTest::addColumn<int>("expected");
        QTest::addColumn<bool>("removed");
        QTest::newRow("explicit-false") << QByteArray("SESSDATA=old")
            << QByteArray(R"({"code":0,"data":{"isLogin":false}})") << 200
            << int(BiliAccountStatus::CredentialRejected) << true;
        QTest::newRow("non-login-envelope") << QByteArray("SESSDATA=old")
            << QByteArray(R"({"code":-412,"data":{"isLogin":false}})") << 200
            << int(BiliAccountStatus::NetworkError) << false;
        QTest::newRow("malformed-envelope") << QByteArray("SESSDATA=old")
            << QByteArray(R"({"code":0,"data":{}})") << 200
            << int(BiliAccountStatus::NetworkError) << false;
        QTest::newRow("temporary-http-error") << QByteArray("SESSDATA=old") << QByteArray{} << 503
            << int(BiliAccountStatus::NetworkError) << false;
        QTest::newRow("malformed-stored-cookie") << QByteArray("notSESSDATA=old") << QByteArray{} << 200
            << int(BiliAccountStatus::InvalidCookie) << true;
    }
    void restoreOnlyRemovesAnExplicitlyRejectedOrMalformedCredential()
    {
        QFETCH(QByteArray, stored);
        QFETCH(QByteArray, reply);
        QFETCH(int, httpStatus);
        QFETCH(int, expected);
        QFETCH(bool, removed);
        test::FakeSecretStore store;
        store.entries.insert("bilibili.cookie", stored);
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        auto plan = test::biliJson(reply);
        plan.status = httpStatus;
        fake->plans = {plan};
        Account account(store, std::move(manager));
        QSignalSpy states(&account, &Account::changed);
        QSignalSpy applied(&account, &Account::cookieChanged);
        account.restore();
        QVERIFY(account.cookie().isEmpty());
        QTRY_COMPARE(int(qvariant_cast<BiliAccountState>(states.last().first()).status), expected);
        QVERIFY(!qvariant_cast<BiliAccountState>(states.last().first()).signedIn);
        QVERIFY(account.cookie().isEmpty());
        QCOMPARE(applied.size(), 0);
        QCOMPARE(store.entries.contains("bilibili.cookie"), !removed);
        QCOMPARE(store.removes, removed ? 1 : 0);
        QCOMPARE(fake->requests.size(), expected == int(BiliAccountStatus::InvalidCookie) ? 0 : 1);
    }
    void clearingCancelsValidation()
    {
        test::FakeSecretStore store;
        store.entries.insert("bilibili.cookie", "SESSDATA=prior");
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        auto plan = test::biliJson(R"({"code":0,"data":{"isLogin":true,"uname":"old-user"}})");
        plan.delayMs = -1;
        fake->plans = {plan};
        Account account(store, std::move(manager));
        QSignalSpy applied(&account, &Account::cookieChanged);
        account.restore();
        QTRY_COMPARE(fake->requests.size(), 1);
        QVERIFY(account.cookie().isEmpty());
        account.clear();
        QTRY_VERIFY(!store.entries.contains("bilibili.cookie"));
        QVERIFY(account.cookie().isEmpty());
        QCOMPARE(applied.size(), 0);
        QCOMPARE(store.writes, 0);
    }
    void cancelValidationDiscardsLateResult()
    {
        test::FakeSecretStore store;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        auto plan = test::biliJson(R"({"code":0,"data":{"isLogin":true,"uname":"canceled"}})");
        plan.delayMs = -1;
        fake->plans = {plan};
        Account account(store, std::move(manager));
        QSignalSpy finished(&account, &Account::saveFinished);
        QSignalSpy applied(&account, &Account::cookieChanged);
        QVERIFY(account.save("SESSDATA=canceled"));
        QTRY_COMPARE(fake->requests.size(), 1);
        QVERIFY(account.busy());
        account.cancelSave();
        QVERIFY(!account.busy());
        QCoreApplication::processEvents();
        QCOMPARE(finished.size(), 1);
        QCOMPARE(qvariant_cast<BiliAccountStatus>(finished.first().first()),
                 BiliAccountStatus::LoggedOut);
        QCOMPARE(store.writes, 0);
        QCOMPARE(applied.size(), 0);
        QVERIFY(store.entries.isEmpty());
        QVERIFY(account.cookie().isEmpty());
    }
    void canceledWriteRestoresCommittedCredential_data()
    {
        QTest::addColumn<bool>("previousLogin");
        QTest::addColumn<bool>("closing");
        QTest::newRow("cancel-first-login") << false << false;
        QTest::newRow("cancel-replacement") << true << false;
        QTest::newRow("close-first-login") << false << true;
        QTest::newRow("close-replacement") << true << true;
    }
    void canceledWriteRestoresCommittedCredential()
    {
        QFETCH(bool, previousLogin);
        QFETCH(bool, closing);
        test::FakeSecretStore store;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        const auto valid = test::biliJson(R"({"code":0,"data":{"isLogin":true,"uname":"user"}})");
        fake->plans = {valid, valid};
        Account account(store, std::move(manager));
        QSignalSpy applied(&account, &Account::cookieChanged);
        if (previousLogin) {
            QVERIFY(account.save("SESSDATA=old"));
            QTRY_COMPARE(applied.size(), 1);
        } else {
            account.restore();
            QTRY_VERIFY(!account.busy());
        }
        const auto previous = account.cookie();
        const int appliedBefore = applied.size();
        const int writesBefore = store.writes;
        QSignalSpy finished(&account, &Account::saveFinished);
        store.hold = true;
        QVERIFY(account.save("SESSDATA=canceled"));
        QTRY_COMPARE(store.writes, writesBefore + 1);
        if (closing)
            account.close();
        else
            account.cancelSave();
        QVERIFY(account.busy());
        QVERIFY(!account.save("SESSDATA=overlapping"));
        store.release(); // original write settles, rollback must settle before a new save
        QVERIFY(account.busy());
        QCOMPARE(account.cookie(), previous);
        QCOMPARE(applied.size(), appliedBefore);
        store.release();
        QVERIFY(!account.busy());
        QCOMPARE(finished.size(), 1);
        QCOMPARE(qvariant_cast<BiliAccountStatus>(finished.first().first()),
                 previousLogin ? BiliAccountStatus::LoggedIn : BiliAccountStatus::LoggedOut);
        QCOMPARE(store.entries.value("bilibili.cookie"), previous);
        QCOMPARE(store.entries.contains("bilibili.cookie"), previousLogin);
        QCOMPARE(account.cookie(), previous);
        QCOMPARE(applied.size(), appliedBefore);
        QCOMPARE(store.maxInFlight, 1);
    }
    void cancellationPreservesUnvalidatedStoredLogin()
    {
        test::FakeSecretStore store;
        store.entries.insert("bilibili.cookie", "SESSDATA=prior-unvalidated");
        auto manager = std::make_unique<test::FakeGetManager>();
        auto unavailable = test::biliJson("{}");
        unavailable.status = 503;
        manager->plans = {unavailable,
            test::biliJson(R"({"code":0,"data":{"isLogin":true,"uname":"new"}})")};
        Account account(store, std::move(manager));
        account.restore();
        QTRY_VERIFY(!account.busy());
        QVERIFY(account.cookie().isEmpty());
        store.hold = true;
        QVERIFY(account.save("SESSDATA=canceled"));
        QTRY_COMPARE(store.writes, 1);
        account.cancelSave();
        store.release();
        store.release();
        QVERIFY(!account.busy());
        QCOMPARE(store.entries.value("bilibili.cookie"), QByteArray("SESSDATA=prior-unvalidated"));
        QVERIFY(account.cookie().isEmpty());
    }
    void cancellationStorageFailureIsVisible()
    {
        test::FakeSecretStore store;
        auto manager = std::make_unique<test::FakeGetManager>();
        manager->plans = {test::biliJson(R"({"code":0,"data":{"isLogin":true,"uname":"new"}})")};
        Account account(store, std::move(manager));
        account.restore();
        QTRY_VERIFY(!account.busy());
        QSignalSpy finished(&account, &Account::saveFinished);
        store.hold = true;
        QVERIFY(account.save("SESSDATA=canceled"));
        QTRY_COMPARE(store.writes, 1);
        account.cancelSave();
        store.failWith = secrets::SecretError::Unavailable;
        store.release(); // pending write succeeds; compensating deletion reports failure
        store.release();
        QCOMPARE(finished.size(), 1);
        QCOMPARE(qvariant_cast<BiliAccountStatus>(finished.first().first()),
                 BiliAccountStatus::StorageError);
        QVERIFY(account.cookie().isEmpty());
    }
    void malformedCookieNeverStored()
    {
        test::FakeSecretStore store;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        Account account(store, std::move(manager));
        for (const auto& cookie : {QByteArray(), QByteArray("SESSDATA=a\r\nX: y"),
                                  QByteArray("foo=bar"), QByteArray(20000, 'a')})
            account.save(cookie);
        QCOMPARE(store.writes, 0);
        QCOMPARE(fake->requests.size(), 0);
    }
};
QTEST_GUILESS_MAIN(BiliAccountTest)
#include "bili_account_test.moc"
