#include "application/backend/backend_facade.h"

#include <QSignalSpy>
#include <QtTest>

using namespace cirrus::application;
using namespace cirrus::domain;

class BackendFacadeTest : public QObject
{
    Q_OBJECT
  private slots:
    void rejectsBeforeReadyAndBoundsMailbox();
    void newerIntentDropsAlreadyQueuedEvents();
    void closingRejectsLateStartupAndAcknowledgesPending();
    void readyObserverMayClose();
    void musicResultCannotSurviveLogout();
    void playbackHasIntentAndSessionBarriers();
    void sourceSelectionDefersLyricsAndRejectsStaleLoads();
    void spectrumFollowsLatestSubscriptionWhenBusy();
    void spectrumAdmissionPreservesBiliPreloadRetirement();
    void spectrumSurvivesSessionChangeDuringAdmission();
};

static void ready(BackendFacade& facade)
{
    facade.start();
    BackendEvent event;
    event.kind = BackendEvent::Kind::Started;
    facade.deliver(event);
}

void BackendFacadeTest::rejectsBeforeReadyAndBoundsMailbox()
{
    BackendFacade facade;
    QCOMPARE(facade.beginLogin(), 0ULL);
    ready(facade);
    QSignalSpy commands(&facade, &BackendFacade::commandRequested);
    for (int i = 0; i < 32; ++i)
        QVERIFY(facade.poll() != 0);
    QCOMPARE(facade.poll(), 0ULL);
    BackendEvent ack;
    ack.kind = BackendEvent::Kind::Acknowledged;
    ack.commandId = qvariant_cast<BackendCommand>(commands.first().at(0)).id;
    ack.accepted = true;
    facade.deliver(ack);
    QVERIFY(facade.poll() != 0);
}

void BackendFacadeTest::newerIntentDropsAlreadyQueuedEvents()
{
    BackendFacade facade;
    ready(facade);
    QSignalSpy commands(&facade, &BackendFacade::commandRequested);
    QSignalSpy signedIn(&facade, &BackendFacade::signedIn);
    QVERIFY(facade.beginLogin() != 0);
    const auto login = qvariant_cast<BackendCommand>(commands.last().at(0));
    BackendEvent session;
    session.kind = BackendEvent::Kind::Session;
    session.generation = login.generation;
    session.session = {
        {QUuid::createUuid(), 3}, SessionPhase::Authenticated, QStringLiteral("101")};
    facade.deliver(session);
    QCOMPARE(facade.snapshot().phase, SessionPhase::Authenticated);
    QVERIFY(facade.signOut() != 0);
    QVERIFY(!facade.snapshot().token.isValid()); // intent barrier precedes backend work
    facade.deliver(session);                     // already queued before UI clicked logout
    session.kind = BackendEvent::Kind::SignedIn;
    facade.deliver(session);
    QCOMPARE(signedIn.size(), 0);
    QVERIFY(!facade.snapshot().token.isValid());
    QSignalSpy saved(&facade, &BackendFacade::savedSessionCompleted);
    session.kind = BackendEvent::Kind::Saved;
    session.saved = AuthFailure{AuthError::CredentialRejected};
    facade.deliver(session);
    QCOMPARE(saved.size(), 1); // old persistence outcome is reportable, never a login
    QVERIFY(!facade.snapshot().token.isValid());
}

void BackendFacadeTest::closingRejectsLateStartupAndAcknowledgesPending()
{
    BackendFacade facade;
    ready(facade);
    QSignalSpy ack(&facade, &BackendFacade::acknowledged);
    QSignalSpy stopped(&facade, &BackendFacade::stopped);
    QVERIFY(facade.beginLogin() != 0);
    facade.close();
    facade.close();
    QCOMPARE(ack.size(), 1);
    QCOMPARE(ack.first().at(1).toBool(), false);
    QCOMPARE(facade.restore(), 0ULL);
    BackendEvent late;
    late.kind = BackendEvent::Kind::Started;
    facade.deliver(late);
    QCOMPARE(facade.state(), BackendState::Stopping);
    facade.finishClose(true);
    facade.finishClose(false);
    QCOMPARE(stopped.size(), 1);
    QCOMPARE(stopped.first().first().toBool(), true);
    facade.start();
    QCOMPARE(facade.state(), BackendState::Stopped);
}

