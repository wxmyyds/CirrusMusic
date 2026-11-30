#include "infrastructure/bilibili/bili_stream_resolver.h"
#include "../support/synthetic_bilibili.h"

#include <QSignalSpy>
#include <QTest>
#include <QUrlQuery>

using namespace cirrus;
using namespace cirrus::application;
using namespace cirrus::domain;

namespace
{
class Catalog final : public IMusicGateway
{
  public:
    quint64 nextId = 0;
    bool refuse = false;
    QList<quint64> canceled;
    quint64 request(SessionToken, MusicQuery) override { return refuse ? 0 : ++nextId; }
    void cancel(quint64 id) override
    {
        canceled.append(id);
        emit completed(id, {}, MusicFailure{MusicError::Canceled});
    }
};

const QByteArray kIdlessDash =
    "{\"baseUrl\":\"https://cn.bilivideo.com/dash.mp4?deadline=1\",\"bandwidth\":192000,"
    "\"mimeType\":\"audio/mp4\",\"codecs\":\"mp4a.40.2\",\"size\":4800000}";
const QByteArray kProgressive =
    "{\"url\":\"https://cn.bilivideo.com/progressive.mp4?deadline=1\",\"length\":200000,"
    "\"size\":4800000}";

QByteArray playUrl(const QByteArray& audio, const QByteArray& progressive = {})
{
    return "{\"code\":0,\"data\":{\"dash\":{\"audio\":[" + audio + "]},\"durl\":[" +
           progressive + "]}}";
}

SongDetails details()
{
    Song song;
    song.id = {QStringLiteral("1")};
    song.title = QStringLiteral("Song");
    song.artists = {{std::nullopt, QStringLiteral("Artist")}};
    song.durationMs = 200000;
    return {{song}, {}};
}
} // namespace

class BiliResolverTest : public QObject
{
    Q_OBJECT
  private slots:
    void sourceMetadata_data()
    {
        QTest::addColumn<QByteArray>("mime");
        QTest::addColumn<QByteArray>("codec");
        QTest::addColumn<QString>("format");
        QTest::newRow("aac") << QByteArray("audio/mp4") << QByteArray("mp4a.40.2") << QString("aac");
        QTest::newRow("flac-mp4") << QByteArray("audio/mp4") << QByteArray("fLaC") << QString("flac-mp4");
        QTest::newRow("flac") << QByteArray("audio/flac") << QByteArray("fLaC") << QString("flac");
        QTest::newRow("dolby") << QByteArray("audio/mp4") << QByteArray("ec-3") << QString("eac3");
    }

    void sourceMetadata()
    {
        QFETCH(QByteArray, mime);
        QFETCH(QByteArray, codec);
        QFETCH(QString, format);
        Catalog catalog;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto playurl = test::kBiliPlayUrlSized;
        playurl.replace("\"mimeType\":\"audio/mp4\"", "\"mimeType\":\"" + mime +
                                                    "\",\"codecs\":\"" + codec + "\"");
        manager->plans = test::biliResolveSized();
        manager->plans.last() = test::biliJson(playurl);
        bilibili::StreamResolver resolver(catalog, std::make_unique<bilibili::BiliApi>(std::move(manager)));
        QSignalSpy spy(&resolver, &IStreamResolver::completed);
        const SessionToken token{QUuid::createUuid(), 1};
        resolver.resolve(token, {{QStringLiteral("1")}, AudioQuality::Exhigh, AudioQuality::Exhigh, true});
        emit catalog.completed(1, token, details());
        QTRY_COMPARE(spy.count(), 1);
        const auto result = qvariant_cast<StreamResult>(spy.first().at(2));
        QVERIFY(std::holds_alternative<StreamSource>(result));
        const auto& source = std::get<StreamSource>(result);
        QCOMPARE(source.provider, SourceProvider::Bilibili);
        QCOMPARE(source.format, format);
        QCOMPARE(source.size, qint64(4800000));
        QCOMPARE(std::get<StreamKey>(source.identity).key,
                 QStringLiteral("bili-auto-BV1testpage-456-id-30280"));
        QVERIFY(contentMd5(source).isEmpty());
        QVERIFY(source.bili);
        QCOMPARE(source.bili->bvid, QStringLiteral("BV1testpage"));
        QCOMPARE(source.bili->cid, QStringLiteral("456"));
        QCOMPARE(source.referer, QString::fromLatin1(bilibili::kBiliReferer));
        QVERIFY(!source.validUntil.hasExpired());
        QCOMPARE(qvariant_cast<SessionToken>(spy.first().at(1)), token);
    }

