#include "keep_awake.h"
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QSignalSpy>
#include <QtTest>
using cirrus::ui::KeepAwake;

// The desktop's side.
class ScreenSaver : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.ScreenSaver")
  public:
    QList<uint> held;
    int asked = 0;
    uint next = 1;
  public slots:
    uint Inhibit(const QString& application, const QString& reason)
    {
        ++asked;
        if (application.isEmpty() || reason.isEmpty())
            return 0;
        held.append(next);
        return next++;
    }
    void UnInhibit(uint cookie) { held.removeOne(cookie); }
};

class KeepAwakeTest : public QObject
{
    Q_OBJECT
    const QString kService = QStringLiteral("org.freedesktop.ScreenSaver");
    const QString kPath = QStringLiteral("/org/freedesktop/ScreenSaver");
    std::unique_ptr<ScreenSaver> m_desktop;

    QDBusConnection bus() const { return QDBusConnection(QStringLiteral("desktop")); }
    void startDesktop()
    {
        m_desktop = std::make_unique<ScreenSaver>();
        auto c = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop");
        QVERIFY(c.registerObject(kPath, m_desktop.get(), QDBusConnection::ExportAllSlots));
        QVERIFY(c.registerService(kService));
    }
    void stopDesktop()
    {
        if (!m_desktop)
            return;
        // disconnectFromBus can leave a connection alive while Qt still has references.
        // Stop dispatching to the exported object before destroying the fake desktop.
        auto c = bus();
        c.unregisterService(kService);
        c.unregisterObject(kPath);
        QDBusConnection::disconnectFromBus(QStringLiteral("desktop"));
        m_desktop.reset();
    }

  private slots:
    void init()
    {
        auto session = QDBusConnection::sessionBus();
        if (!session.isConnected())
            QSKIP("no session bus");
        if (session.interface()->isServiceRegistered(kService))
            QSKIP("a real screen saver service runs here"); // dbus-run-session has none
    }
    void cleanup() { stopDesktop(); }

    void heldOnlyWhileWanted()
    {
        startDesktop();
        KeepAwake awake;
        QTest::qWait(50);
        QCOMPARE(m_desktop->asked, 0); // nothing on its own
        awake.setWanted(true);
        awake.setWanted(true);
        QTRY_COMPARE(m_desktop->held.size(), 1);
        awake.setWanted(false);
        QTRY_COMPARE(m_desktop->held.size(), 0);
        QCOMPARE(m_desktop->asked, 1);
    }
    void aPauseBeforeTheAnswerLeavesNothing()
    {
        startDesktop();
        KeepAwake awake;
        awake.setWanted(true);
        awake.setWanted(false);
        QTRY_COMPARE(m_desktop->asked, 1);
        QTRY_COMPARE(m_desktop->held.size(), 0);
        awake.setWanted(true);
        awake.setWanted(false);
        awake.setWanted(true); // while the first is under way: one is enough
        QTRY_COMPARE(m_desktop->asked, 2);
        QTest::qWait(50);
        QCOMPARE(m_desktop->asked, 2);
        QCOMPARE(m_desktop->held.size(), 1);
        awake.setWanted(false);
        QTRY_COMPARE(m_desktop->held.size(), 0); // UnInhibit is sent without blocking
    }
    void releasedAtTheEnd()
    {
        startDesktop();
        {
            KeepAwake awake;
            awake.setWanted(true);
            QTRY_COMPARE(m_desktop->held.size(), 1);
        }
        QTRY_COMPARE(m_desktop->held.size(), 0);
    }
    void askedAgainAfterARestart()
    {
        startDesktop();
        KeepAwake awake;
        awake.setWanted(true);
        QTRY_COMPARE(m_desktop->held.size(), 1);
        stopDesktop();
        QTest::qWait(50);
        startDesktop();
        QTRY_COMPARE(m_desktop->held.size(), 1);
        awake.setWanted(false);
        QTRY_COMPARE(m_desktop->held.size(), 0);
    }
    void saysOnceThatTheDesktopCannot()
    {
        KeepAwake awake;
        QSignalSpy failed(&awake, &KeepAwake::failed);
        awake.setWanted(true);
        QTRY_COMPARE(failed.size(), 1);
        awake.setWanted(false);
        awake.setWanted(true);
        QTest::qWait(100);
        QCOMPARE(failed.size(), 1);
        startDesktop(); // one appears later
        QTRY_COMPARE(m_desktop->held.size(), 1);
        awake.setWanted(false);
        QTRY_COMPARE(m_desktop->held.size(), 0);
    }
};
QTEST_GUILESS_MAIN(KeepAwakeTest)
#include "keep_awake_test.moc"