void BackendFacadeTest::readyObserverMayClose()
{
    BackendFacade facade;
    QSignalSpy started(&facade, &BackendFacade::started);
    connect(&facade, &BackendFacade::stateChanged, &facade, [&](BackendState state) {
        if (state == BackendState::Ready)
            facade.close();
    });
    ready(facade);
    QCOMPARE(facade.state(), BackendState::Stopping);
    QCOMPARE(started.size(), 0);
}

void BackendFacadeTest::musicResultCannotSurviveLogout()
{
    BackendFacade facade;
    ready(facade);
    BackendEvent event;
    event.kind = BackendEvent::Kind::Session;
    event.session = {{QUuid::createUuid(), 1}, SessionPhase::Guest, {}};
    facade.deliver(event);
    QSignalSpy requests(&facade, &BackendFacade::musicRequested);
    QSignalSpy completed(&facade, &BackendFacade::musicCompleted);
    const auto id = facade.lyrics({QStringLiteral("101")});
    QVERIFY(id != 0);
    const auto request = qvariant_cast<MusicCommand>(requests.first().first());
    QVERIFY(facade.signOut() != 0);
    facade.deliverMusic({id, request.generation, request.context, SongLyrics{}});
    QTRY_COMPARE(completed.size(), 1);
    QCOMPARE(std::get<MusicFailure>(qvariant_cast<MusicResult>(completed.first().at(2))).error,
             MusicError::StaleContext);
    QCOMPARE(facade.lyrics({QStringLiteral("101")}), 0ULL);
}

void BackendFacadeTest::playbackHasIntentAndSessionBarriers()
{
    BackendFacade facade;
    ready(facade);
    BackendEvent session;
    session.kind = BackendEvent::Kind::Session;
    session.session = {{QUuid::createUuid(), 1}, SessionPhase::Guest, {}};
    facade.deliver(session);
    QSignalSpy commands(&facade, &BackendFacade::playbackRequested);
    QVERIFY(facade.playSong({"1"}));
    const auto first = qvariant_cast<PlaybackCommand>(commands.last().first());
    QVERIFY(facade.playSong({"2"}));
    const auto second = qvariant_cast<PlaybackCommand>(commands.last().first());
    PlaybackSnapshot old;
    old.token = first.token;
    old.song = {"1"};
    old.state = PlaybackState::Playing;
    old.spectrum[0] = 80;
    facade.deliverPlayback({first.generation, old});
    QCOMPARE(facade.playback().song.value, "2");
    QVERIFY(facade.playback().spectrum == PlaybackSpectrum{});
    PlaybackSnapshot current;
    current.token = second.token;
    current.song = {"2"};
    current.state = PlaybackState::Playing;
    current.spectrum[1] = 115;
    facade.deliverPlayback({second.generation, current});
    QCOMPARE(facade.playback().state, PlaybackState::Playing);
    facade.setPlaybackSpectrumEnabled(true);
    QCOMPARE(commands.size(), 3);
    const auto capture = qvariant_cast<PlaybackCommand>(commands.last().first());
    QVERIFY(capture.id);
    QCOMPARE(capture.action, PlaybackAction::Spectrum);
    QVERIFY(capture.spectrumEnabled);
    QCOMPARE(capture.token, second.token);
    QCOMPARE(facade.playback().spectrum[1], 115);
    QVERIFY(facade.stopPlayback());
    facade.deliverPlayback({second.generation, current});
    QCOMPARE(facade.playback().state, PlaybackState::Empty);
    QVERIFY(facade.playback().spectrum == PlaybackSpectrum{});
    QVERIFY(facade.signOut());
    facade.deliverPlayback({second.generation, current});
    QCOMPARE(facade.playback().state, PlaybackState::Empty);
    QCOMPARE(facade.playSong({"3"}), 0ULL);
    facade.close();
    facade.deliverPlayback({second.generation, current});
    QCOMPARE(facade.playback().state, PlaybackState::Empty);
}