    void renewalPinsPageAndTrackWithoutCatalogOrReranking()
    {
        Catalog catalog;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        const QByteArray renewed =
            "{\"code\":0,\"data\":{\"dash\":{\"audio\":["
            "{\"id\":30232,\"baseUrl\":\"https://cn.bilivideo.com/other.mp4\",\"bandwidth\":480000,"
            "\"mimeType\":\"audio/mp4\",\"size\":4800000},"
            "{\"id\":30280,\"baseUrl\":\"https://cn.bilivideo.com/renewed.mp4\",\"bandwidth\":192000,"
            "\"mimeType\":\"audio/mp4\",\"size\":4800000}]}}}";
        auto missing = renewed;
        missing.replace("30280", "30216");
        fake->plans = {test::biliJson(test::kBiliFingerprint), test::biliJson(test::kBiliNav),
                       test::biliJson(renewed), test::biliJson(missing)};
        bilibili::StreamResolver resolver(
            catalog, std::make_unique<bilibili::BiliApi>(std::move(manager)));
        QSignalSpy spy(&resolver, &IStreamResolver::completed);
        const SessionToken context{QUuid::createUuid(), 1};
        MediaSource pinned;
        pinned.provider = SourceProvider::Bilibili;
        pinned.bili = BiliStreamMeta{"BV1testpage", "1234", "30280", {}};
        pinned.identity = StreamKey{"bili-auto-BV1testpage-1234-id-30280"};
        auto mismatched = pinned;
        mismatched.provider = SourceProvider::Netease;
        QCOMPARE(resolver.refresh(context, {{"1"}}, mismatched), quint64(0));
        mismatched = pinned;
        mismatched.bili->cid = QStringLiteral("01234");
        QCOMPARE(resolver.refresh(context, {{"1"}}, mismatched), quint64(0));
        QVERIFY(resolver.refresh(context, {{"1"}, AudioQuality::Lossless}, pinned));
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(catalog.nextId, quint64(0));
        QCOMPARE(fake->requests.size(), 3);
        const auto url = fake->requests.last().url();
        QCOMPARE(url.path(), QString("/x/player/wbi/playurl"));
        const QUrlQuery query(url);
        QCOMPARE(query.queryItemValue("bvid"), QString("BV1testpage"));
        QCOMPARE(query.queryItemValue("cid"), QString("1234"));
        const auto answer = qvariant_cast<StreamResult>(spy.first().at(2));
        QVERIFY(std::holds_alternative<StreamSource>(answer));
        QCOMPARE(std::get<StreamSource>(answer).url.path(), QString("/renewed.mp4"));
        QVERIFY(resolver.refresh(context, {{"1"}}, pinned));
        QTRY_COMPARE(spy.count(), 2);
        QCOMPARE(fake->requests.size(), 4);
        const auto failed = qvariant_cast<StreamResult>(spy.last().at(2));
        QVERIFY(std::holds_alternative<PlaybackFailure>(failed));
    }

    void renewalPinsIdlessDashWithoutSubstitution_data()
    {
        QTest::addColumn<bool>("withDigest");
        QTest::newRow("representation") << false;
        QTest::newRow("representation-and-digest") << true;
    }

