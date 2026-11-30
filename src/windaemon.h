#pragma once

#include <QFileSystemWatcher>
#include <QObject>
#include <QString>
#include <QTimer>

#include <memory>

#include "config.h"
#include "status.h"

class InputEngine;
struct EngineStatus;

// The Windows half of topscroll's background service. Windows has no way to
// grab a touchpad and republish it from user space, so the approach differs
// from Linux while the Scroller logic stays the same:
//
//  * The Precision Touchpad's contacts are read through Raw Input (they arrive
//    even when another window has focus) and translated into evdev-style
//    multitouch events for the Scroller.
//  * Windows keeps driving the cursor from the real touchpad. While a finger
//    that started in the strip is down, a low-level mouse hook swallows the
//    cursor movement and clicks it produces, so only the scroll happens.
//  * Wheel events are injected with SendInput, in the same 1/120-notch units
//    the Scroller already uses.
//
// Threads. Every mouse event on the whole system waits for a low-level hook to
// return, so the hook must never sit behind other work. It runs on its own
// thread, does nothing else, and decides from a few atomics. The touchpad, the
// Scroller, the output clock and SendInput live on a second, input thread with a
// high-resolution waitable timer, so scrolling is evenly paced and never stalls
// behind Qt. The Qt main thread only watches the config file and writes status.
class Daemon : public QObject {
    Q_OBJECT
public:
    Daemon(QString configPath, QString statusPath, QObject *parent = nullptr);
    ~Daemon() override;

    void start();

private:
    void applyConfig();
    void armWatcher();
    void publish(const EngineStatus &status);

    QString m_configPath;
    QString m_statusPath;
    Status m_status;

    QFileSystemWatcher m_watcher;
    QTimer m_reload;
    std::unique_ptr<InputEngine> m_engine;
};
