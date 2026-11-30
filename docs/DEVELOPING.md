# Developing topscroll

Everything under the hood: how it works, how the code is laid out, how to build it, and how to add a translation. If you just want to use topscroll, the [README](../README.md) is all you need.

## How it works

libinput has no top-edge scrolling, so the daemon grabs the touchpad through evdev and re-emits every touch through a virtual touchpad. A touch that *starts* in the top strip while no other finger is down is swallowed, so the cursor does not move, and its horizontal motion becomes wheel events on a virtual mouse. It works on Wayland and X11 because it sits below the compositor.

**Smooth scrolling** puts the wheel output through a short backlog that the tick clock drains exponentially (`smooth_seconds`), so bursts of movement come out as an even glide. Cruise and the smooth stop go through it too.

**Touchpad-style scrolling** (Linux) skips the wheel: while a strip touch is down, the `Scroller` places two synthetic fingers in the two highest multitouch slots of the virtual touchpad and moves them up or down by the strip finger's travel, so libinput sees an ordinary two-finger scroll and apps get pixel-precise scrolling with their own kinetic coasting. The synthetic fingers copy the real finger's pressure and contact size so touch detection accepts them, land again in the middle when they run out of room, and step aside (handing over to the wheel) when another real finger lands or cruise is on.

```
 touchpad ──► Daemon ──► Scroller ──┬──► virtual touchpad   (every other touch, clicks, gestures)
 (grabbed)      ▲                   └──► virtual wheel      (touches that began in the strip)
                │
 topscroll.conf ┘   settings window ──► topscroll.conf       daemon ──► status.json ──► settings window
```

### On Windows

Windows can't grab a touchpad from user space, so `src/windaemon.cpp` replaces the evdev/uinput half while the `Scroller` stays the same:

- `src/wintouchpad.cpp` reads the Precision Touchpad's HID reports through Raw Input (`RIDEV_INPUTSINK`, so it works whatever window has focus) and parses the contacts from the device's own report descriptor. The daemon turns each frame into evdev multitouch events for the `Scroller`.
- Windows keeps moving the cursor from the real touchpad. While a touch that began in the strip is down, a `WH_MOUSE_LL` hook swallows the cursor movement, plus clicks for a moment after the finger lifts so a tap on the strip doesn't click.
- The "virtual touchpad" is a no-op sink, and the wheel sink sends `MOUSEEVENTF_WHEEL` through `SendInput` (120 per notch, the same unit as `REL_WHEEL_HI_RES`).
- Three threads. The mouse hook has a thread to itself that only pumps messages and decides from a few atomics, because every mouse event on the system waits for it. Raw Input, the `Scroller`, the output clock (a high-resolution waitable timer, about 125 Hz, only while something is moving) and `SendInput` run on an input thread. The Qt main thread only watches the config file and writes the status file. The daemon also opts out of Windows 11's efficiency-mode throttling.
- A glide stops as soon as the user clicks, wheels or moves the mouse (more than 120 ms after the strip finger lifted), so it never keeps scrolling whatever ends up under the cursor.
- The daemon is `topscroll.exe daemon`, started at login from `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`. A named mutex keeps it to one per user. Settings live in `%LOCALAPPDATA%\topscroll\topscroll.conf` and status in `%TEMP%\topscroll\status.json`.

The settings window only edits `topscroll.conf`, and the daemon watches that file. The daemon reports what it is doing in `$XDG_RUNTIME_DIR/topscroll/status.json`, which the window and `topscroll status` read.

| Path | What it does |
|---|---|
| `src/scroller.{h,cpp}` | The routing logic. Writes to an `EventSink`, so tests need no hardware |
| `src/evdev.{h,cpp}` | Reads touchpad capabilities and creates virtual devices through `/dev/uinput` |
| `src/daemon.{h,cpp}` | Finds and grabs the touchpad, follows the config file, publishes status |
| `src/config.*`, `src/status.*` | The settings file and the status file |
| `src/backend.*`, `src/Main.qml` | The settings window |
| `src/theme.*`, `src/translator.*`, `src/i18n/` | Omarchy theme and language, followed live |
| `pkgbuild/` | PKGBUILD, desktop entry, icon, udev rule, user service |
| `tests/` | Qt Test suite |