static void acknowledge(BackendFacade& facade, quint64 id, bool accepted = true)
{
    BackendEvent event;
    event.kind = BackendEvent::Kind::Acknowledged;
    event.commandId = id;
    event.accepted = accepted;
    facade.deliver(event);
}

void BackendFacadeTest::sourceSelectionDefersLyricsAndRejectsStaleLoads()
{
    BackendFacade facade;
    ready(facade);
    BackendEvent session;
    session.kind = BackendEvent::Kind::Session;
    session.session = {{QUuid::createUuid(), 1}, SessionPhase::Guest, {}};
    facade.deliver(session);
    QSignalSpy plays(&facade, &BackendFacade::playbackRequested);
    QSignalSpy queries(&facade, &BackendFacade::musicRequested);
    const auto first = facade.playSong({"1"});
    QVERIFY(first);
    QVERIFY(!qvariant_cast<PlaybackCommand>(plays.last().first()).query.allowBiliSource);
    QCOMPARE(facade.playbackLyrics(first), quint64(0));
    QCOMPARE(queries.size(), 0);
    facade.setAllowBiliSource(true);
    const auto second = facade.playSong({"2"});
    const auto command = qvariant_cast<PlaybackCommand>(plays.last().first());
    QVERIFY(command.query.allowBiliSource);
    PlaybackSourceSelection selected{command.token, {"2"}, SourceProvider::Bilibili,
                                    BiliStreamMeta{"BV1testpage", "456", "30280", {}}};
    facade.deliverPlaybackSource(selected);
    QVERIFY(facade.playbackLyrics(second));
    const auto query = std::get<PlaybackLyricQuery>(
        qvariant_cast<MusicCommand>(queries.last().first()).query);
    QCOMPARE(query.source.provider, SourceProvider::Bilibili);
    QCOMPARE(query.source.bili->cid, QString("456"));
    const auto preloaded = facade.preloadSong({"3"});
    QVERIFY(preloaded);
    QVERIFY(qvariant_cast<PlaybackCommand>(plays.last().first()).query.allowBiliSource);
    selected.token.generation = first;
    facade.deliverPlaybackSource(selected);
    QVERIFY(!facade.playbackSource(first));
    QVERIFY(facade.stopPlayback());
    QVERIFY(!facade.playbackSource(second));
    QCOMPARE(facade.playbackLyrics(second), quint64(0));
    facade.deliverPlaybackSource(query.source);
    QVERIFY(!facade.playbackSource(second));
    QSignalSpy completed(&facade, &BackendFacade::musicCompleted);
    const auto oldQuery = qvariant_cast<MusicCommand>(queries.first().first());
    SongLyrics retired;
    retired.song = {"2"};
    facade.deliverMusic({oldQuery.id, oldQuery.generation, oldQuery.context, retired});
    QCOMPARE(completed.size(), 1);
    QCOMPARE(std::get<MusicFailure>(qvariant_cast<MusicResult>(completed.first().at(2))).error,
             MusicError::StaleContext);
}

void BackendFacadeTest::spectrumFollowsLatestSubscriptionWhenBusy()
{
    BackendFacade facade;
    ready(facade);
    BackendEvent session;
    session.kind = BackendEvent::Kind::Session;
    session.session = {{QUuid::createUuid(), 1}, SessionPhase::Guest, {}};
    facade.deliver(session);
    QSignalSpy commands(&facade, &BackendFacade::playbackRequested);
    QList<quint64> pending;
    for (int i = 0; i < 32; ++i) {
        const auto id = facade.poll();
        QVERIFY(id);
        pending.append(id);
    }
    facade.setPlaybackSpectrumEnabled(true);
    facade.setPlaybackSpectrumEnabled(false);
    acknowledge(facade, pending.takeFirst());
    QVERIFY(commands.isEmpty()); // opened and closed before admission
    const auto last = facade.poll();
    QVERIFY(last);
    facade.setPlaybackSpectrumEnabled(true);
    QVERIFY(commands.isEmpty());
    acknowledge(facade, pending.takeFirst());
    QCOMPARE(commands.size(), 1);
    const auto start = qvariant_cast<PlaybackCommand>(commands.first().first());
    QVERIFY(start.spectrumEnabled);
    QCOMPARE(facade.poll(), 0ULL); // still bounded
    facade.setPlaybackSpectrumEnabled(false);
    acknowledge(facade, last);
    QCOMPARE(commands.size(), 1); // only one subscription command in flight
    acknowledge(facade, start.id);
    QCOMPARE(commands.size(), 2);
    const auto stop = qvariant_cast<PlaybackCommand>(commands.last().first());
    QCOMPARE(stop.action, PlaybackAction::Spectrum);
    QVERIFY(!stop.spectrumEnabled);
    acknowledge(facade, start.id); // duplicate
    acknowledge(facade, stop.id);
    QCOMPARE(commands.size(), 2);
}

