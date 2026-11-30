#include "windaemon.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>

#include <algorithm>
#include <atomic>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "eventsink.h"
#include "inputcodes.h"
#include "scroller.h"
#include "wintouchpad.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// What the input thread tells the main thread to publish.
struct EngineStatus {
    QString state;
    QString device;
    double widthMm = 0;
    double heightMm = 0;
};

namespace {

// Output clock while anything is moving: ~125 Hz, evenly paced by a
// high-resolution waitable timer rather than WM_TIMER, which Windows only
// delivers when the queue is otherwise empty and rounds to 15.6 ms.
constexpr LONG kTickMs = 8;
// No single tick may advance the Scroller further than this, so a stall
// (the machine waking from sleep, say) can't turn into a sudden jump.
constexpr double kMaxTickSeconds = 0.05;

// A tap that started in the strip is a scroll gesture, not a click. Windows
// turns the tap into a click just after the finger lifts, so button presses
// are held back for this long after a strip touch ends.
constexpr ULONGLONG kTapGraceMs = 250;
// After the strip finger lifts, moving the mouse stops the glide (like putting
// a hand on a spinning wheel). Movement this soon after the lift is still the
// touchpad settling, not the user.
constexpr ULONGLONG kMoveStopsGlideAfterMs = 120;

constexpr UINT kMsgConfig = WM_APP + 1;
constexpr UINT kMsgQuit = WM_APP + 2;
constexpr UINT_PTR kTimerRetry = 1;
constexpr UINT_PTR kTimerRescan = 2;

// Tags our own wheel events, for anyone looking (our hook already skips
// everything injected).
constexpr ULONG_PTR kWheelTag = 0x746F7073;   // "tops"

// ---------------------------------------------------------------------------
// State shared with the mouse hook. The hook runs on its own thread for every
// mouse event in the system, so it only ever reads and writes these atomics.

std::atomic<bool> g_captured{false};          // a strip finger is down
std::atomic<bool> g_coasting{false};          // a glide or smoothing is still sending wheel events
std::atomic<bool> g_stopCoasting{false};      // the user took hold of the mouse; stop the glide
std::atomic<ULONGLONG> g_releasedAt{0};       // GetTickCount64() when the last strip touch lifted
unsigned g_swallowedDown = 0;                 // hook thread only: buttons whose press we ate

int buttonOf(WPARAM msg, bool &down)
{
    switch (msg) {
    case WM_LBUTTONDOWN: down = true; return 0;
    case WM_LBUTTONUP: down = false; return 0;
    case WM_RBUTTONDOWN: down = true; return 1;
    case WM_RBUTTONUP: down = false; return 1;
    case WM_MBUTTONDOWN: down = true; return 2;
    case WM_MBUTTONUP: down = false; return 2;
    default: return -1;
    }
}

LRESULT CALLBACK mouseHook(int code, WPARAM wParam, LPARAM lParam)
{
    if (code != HC_ACTION)
        return CallNextHookEx(nullptr, code, wParam, lParam);
    const auto *info = reinterpret_cast<const MSLLHOOKSTRUCT *>(lParam);
    if (info->flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED))
        return CallNextHookEx(nullptr, code, wParam, lParam);

    bool down = false;
    const int button = buttonOf(wParam, down);
    if (button >= 0 && !down && (g_swallowedDown & (1u << button))) {
        g_swallowedDown &= ~(1u << button);   // its press was eaten, so the release is too
        return 1;
    }