## Config file

Settings live in `~/.config/topscroll/topscroll.conf` (INI). The window writes it as you change things and the daemon applies changes immediately. Values outside the ranges are clamped.

| Key | Default | Range | Meaning |
|---|---|---|---|
| `enabled` | `true` | | Let go of the touchpad entirely when `false` |
| `strip_mm` | `12` | 4 to 30 | Height of the scroll strip |
| `mm_per_notch` | `5` | 2 to 12 | Finger travel per wheel notch |
| `invert` | `false` | | Right scrolls down |
| `inertia` | `true` | | Keep gliding after the finger lifts |
| `glide_seconds` | `1.0` | 0.2 to 3 | Roughly how long a glide lasts |
| `smooth` | `true` | | Spread scrolling over a moment instead of sending it at once |
| `smooth_seconds` | `0.12` | 0.04 to 0.4 | Smooth scrolling: roughly how long each movement is eased out over |
| `touchpad_style` | `false` | | Linux: scroll as a two-finger swipe on the virtual touchpad instead of wheel events |
| `double_tap_right_click` | `true` | | Two quick taps in the strip (each under 0.3 s, moving under 2 mm, at most 0.35 s apart) right-click |
| `cruise` | `false` | | Hold to keep scrolling |
| `dead_mm` | `1.5` | 0.5 to 8 | Cruise: movement ignored around where the finger landed |
| `cruise_start` | `2.0` | 0.5 to 10 | Cruise: notches per second at the start |
| `cruise_max` | `60` | 10 to 120 | Cruise: top speed in notches per second |

## Building from source

You need `qmake6`, `make`, a C++20 compiler and Qt 6 base and declarative. On Omarchy:

```bash
omarchy-pkg-add base-devel qt6-base qt6-declarative qt6-wayland
```

```bash
git clone https://github.com/BallbeIan/topscroll.git
cd topscroll
bin/build          # qmake6 + make into build/topscroll
bin/test           # Qt Test suite, offscreen, never touches real input devices
bin/screenshot docs/images/settings.png   # regenerate the README screenshot from the real app (QT_SCALE_FACTOR=2 for sharper)
```

### Windows

You need Qt 6 (MSVC 2022 64-bit, with Qt Declarative) and Visual Studio 2022's C++ tools. From a *Developer PowerShell for VS 2022*:

```powershell
mkdir build-win; cd build-win
qmake ..\topscroll.pro; nmake
windeployqt --release --qmldir ..\src release\topscroll.exe
```

`.github/workflows/build.yml` builds and tests on Linux and Windows on every push, and builds the portable zip and the Inno Setup installer (`windows/topscroll.iss`). Pushing a `v*` tag attaches both to a GitHub release. `windows/topscroll.ico` is a raster version of `pkgbuild/topscroll.svg`.

When trying `build/topscroll daemon` by hand, point `XDG_CONFIG_HOME` and `XDG_RUNTIME_DIR` at a throwaway directory so it does not touch your real settings.

## Translations

English, Danish, German, Spanish and French so far. Other languages show English. Translations are small JSON files in [`src/i18n/`](src/i18n) (English text to translation), so adding a language is one file plus a line in `src/resources.qrc`.

## Regenerating the screenshots

The README images come from the real app, not a mock-up:

```bash
bin/build
QT_SCALE_FACTOR=2 bin/screenshot docs/images/settings.png 440x1040
QT_SCALE_FACTOR=2 bin/screenshot docs/images/shortcuts.png 440x700 help
```

It runs offscreen with a throwaway config, so it never touches your settings or your desktop.