    void renewalPinsIdlessDashWithoutSubstitution()
    {
        QFETCH(bool, withDigest);
        Catalog catalog;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        const QByteArray digest(32, 'a');
        const QByteArray original =
            withDigest ? "{\"md5\":\"" + digest + "\"," + kIdlessDash.mid(1) : kIdlessDash;
        auto renewed = original;
        if (withDigest)
            renewed.replace(digest, digest.toUpper()); // same digest, different API casing
        renewed.replace("cn.bilivideo.com/dash.mp4?deadline=1",
                        "upos-sz.bilivideo.com/renewed.mp4?deadline=2");
        auto bandwidth = original;
        bandwidth.replace("192000", "192001"); // same rounded kbps and quality band
        auto codec = original;
        codec.replace("mp4a.40.2", "mp4a.40.5"); // different representation, same decoder format
        auto mime = original;
        mime.replace("audio/mp4", "video/mp4");
        const QByteArray withId = "{\"id\":30280," + original.mid(1);
        const auto siblings = withId + ',' + bandwidth + ',' + codec + ',' + mime;

        fake->plans = test::biliResolveSized();
        fake->plans.last() = test::biliJson(playUrl(original, kProgressive));
        fake->plans.append(test::biliJson(playUrl(siblings + ',' + renewed, kProgressive)));
        fake->plans.append(test::biliJson(playUrl(siblings, kProgressive)));
        fake->plans.append(test::biliJson(playUrl(renewed + ',' + original, kProgressive)));
        if (withDigest) {
            auto differentBytes = renewed;
            differentBytes.replace(digest.toUpper(), QByteArray(32, 'b'));
            // Same size and representation metadata, but changed (then missing) digest.
            fake->plans.append(test::biliJson(playUrl(differentBytes)));
            fake->plans.append(test::biliJson(playUrl(kIdlessDash)));
        }
        bilibili::StreamResolver resolver(
            catalog, std::make_unique<bilibili::BiliApi>(std::move(manager)));
        QSignalSpy spy(&resolver, &IStreamResolver::completed);
        const SessionToken context{QUuid::createUuid(), 1};
        QVERIFY(resolver.resolve(context, {{"1"}, AudioQuality::Exhigh, AudioQuality::Exhigh, true}));
        emit catalog.completed(1, context, details());
        QTRY_COMPARE(spy.count(), 1);
        const auto initial = qvariant_cast<StreamResult>(spy.first().at(2));
        const auto* pinned = std::get_if<StreamSource>(&initial);
        QVERIFY(pinned);
        QCOMPARE(pinned->url.path(), QStringLiteral("/dash.mp4"));
        QCOMPARE(pinned->provider, SourceProvider::Bilibili);
        QVERIFY(pinned->bili);
        QVERIFY(pinned->bili->streamId.isEmpty());
        QVERIFY(hasIdentity(*pinned));

        QVERIFY(resolver.refresh(context, {{"1"}, AudioQuality::Lossless}, *pinned));
        QTRY_COMPARE(spy.count(), 2);
        const auto renewedResult = qvariant_cast<StreamResult>(spy.last().at(2));
        const auto* fresh = std::get_if<StreamSource>(&renewedResult);
        QVERIFY(fresh);
        QCOMPARE(fresh->url.path(), QStringLiteral("/renewed.mp4"));
        QCOMPARE(fresh->provider, pinned->provider);
        QVERIFY(fresh->bili == pinned->bili);
        QVERIFY(fresh->identity == pinned->identity);

        // Neither a missing exact representation, two exact matches nor changed digest may
        // renew the pinned source.
        const int completions = withDigest ? 6 : 4;
        for (int expectedCompletions = 3; expectedCompletions <= completions; ++expectedCompletions) {
            QVERIFY(resolver.refresh(context, {{"1"}}, *pinned));
            QTRY_COMPARE(spy.count(), expectedCompletions);
            const auto result = qvariant_cast<StreamResult>(spy.last().at(2));
            const auto* failure = std::get_if<PlaybackFailure>(&result);
            QVERIFY(failure);
            QCOMPARE(failure->error, PlaybackError::Unavailable);
        }
        QCOMPARE(catalog.nextId, quint64(1));
        QCOMPARE(fake->requests.size(), 4 + completions);
        for (qsizetype i = 5; i < fake->requests.size(); ++i) {
            const auto url = fake->requests.at(i).url();
            QCOMPARE(url.path(), QStringLiteral("/x/player/wbi/playurl"));
            const QUrlQuery query(url);
            QCOMPARE(query.queryItemValue(QStringLiteral("bvid")), QStringLiteral("BV1testpage"));
            QCOMPARE(query.queryItemValue(QStringLiteral("cid")), QStringLiteral("456"));
        }
    }