    const bool captured = g_captured.load(std::memory_order_relaxed);
    if (wParam == WM_MOUSEMOVE) {
        if (captured)
            return 1;   // the strip finger scrolls; the cursor stays put
        if (g_coasting.load(std::memory_order_relaxed)
            && GetTickCount64() - g_releasedAt.load(std::memory_order_relaxed) > kMoveStopsGlideAfterMs)
            g_stopCoasting.store(true, std::memory_order_relaxed);
    } else if (button >= 0 && down) {
        const bool grace = GetTickCount64() - g_releasedAt.load(std::memory_order_relaxed) < kTapGraceMs;
        if (captured || grace) {
            g_swallowedDown |= 1u << button;
            return 1;
        }
        if (g_coasting.load(std::memory_order_relaxed))
            g_stopCoasting.store(true, std::memory_order_relaxed);
    } else if (wParam == WM_MOUSEWHEEL || wParam == WM_MOUSEHWHEEL) {
        if (g_coasting.load(std::memory_order_relaxed))
            g_stopCoasting.store(true, std::memory_order_relaxed);
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

// A thread that owns the low-level mouse hook and does nothing but pump its
// messages, so Windows never waits on us to deliver mouse input.
class HookThread {
public:
    ~HookThread() { stop(); }

    bool start()
    {
        stop();
        std::promise<bool> ready;
        std::future<bool> installed = ready.get_future();
        m_thread = std::thread([this, ready = std::move(ready)]() mutable {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            MSG msg;
            PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);   // create the queue
            m_threadId = GetCurrentThreadId();
            g_swallowedDown = 0;
            HHOOK hook = SetWindowsHookExW(WH_MOUSE_LL, mouseHook, GetModuleHandleW(nullptr), 0);
            ready.set_value(hook != nullptr);
            if (!hook)
                return;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            UnhookWindowsHookEx(hook);
            g_swallowedDown = 0;
        });
        if (!installed.get()) {
            m_thread.join();
            return false;
        }
        return true;
    }

    void stop()
    {
        if (!m_thread.joinable())
            return;
        PostThreadMessageW(m_threadId, WM_QUIT, 0, 0);
        m_thread.join();
    }

private:
    std::thread m_thread;
    DWORD m_threadId = 0;
};

// Windows still moves the cursor from the real touchpad, so the "virtual
// touchpad" of the Linux version has nothing to do here.
class NullSink : public EventSink {
public:
    void write(int, int, int) override {}
    void syn() override {}
};

// Wheel events through SendInput. WHEEL_DELTA is 120 per notch, the same unit
// as REL_WHEEL_HI_RES, and positive means up on both, so values pass straight
// through. REL_WHEEL (whole notches) would count twice and is ignored.
// BTN_RIGHT (the double-tap right-click) becomes a right button press or
// release. One syn() is at most one SendInput.
class WheelSink : public EventSink {
public:
    void write(int type, int code, int value) override
    {
        if (type == EV_REL && code == REL_WHEEL_HI_RES)
            m_pending += value;
        else if (type == EV_KEY && code == BTN_RIGHT)
            m_buttons.push_back(value ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP);
    }
    void syn() override
    {
        INPUT in[4] = {};
        UINT n = 0;
        if (m_pending) {
            in[n].type = INPUT_MOUSE;
            in[n].mi.dwFlags = MOUSEEVENTF_WHEEL;
            in[n].mi.mouseData = DWORD(m_pending);
            in[n].mi.dwExtraInfo = kWheelTag;
            ++n;
            m_pending = 0;
        }
        for (DWORD flags : m_buttons) {
            if (n == std::size(in))
                break;
            in[n].type = INPUT_MOUSE;
            in[n].mi.dwFlags = flags;
            in[n].mi.dwExtraInfo = kWheelTag;
            ++n;
        }
        m_buttons.clear();
        if (n)
            SendInput(n, in, sizeof(INPUT));
    }

private:
    int m_pending = 0;
    std::vector<DWORD> m_buttons;
};

// Windows 11 quietly puts window-less background processes into "efficiency
// mode", which slows their threads and coarsens their timers. For an input
// tool that is felt as lag, so opt out.
void optOutOfPowerThrottling()
{
#ifdef PROCESS_POWER_THROTTLING_CURRENT_VERSION
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
#ifdef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
    state.ControlMask |= PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
#endif
    state.StateMask = 0;   // i.e. throttle none of the above
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof state);
#endif
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
}

