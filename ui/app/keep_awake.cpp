#include "keep_awake.h"
#include "logging/log.h"

#ifdef Q_OS_LINUX
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#elif defined(Q_OS_WIN)
#include <qt_windows.h>
#elif defined(Q_OS_MACOS)
#include <IOKit/pwr_mgt/IOPMLib.h>
#endif

namespace cirrus::ui
{

void KeepAwake::setWanted(bool wanted)
{
    if (m_wanted == wanted)
        return;
    m_wanted = wanted;
    if (wanted)
        request();
    else
        release();
}

void KeepAwake::fail(const QString& error)
{
    if (m_failed)
        return;
    m_failed = true;
    log::warn(lcPlatform, "keep_awake.failed", {"err", error});
    emit failed();
}

#ifdef Q_OS_LINUX

namespace
{
const QString kService = QStringLiteral("org.freedesktop.ScreenSaver");

QDBusMessage message(const QString& method)
{
    return QDBusMessage::createMethodCall(kService, QStringLiteral("/org/freedesktop/ScreenSaver"),
                                          kService, method);
}
} // namespace

KeepAwake::KeepAwake(QObject* parent) : QObject(parent), m_bus(QDBusConnection::sessionBus())
{
    // The service restarted (the desktop shell did): it forgot us, ask again.
    auto* watcher =
        new QDBusServiceWatcher(kService, m_bus, QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(watcher, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this](const QString&, const QString& before, const QString& now) {
                if (!before.isEmpty()) {
                    ++m_owner;
                    m_held = false;
                }
                if (!now.isEmpty() && m_wanted)
                    request();
            });
}

KeepAwake::~KeepAwake() { release(); }

void KeepAwake::request()
{
    if (m_asking || m_held)
        return;
    m_asking = true;
    QDBusMessage call = message(QStringLiteral("Inhibit"));
    call << QStringLiteral("Cirrus") << QStringLiteral("Playing music");
    auto* pending = new QDBusPendingCallWatcher(m_bus.asyncCall(call), this);
    connect(pending, &QDBusPendingCallWatcher::finished, this, [this, pending, owner = m_owner] {
        pending->deleteLater();
        m_asking = false;
        const QDBusPendingReply<quint32> reply = *pending;
        if (owner != m_owner) { // answered by one that is gone
            if (m_wanted)
                request();
            return;
        }
        if (reply.isError()) {
            if (m_wanted)
                fail(reply.error().name());
            return;
        }
        m_cookie = reply.value();
        m_held = true;
        m_failed = false;
        log::debug(lcPlatform, "keep_awake.on");
        if (!m_wanted) // paused meanwhile
            release();
    });
}

void KeepAwake::release()
{
    if (!m_held) // one being asked for goes once it is answered
        return;
    m_held = false;
    QDBusMessage call = message(QStringLiteral("UnInhibit"));
    call << m_cookie;
    m_bus.call(call, QDBus::NoBlock);
    log::debug(lcPlatform, "keep_awake.off");
}

#elif defined(Q_OS_WIN)

KeepAwake::KeepAwake(QObject* parent) : QObject(parent) {}
KeepAwake::~KeepAwake() { setWanted(false); }

// Belongs to the calling thread: always the main one.
void KeepAwake::request()
{
    if (!SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED))
        fail(QStringLiteral("SetThreadExecutionState"));
}

void KeepAwake::release() { SetThreadExecutionState(ES_CONTINUOUS); }

#elif defined(Q_OS_MACOS)

KeepAwake::KeepAwake(QObject* parent) : QObject(parent) {}
KeepAwake::~KeepAwake() { setWanted(false); }

void KeepAwake::request()
{
    IOPMAssertionID id = kIOPMNullAssertionID;
    const IOReturn result =
        IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                    kIOPMAssertionLevelOn, CFSTR("Cirrus: playing music"), &id);
    if (result == kIOReturnSuccess)
        m_assertion = id;
    else
        fail(QString::number(result));
}

void KeepAwake::release()
{
    if (m_assertion)
        IOPMAssertionRelease(m_assertion);
    m_assertion = 0;
}

#else

KeepAwake::KeepAwake(QObject* parent) : QObject(parent) {}
KeepAwake::~KeepAwake() = default;
void KeepAwake::request() { fail(QStringLiteral("unsupported")); }
void KeepAwake::release() {}

#endif

} // namespace cirrus::ui