void BackendFacadeTest::spectrumAdmissionPreservesBiliPreloadRetirement()
{
    BackendFacade facade;
    ready(facade);
    BackendEvent session;
    session.kind = BackendEvent::Kind::Session;
    session.session = {{QUuid::createUuid(), 1}, SessionPhase::Guest, {}};
    facade.deliver(session);
    QSignalSpy commands(&facade, &BackendFacade::playbackRequested);
    QSignalSpy retired(&facade, &BackendFacade::preloadRetired);
    const auto playing = facade.playSong({"1"});
    QVERIFY(playing);
    facade.setAllowBiliSource(true);
    const auto preload = facade.preloadSong({"2"});
    QVERIFY(preload);
    for (int i = 0; i < 29; ++i)
        QVERIFY(facade.poll());
    facade.setAllowBiliSource(false); // cancellation takes the last ordinary slot
    QVERIFY(facade.retiringPreload());
    QCOMPARE(commands.size(), 3);
    const auto cancel = qvariant_cast<PlaybackCommand>(commands.last().first());
    QCOMPARE(cancel.action, PlaybackAction::Preload);
    facade.setPlaybackSpectrumEnabled(true);
    QCOMPARE(commands.size(), 3);
    acknowledge(facade, cancel.id);
    QVERIFY(!facade.retiringPreload());
    QCOMPARE(retired.size(), 1);
    QCOMPARE(retired.first().first().toULongLong(), preload);
    QCOMPARE(commands.size(), 4);
    const auto capture = qvariant_cast<PlaybackCommand>(commands.last().first());
    QCOMPARE(capture.action, PlaybackAction::Spectrum);
    QCOMPARE(capture.token.generation, playing);
    QVERIFY(capture.spectrumEnabled);
}

void BackendFacadeTest::spectrumSurvivesSessionChangeDuringAdmission()
{
    BackendFacade facade;
    QSignalSpy commands(&facade, &BackendFacade::playbackRequested);
    facade.setPlaybackSpectrumEnabled(true);
    ready(facade);
    QVERIFY(commands.isEmpty());
    BackendEvent session;
    session.kind = BackendEvent::Kind::Session;
    session.session = {{QUuid::createUuid(), 1}, SessionPhase::Guest, {}};
    facade.deliver(session);
    QCOMPARE(commands.size(), 1);
    const auto first = qvariant_cast<PlaybackCommand>(commands.first().first());
    session.session = {{QUuid::createUuid(), 2}, SessionPhase::Guest, {}};
    facade.deliver(session);
    acknowledge(facade, first.id, false);
    QCOMPARE(commands.size(), 2);
    const auto next = qvariant_cast<PlaybackCommand>(commands.last().first());
    QVERIFY(next.spectrumEnabled);
    QCOMPARE(next.token.session, session.session.token);
    acknowledge(facade, next.id, false);
    const auto other = facade.poll();
    QVERIFY(other);
    acknowledge(facade, other);
    QCOMPARE(commands.size(), 2); // no retry loop on rejection
    session.session = {{QUuid::createUuid(), 3}, SessionPhase::Guest, {}};
    facade.deliver(session);
    QCOMPARE(commands.size(), 3);
    facade.close();
    facade.deliver(session);
    QCOMPARE(commands.size(), 3);
}

QTEST_GUILESS_MAIN(BackendFacadeTest)
#include "backend_facade_test.moc"