ScrollOptions optionsOf(const Config &c)
{
    return {c.stripMm, c.mmPerNotch, c.invert, c.cruise,
            c.deadMm, c.cruiseStart, c.cruiseMax,
            c.inertia, c.glideSeconds,
            c.smooth, c.smoothSeconds, c.touchpadStyle, c.doubleTapRightClick};
}

}

// ---------------------------------------------------------------------------
// The input thread: Raw Input, the Scroller, the output clock and SendInput.
// Everything below except the constructor, destructor and configure() runs on it.

class InputEngine {
public:
    using Reporter = std::function<void(const EngineStatus &)>;

    explicit InputEngine(Reporter report) : m_report(std::move(report))
    {
        std::promise<HWND> ready;
        std::future<HWND> window = ready.get_future();
        m_thread = std::thread([this, ready = std::move(ready)]() mutable { run(std::move(ready)); });
        m_hwnd = window.get();
        if (!m_hwnd)
            m_thread.join();
    }

    ~InputEngine()
    {
        if (m_thread.joinable()) {
            PostMessageW(m_hwnd, kMsgQuit, 0, 0);
            m_thread.join();
        }
    }

    bool ok() const { return m_hwnd != nullptr; }

    // Any thread. The newest config wins; the input thread applies it.
    void configure(const Config &config)
    {
        {
            std::lock_guard lock(m_mutex);
            m_pending = config;
            m_hasPending = true;
        }
        if (m_hwnd)
            PostMessageW(m_hwnd, kMsgConfig, 0, 0);
    }

private:
    void run(std::promise<HWND> ready)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        QueryPerformanceFrequency(&m_freq);
        m_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                         TIMER_ALL_ACCESS);
        if (!m_timer)   // before Windows 10 1803
            m_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

        // A hidden window to receive Raw Input. It must be a real (never shown)
        // top-level window: RIDEV_INPUTSINK needs a target window.
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = windowProc;
        wc.hInstance = instance;
        wc.lpszClassName = L"topscrollInput";
        RegisterClassExW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"topscroll", WS_OVERLAPPED, 0, 0, 0, 0,
                                    nullptr, nullptr, instance, nullptr);
        if (hwnd)
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        m_window = hwnd;
        ready.set_value(hwnd);
        if (!hwnd) {
            if (m_timer)
                CloseHandle(m_timer);
            return;
        }

        bool running = true;
        while (running) {
            // The timer is checked before the message queue, so a flood of
            // touchpad reports can never starve the output clock.
            const DWORD handles = m_timer ? 1 : 0;
            const DWORD r = MsgWaitForMultipleObjectsEx(handles, &m_timer, INFINITE, QS_ALLINPUT,
                                                        MWMO_INPUTAVAILABLE);
            if (handles && r == WAIT_OBJECT_0)
                onTick();
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    running = false;
                    break;
                }
                DispatchMessageW(&msg);
            }
        }

        release();
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, instance);
        if (m_timer)
            CloseHandle(m_timer);
    }

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        auto *self = reinterpret_cast<InputEngine *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self) {
            switch (msg) {
            case WM_INPUT:
                self->onRawInput(HRAWINPUT(lParam));
                break;   // DefWindowProc still has to clean up after WM_INPUT
            case WM_INPUT_DEVICE_CHANGE:
                self->onDeviceChange();
                break;
            case WM_TIMER:
                KillTimer(hwnd, wParam);
                if (wParam == kTimerRetry || wParam == kTimerRescan)
                    self->scan();
                return 0;
            case kMsgConfig:
                self->applyConfig();
                return 0;
            case kMsgQuit:
                PostQuitMessage(0);
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void applyConfig()
    {
        {
            std::lock_guard lock(m_mutex);
            if (!m_hasPending)
                return;
            m_config = m_pending;
            m_hasPending = false;
        }
        if (!m_config.enabled) {
            KillTimer(m_window, kTimerRetry);
            KillTimer(m_window, kTimerRescan);
            release();
            report("disabled");
            return;
        }
        if (m_scroller) {
            m_scroller->setOptions(optionsOf(m_config));
            afterInput();
            return;
        }
        scan();
    }

    void scan()
    {
        KillTimer(m_window, kTimerRetry);
        KillTimer(m_window, kTimerRescan);
        release();
        if (!m_config.enabled)
            return;

        UINT count = 0;
        GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST));
        std::vector<RAWINPUTDEVICELIST> list(count);
        if (count)
            count = GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST));
        if (count == UINT(-1))
            count = 0;
        for (UINT i = 0; i < count && !m_pad; ++i) {
            if (list[i].dwType == RIM_TYPEHID)
                m_pad = TouchpadParser::open(list[i].hDevice);
        }
        if (!m_pad) {
            // No Precision Touchpad (yet): keep looking, it may be plugged in later.
            report("searching");
            SetTimer(m_window, kTimerRetry, 3000, nullptr);
            return;
        }

        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x0D;
        rid.usUsage = 0x05;
        rid.dwFlags = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
        rid.hwndTarget = m_window;
        if (!RegisterRawInputDevices(&rid, 1, sizeof rid)) {
            m_pad.reset();
            report("uinput");
            SetTimer(m_window, kTimerRetry, 3000, nullptr);
            return;
        }
        m_registered = true;

        if (!m_hook.start()) {
            release();
            report("uinput");
            SetTimer(m_window, kTimerRetry, 3000, nullptr);
            return;
        }

        m_scroller = std::make_unique<Scroller>(m_touchOut, m_wheelOut, m_pad->x(), m_pad->y(),
                                                optionsOf(m_config));
        report("active");
    }

    void release()
    {
        stopClock();
        m_hook.stop();
        g_captured = false;
        g_coasting = false;
        g_stopCoasting = false;
        if (m_registered) {
            RAWINPUTDEVICE rid{};
            rid.usUsagePage = 0x0D;
            rid.usUsage = 0x05;
            rid.dwFlags = RIDEV_REMOVE;
            rid.hwndTarget = nullptr;
            RegisterRawInputDevices(&rid, 1, sizeof rid);
            m_registered = false;
        }
        m_scroller.reset();
        m_pad.reset();
        m_tracks.clear();
        m_wasCaptured = false;
    }

    void onDeviceChange()
    {
        // A device came or went. If ours vanished, look again shortly.
        if (!m_config.enabled || !m_pad)
            return;
        RID_DEVICE_INFO info{};
        info.cbSize = sizeof info;
        UINT size = sizeof info;
        if (GetRawInputDeviceInfoW(HANDLE(m_pad->device()), RIDI_DEVICEINFO, &info, &size) != UINT(-1))
            return;   // still here
        SetTimer(m_window, kTimerRescan, 500, nullptr);
    }

    void onRawInput(HRAWINPUT handle)
    {
        if (!m_scroller || !m_pad)
            return;
        UINT size = 0;
        GetRawInputData(handle, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER));
        if (!size)
            return;
        if (m_raw.size() < size)
            m_raw.resize(size);
        if (GetRawInputData(handle, RID_INPUT, m_raw.data(), &size, sizeof(RAWINPUTHEADER)) == UINT(-1))
            return;
        const auto *raw = reinterpret_cast<const RAWINPUT *>(m_raw.data());
        if (raw->header.dwType != RIM_TYPEHID || raw->header.hDevice != HANDLE(m_pad->device()))
            return;

        const DWORD reportSize = raw->data.hid.dwSizeHid;
        bool any = false;
        for (DWORD i = 0; i < raw->data.hid.dwCount; ++i) {
            if (m_pad->feed(raw->data.hid.bRawData + i * reportSize, reportSize, m_frame)) {
                handleFrame(m_frame);
                any = true;
            }
        }
        if (any)
            afterInput();
    }

    void handleFrame(const std::vector<TouchContact> &contacts)
    {
        // Translate the frame into the evdev multitouch protocol the Scroller speaks.
        m_down.clear();
        for (const TouchContact &c : contacts) {
            if (!c.tip || std::find(m_down.begin(), m_down.end(), c.id) != m_down.end())
                continue;
            m_down.push_back(c.id);
            auto it = m_tracks.find(c.id);
            if (it == m_tracks.end()) {
                int slot = 0;
                while (std::any_of(m_tracks.begin(), m_tracks.end(),
                                   [slot](const auto &t) { return t.second.slot == slot; }))
                    ++slot;
                m_tracks[c.id] = {slot, c.x, c.y};
                m_scroller->handle(EV_ABS, ABS_MT_SLOT, slot);
                m_scroller->handle(EV_ABS, ABS_MT_TRACKING_ID, m_nextTrackingId++);
                m_scroller->handle(EV_ABS, ABS_MT_POSITION_X, c.x);
                m_scroller->handle(EV_ABS, ABS_MT_POSITION_Y, c.y);
                if (m_nextTrackingId > 0xFFFF)
                    m_nextTrackingId = 1;
            } else {
                Track &t = it->second;
                if (c.x != t.x || c.y != t.y)
                    m_scroller->handle(EV_ABS, ABS_MT_SLOT, t.slot);
                if (c.x != t.x)
                    m_scroller->handle(EV_ABS, ABS_MT_POSITION_X, c.x);
                if (c.y != t.y)
                    m_scroller->handle(EV_ABS, ABS_MT_POSITION_Y, c.y);
                t.x = c.x;
                t.y = c.y;
            }
        }
        for (auto it = m_tracks.begin(); it != m_tracks.end();) {
            if (std::find(m_down.begin(), m_down.end(), it->first) != m_down.end()) {
                ++it;
                continue;
            }
            m_scroller->handle(EV_ABS, ABS_MT_SLOT, it->second.slot);
            m_scroller->handle(EV_ABS, ABS_MT_TRACKING_ID, -1);
            it = m_tracks.erase(it);
        }
        m_scroller->handle(EV_SYN, SYN_REPORT, 0);

        // Tell the hook at once, so it starts or stops swallowing the cursor
        // within the same report.
        const bool captured = m_scroller->hasCaptured();
        if (captured != m_wasCaptured) {
            if (captured)
                g_stopCoasting = false;   // a stale "user moved" from before this touch
            else
                g_releasedAt = GetTickCount64();
            g_captured = captured;
            m_wasCaptured = captured;
        }
    }

    // After input or a config change: run the output clock only while needed.
    void afterInput()
    {
        if (!m_scroller) {
            stopClock();
            g_coasting = false;
            return;
        }
        g_coasting = m_scroller->coasting();
        if (m_scroller->needsTick())
            startClock();
        else
            stopClock();
    }

    void startClock()
    {
        if (m_ticking || !m_timer)
            return;
        QueryPerformanceCounter(&m_last);
        LARGE_INTEGER due;
        due.QuadPart = -LONGLONG(kTickMs) * 10000;   // relative, in 100 ns units
        SetWaitableTimer(m_timer, &due, kTickMs, nullptr, nullptr, FALSE);
        m_ticking = true;
    }

    void stopClock()
    {
        if (!m_ticking)
            return;
        CancelWaitableTimer(m_timer);
        m_ticking = false;
    }

    void onTick()
    {
        if (!m_ticking || !m_scroller)
            return;   // a signal left over from before the clock stopped
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const double seconds = double(now.QuadPart - m_last.QuadPart) / double(m_freq.QuadPart);
        m_last = now;
        if (g_stopCoasting.exchange(false))
            m_scroller->stopCoasting();
        m_scroller->tick(std::min(kMaxTickSeconds, seconds));
        afterInput();
    }

    void report(const char *state)
    {
        EngineStatus s;
        s.state = QString::fromLatin1(state);
        if (s.state == QLatin1String("active") && m_pad) {
            s.device = m_pad->name();
            s.widthMm = Scroller::extentMm(m_pad->x());
            s.heightMm = Scroller::extentMm(m_pad->y());
        }
        if (m_report)
            m_report(s);
    }

    Reporter m_report;
    std::thread m_thread;
    HWND m_hwnd = nullptr;     // read by other threads, set once before the thread runs freely
    HWND m_window = nullptr;   // the same window, as seen by the input thread

    std::mutex m_mutex;
    Config m_pending;
    bool m_hasPending = false;
    Config m_config;

    HANDLE m_timer = nullptr;
    bool m_ticking = false;
    LARGE_INTEGER m_freq{};
    LARGE_INTEGER m_last{};

    HookThread m_hook;
    bool m_registered = false;
    std::unique_ptr<TouchpadParser> m_pad;
    NullSink m_touchOut;
    WheelSink m_wheelOut;
    std::unique_ptr<Scroller> m_scroller;   // after the sinks it writes to, so it goes first

    // Windows contact ids mapped to the evdev slots the Scroller sees.
    struct Track { int slot; int x; int y; };
    std::map<int, Track> m_tracks;
    int m_nextTrackingId = 1;
    bool m_wasCaptured = false;

    // Reused on every report, so steady-state input doesn't allocate.
    std::vector<BYTE> m_raw;
    std::vector<TouchContact> m_frame;
    std::vector<int> m_down;
};

