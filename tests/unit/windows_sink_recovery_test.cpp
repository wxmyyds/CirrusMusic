#include "infrastructure/media/audio_output.h"
#include <QtTest>

using cirrus::media::WindowsSinkRecovery;

class WindowsSinkRecoveryTest : public QObject
{
    Q_OBJECT
  private slots:
    void onlyAStoppedSinkWithAnIoErrorNeedsRecovery()
    {
        WindowsSinkRecovery recovery;
        recovery.onResume();
        for (const auto state : {QtAudio::ActiveState, QtAudio::SuspendedState, QtAudio::IdleState})
            QVERIFY(!recovery.takeRestart(state, QtAudio::IOError));
        for (const auto error : {QtAudio::NoError, QtAudio::OpenError, QtAudio::FatalError})
            QVERIFY(!recovery.takeRestart(QtAudio::StoppedState, error));
        QVERIFY(recovery.takeRestart(QtAudio::StoppedState, QtAudio::IOError));
    }

    void persistentIoErrorRestartsOnlyOncePerResume()
    {
        WindowsSinkRecovery recovery;
        recovery.onResume();
        QVERIFY(recovery.takeRestart(QtAudio::StoppedState, QtAudio::IOError));
        QVERIFY(!recovery.takeRestart(QtAudio::StoppedState, QtAudio::IOError));
        QVERIFY(!recovery.takeRestart(QtAudio::ActiveState, QtAudio::NoError));
        QVERIFY(!recovery.takeRestart(QtAudio::StoppedState, QtAudio::IOError));
        recovery.onResume();
        QVERIFY(recovery.takeRestart(QtAudio::StoppedState, QtAudio::IOError));
    }
};

QTEST_GUILESS_MAIN(WindowsSinkRecoveryTest)
#include "windows_sink_recovery_test.moc"
