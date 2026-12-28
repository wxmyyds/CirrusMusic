#pragma once

#include <QObject>

#ifdef Q_OS_LINUX
#include <QDBusConnection>
#endif

namespace cirrus::ui
{

// Keeps the desktop from locking or turning off the screen for being idle, while wanted
// (the keepAwake setting is on and a song plays, see main.cpp). Linux:
// org.freedesktop.ScreenSaver on the session bus (KDE, GNOME, hypridle, Noctalia …);
// Windows and macOS: the system's own request. Not yet verified on those two.
class KeepAwake : public QObject
{
    Q_OBJECT
  public:
    explicit KeepAwake(QObject* parent = nullptr);
    ~KeepAwake() override;

    void setWanted(bool wanted);

  signals:
    // The desktop can't do it; said once until it works again.
    void failed();

  private:
    void request();
    void release();
    void fail(const QString& error);

    bool m_wanted = false;
    bool m_failed = false;
#ifdef Q_OS_LINUX
    QDBusConnection m_bus;
    bool m_asking = false; // an Inhibit call is under way
    bool m_held = false;
    quint32 m_cookie = 0;
    quint64 m_owner = 0; // counts the service's owners: a cookie is only good with its own
#elif defined(Q_OS_MACOS)
    quint32 m_assertion = 0; // IOPMAssertionID, 0: none
#endif
};

} // namespace cirrus::ui