// ---------------------------------------------------------------------------

Daemon::Daemon(QString configPath, QString statusPath, QObject *parent)
    : QObject(parent), m_configPath(std::move(configPath)), m_statusPath(std::move(statusPath))
{
    optOutOfPowerThrottling();

    m_reload.setSingleShot(true);
    m_reload.setInterval(100);
    connect(&m_reload, &QTimer::timeout, this, &Daemon::applyConfig);
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, &m_reload, qOverload<>(&QTimer::start));
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, &m_reload, qOverload<>(&QTimer::start));

    m_status.pid = QCoreApplication::applicationPid();
    m_status.startedMs = QDateTime::currentMSecsSinceEpoch();
    m_status.exe = QCoreApplication::applicationFilePath();

    // Status comes from the input thread; hop to this thread to write it. If
    // this object is gone by then, Qt drops the call.
    m_engine = std::make_unique<InputEngine>([this](const EngineStatus &s) {
        QMetaObject::invokeMethod(this, [this, s] { publish(s); }, Qt::QueuedConnection);
    });
}

Daemon::~Daemon()
{
    m_engine.reset();   // joins the input and hook threads
    QFile::remove(m_statusPath);
}

void Daemon::start()
{
    QDir().mkpath(QFileInfo(m_configPath).absolutePath());
    if (!m_engine->ok()) {
        publish({QStringLiteral("uinput"), {}, 0, 0});
        return;
    }
    applyConfig();
}

void Daemon::armWatcher()
{
    const QStringList old = m_watcher.files() + m_watcher.directories();
    if (!old.isEmpty())
        m_watcher.removePaths(old);
    QStringList paths{QFileInfo(m_configPath).absolutePath()};
    if (QFileInfo::exists(m_configPath))
        paths << m_configPath;
    m_watcher.addPaths(paths);
}

void Daemon::applyConfig()
{
    armWatcher();
    m_engine->configure(Config::load(m_configPath));
}

void Daemon::publish(const EngineStatus &e)
{
    Status s = m_status;
    s.state = e.state;
    s.device = e.device;
    s.widthMm = e.widthMm;
    s.heightMm = e.heightMm;
    if (s == m_status && QFileInfo::exists(m_statusPath))
        return;
    m_status = s;
    m_status.save(m_statusPath);
}