    void initialResolveDoesNotPinAmbiguousDash()
    {
        Catalog catalog;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        auto duplicate = kIdlessDash;
        duplicate.replace("dash.mp4", "other.mp4");
        fake->plans = test::biliResolveSized();
        fake->plans.last() = test::biliJson(playUrl(kIdlessDash + ',' + duplicate, kProgressive));
        bilibili::StreamResolver resolver(
            catalog, std::make_unique<bilibili::BiliApi>(std::move(manager)));
        QSignalSpy spy(&resolver, &IStreamResolver::completed);
        const SessionToken context{QUuid::createUuid(), 1};
        QVERIFY(resolver.resolve(context, {{"1"}, AudioQuality::Exhigh, AudioQuality::Exhigh, true}));
        emit catalog.completed(1, context, details());
        QTRY_COMPARE(spy.count(), 1);
        const auto result = qvariant_cast<StreamResult>(spy.first().at(2));
        const auto* failure = std::get_if<PlaybackFailure>(&result);
        QVERIFY(failure);
        QCOMPARE(failure->error, PlaybackError::Unavailable);
        QCOMPARE(fake->requests.size(), 5);
    }

    void renewalDoesNotReplaceProgressiveFileWithDash()
    {
        Catalog catalog;
        auto manager = std::make_unique<test::FakeGetManager>();
        auto* fake = manager.get();
        auto renewed = kProgressive;
        renewed.replace("deadline=1", "deadline=2");
        fake->plans = test::biliResolveSized();
        fake->plans.last() = test::biliJson(playUrl({}, kProgressive));
        fake->plans.append(test::biliJson(playUrl(kIdlessDash, renewed)));
        fake->plans.append(test::biliJson(playUrl(kIdlessDash)));
        bilibili::StreamResolver resolver(
            catalog, std::make_unique<bilibili::BiliApi>(std::move(manager)));
        QSignalSpy spy(&resolver, &IStreamResolver::completed);
        const SessionToken context{QUuid::createUuid(), 1};
        QVERIFY(resolver.resolve(context, {{"1"}, AudioQuality::Exhigh, AudioQuality::Exhigh, true}));
        emit catalog.completed(1, context, details());
        QTRY_COMPARE(spy.count(), 1);
        const auto initial = qvariant_cast<StreamResult>(spy.first().at(2));
        const auto* pinned = std::get_if<StreamSource>(&initial);
        QVERIFY(pinned);
        QCOMPARE(pinned->url.path(), QStringLiteral("/progressive.mp4"));
        QVERIFY(pinned->bili);
        QVERIFY(pinned->bili->streamId.isEmpty());

        QVERIFY(resolver.refresh(context, {{"1"}}, *pinned));
        QTRY_COMPARE(spy.count(), 2);
        const auto answer = qvariant_cast<StreamResult>(spy.last().at(2));
        const auto* fresh = std::get_if<StreamSource>(&answer);
        QVERIFY(fresh);
        QCOMPARE(fresh->url.path(), QStringLiteral("/progressive.mp4"));
        QCOMPARE(fresh->url.query(), QStringLiteral("deadline=2"));
        QVERIFY(fresh->identity == pinned->identity);
        QVERIFY(fresh->bili == pinned->bili);

        QVERIFY(resolver.refresh(context, {{"1"}}, *pinned));
        QTRY_COMPARE(spy.count(), 3);
        const auto missing = qvariant_cast<StreamResult>(spy.last().at(2));
        const auto* failure = std::get_if<PlaybackFailure>(&missing);
        QVERIFY(failure);
        QCOMPARE(failure->error, PlaybackError::Unavailable);
        QCOMPARE(fake->requests.size(), 7);
        QCOMPARE(catalog.nextId, quint64(1));
    }

    void synchronousCatalogCancelCannotComplete()
    {
        Catalog catalog;
        bilibili::StreamResolver resolver(catalog, nullptr);
        QSignalSpy spy(&resolver, &IStreamResolver::completed);
        const auto id = resolver.resolve({}, {{QStringLiteral("1")}});
        resolver.cancel(id);
        QCOMPARE(catalog.canceled, QList<quint64>{1});
        QCOMPARE(spy.count(), 0);
    }

    void refusedCatalogCompletionIsCancelable()
    {
        Catalog catalog;
        catalog.refuse = true;
        bilibili::StreamResolver resolver(catalog, nullptr);
        QSignalSpy spy(&resolver, &IStreamResolver::completed);
        resolver.cancel(resolver.resolve({}, {{QStringLiteral("1")}}));
        QCoreApplication::processEvents();
        QCOMPARE(spy.count(), 0);
    }
};

QTEST_GUILESS_MAIN(BiliResolverTest)
#include "bili_resolver_test.moc"
