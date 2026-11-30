#include "scroller.h"

#include "inputcodes.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace {
constexpr int kToolButtons[] = {BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP, BTN_TOOL_TRIPLETAP,
                                BTN_TOOL_QUADTAP, BTN_TOOL_QUINTTAP};
constexpr int kHiresPerNotch = 120;
constexpr double kDefaultMmPerNotch = 5.0;   // the default Speed; touchpad-style travel is 1:1 there

// Cruising: the spot where a finger lands is remembered. Staying within the dead
// zone of it (left or right) does nothing, so small accidental movements never
// start a scroll. Past that it starts at once, at the start speed, and every
// further mm adds kCruiseGain times the speed setting's notches per mm, up to the
// ceiling. The dead zone, start speed and ceiling are all user settings.
constexpr double kCruiseGain = 2.0;

// Inertia: a sliding finger's speed is smoothed over kVelocitySmoothing seconds,
// so a finger that paused before lifting leaves no glide. A glide ends once it
// slows below kMinGlide (hires units per second, a quarter of a notch).
constexpr double kVelocitySmoothing = 0.05;
constexpr double kMinGlide = 30.0;

// Taps: a strip touch that lifts within kTapSeconds without straying more than
// kTapSlopMm from where it landed. A tap never glides. Two taps, the second
// landing within kDoubleTapGap seconds of the first lifting, right-click.
constexpr double kTapSeconds = 0.3;
constexpr double kTapSlopMm = 2.0;
constexpr double kDoubleTapGap = 0.35;
}

Scroller::Scroller(EventSink &touchOut, EventSink &scrollOut, AxisInfo x, AxisInfo y,
                   ScrollOptions options)
    : m_touch(touchOut), m_scroll(scrollOut), m_xInfo(x), m_yInfo(y)
{
    setOptions(options);
}

void Scroller::setOptions(const ScrollOptions &o)
{
    // Without a resolution the best we can do is assume the pad is about 100 mm wide.
    m_xPerMm = m_xInfo.resolution ? m_xInfo.resolution : (m_xInfo.max - m_xInfo.min) / 100.0;
    if (m_xPerMm <= 0)
        m_xPerMm = 1;
    m_strip = m_yInfo.resolution ? o.stripMm * m_yInfo.resolution
                                 : 0.12 * (m_yInfo.max - m_yInfo.min);
    m_notchesPerMm = 1.0 / std::max(0.1, o.mmPerNotch);
    m_hiresPerMm = kHiresPerNotch * m_notchesPerMm;
    m_sign = o.invert ? -1 : 1;
    m_cruise = o.cruise;
    m_deadMm = o.deadMm;
    m_cruiseStart = o.cruiseStart;
    m_cruiseMax = o.cruiseMax;
    m_inertia = o.inertia;
    m_tau = std::max(0.05, o.glideSeconds) / 3.0;
    if (!m_inertia)
        m_glide = m_vel = 0;

    m_yPerMm = m_yInfo.resolution ? m_yInfo.resolution : (m_yInfo.max - m_yInfo.min) / 70.0;
    if (m_yPerMm <= 0)
        m_yPerMm = 1;
    m_smooth = o.smooth;
    m_smoothTau = std::max(0.01, o.smoothSeconds) / 3.0;
    if (!m_smooth)
        flushBacklog();
    m_touchpadStyle = o.touchpadStyle;
    m_rightClick = o.doubleTapRightClick;
    if (!m_rightClick)
        m_tapWaiting = false;
    if (m_synth && !synthAllowed()) {
        endSynth();
        updateButtons();
        if (m_dirty) {
            m_touch.syn();
            m_dirty = false;
        }
    }
}

double Scroller::extentMm(const AxisInfo &a)
{
    return a.resolution ? double(a.max - a.min) / a.resolution : 0.0;
}

void Scroller::send(int type, int code, int value)
{
    m_touch.write(type, code, value);
    m_dirty = true;
}

void Scroller::sendAbs(int slot, int code, int value)
{
    if (m_outSlot != slot) {
        send(EV_ABS, ABS_MT_SLOT, slot);
        m_outSlot = slot;
    }
    send(EV_ABS, code, value);
}

void Scroller::handle(int type, int code, int value)
{
    switch (type) {
    case EV_SYN:
        if (code == SYN_REPORT)
            endFrame();
        else if (code == SYN_DROPPED)
            reset();
        break;
    case EV_ABS:
        onAbs(code, value);
        break;
    case EV_KEY:
        // Touch and tool buttons are recomputed from the slots we forward.
        if (code == BTN_TOUCH || std::find(std::begin(kToolButtons), std::end(kToolButtons), code)
                                     != std::end(kToolButtons))
            return;
        send(EV_KEY, code, value);   // physical clicks
        break;
    case EV_MSC:
        send(EV_MSC, code, value);
        break;
    }
}

void Scroller::onAbs(int code, int value)
{
    if (code == ABS_MT_SLOT) {
        m_cur = value;
        return;
    }
    if (code < ABS_MT_SLOT)
        return;   // ABS_X/ABS_Y mirror the first slot; libinput uses the MT data

    if (code == ABS_MT_TRACKING_ID) {
        if (value == -1) {
            auto it = m_slots.find(m_cur);
            if (it == m_slots.end())
                return;
            // Touchpad-style scrolling leaves coasting to the app, which sees the
            // fingers lift. A tap doesn't coast: its jitter isn't a fling.
            const bool tap = it->second.state == State::Captured && isTap(it->second);
            if (it->second.state == State::Captured && !m_synthUsed && !tap)
                beginGlide();
            Slot s = std::move(it->second);
            m_slots.erase(it);
            if (s.state == State::Captured)
                onStripLift(s, tap);
            if (s.state == State::Pending)
                flush(m_cur, s);   // a quick tap that never left pending still reaches the desktop
            if (s.state != State::Captured)
                sendAbs(m_cur, ABS_MT_TRACKING_ID, -1);
            if (s.state == State::Captured && !hasCaptured()) {
                if (m_synth)
                    endSynth();
                m_synthUsed = m_synthBlocked = m_synthReland = false;
                m_synthCarry = 0;
            }
        } else {
            m_glide = 0;   // any new touch stops a glide, like putting a hand on a spinning wheel
            if (m_synth || m_synthReland) {
                // A real finger is joining; the synthetic ones must not turn it into a
                // three-finger gesture. The rest of this strip touch uses the wheel.
                if (m_synth)
                    endSynth();
                m_synthBlocked = true;
                m_synthReland = false;
            }
            Slot s;
            s.buffer.emplace_back(ABS_MT_TRACKING_ID, value);
            m_slots[m_cur] = std::move(s);
        }
        return;
    }

    auto it = m_slots.find(m_cur);
    if (it == m_slots.end())
        return;
    Slot &s = it->second;
    if (code == ABS_MT_POSITION_X) {
        if (s.state == State::Captured && s.hasX)
            m_dx += value - s.x;
        s.x = value;
        s.hasX = true;
        if (s.state == State::Captured && std::abs(s.x - s.anchorX) > kTapSlopMm * m_xPerMm)
            s.moved = true;
    } else if (code == ABS_MT_POSITION_Y) {
        s.y = value;
        s.hasY = true;
        if (s.state == State::Captured && std::abs(s.y - s.anchorY) > kTapSlopMm * m_yPerMm)
            s.moved = true;
    } else {
        // Pressure, contact size and the like: synthetic fingers copy them, so the
        // compositor's touch detection treats them like the real finger.
        s.extras[code] = value;
        if (s.state == State::Captured && m_synth)
            for (int i = 0; i < 2; ++i)
                sendAbs(m_slotCount - 1 - i, code, value);
    }
    if (s.state == State::Pending)
        s.buffer.emplace_back(code, value);
    else if (s.state == State::Forwarded)
        sendAbs(m_cur, code, value);
}

void Scroller::flush(int slot, Slot &s)
{
    s.state = State::Forwarded;
    for (const auto &[code, value] : s.buffer)
        sendAbs(slot, code, value);
    s.buffer.clear();
}

void Scroller::endFrame()
{
    for (auto &[slot, s] : m_slots) {
        if (s.state != State::Pending || !s.hasX || !s.hasY)
            continue;
        const bool alone = std::none_of(m_slots.begin(), m_slots.end(), [](const auto &t) {
            return t.second.state == State::Forwarded;
        });
        if (alone && s.y - m_yInfo.min <= m_strip) {
            s.state = State::Captured;
            m_vel = 0;
            s.anchorX = s.x;
            s.anchorY = s.y;
            s.downAt = m_now;
            s.moved = false;
            s.buffer.clear();
        } else {
            flush(slot, s);
        }
    }

    // Touchpad-style scrolling: the strip finger's travel moves two synthetic
    // fingers up or down on the touch output, inside the same frame.
    const bool anyForwarded = std::any_of(m_slots.begin(), m_slots.end(), [](const auto &t) {
        return t.second.state == State::Forwarded;
    });
    if (synthAllowed() && !m_synth && anyForwarded) {
        // An ordinary finger landed in the same frame; two more would make a
        // three-finger gesture. This strip touch uses the wheel instead.
        m_synthBlocked = true;
        m_synthReland = false;
    }
    if (synthAllowed()) {
        if (!m_synth) {
            // First frame of the strip touch, or landing again after reaching the
            // pad's edge. The landing frame itself doesn't move.
            m_synthCarry += m_dx / m_xPerMm;
            m_dx = 0;
            m_synthReland = false;
            startSynth();
        } else {
            const double mm = m_dx / m_xPerMm + m_synthCarry;
            m_dx = 0;
            m_synthCarry = 0;
            if (mm != 0)
                moveSynth(mm);
        }
    } else if (m_synth) {
        endSynth();   // cruise was switched on mid-touch, say
    }

    updateButtons();
    if (m_dirty) {
        m_touch.syn();
        m_dirty = false;
    }
    scroll();
}

void Scroller::updateButtons()
{
    const int n = int(std::count_if(m_slots.begin(), m_slots.end(), [](const auto &t) {
        return t.second.state == State::Forwarded;
    })) + (m_synth ? 2 : 0);
    if (n != m_forwarded) {
        m_forwarded = n;
        send(EV_KEY, BTN_TOUCH, n ? 1 : 0);
        for (int i = 0; i < 5; ++i)
            send(EV_KEY, kToolButtons[i], std::min(n, 5) == i + 1 ? 1 : 0);
    }
}

void Scroller::scroll()
{
    // While cruising, the distance from where the finger landed sets the speed;
    // moving the finger doesn't also scroll directly.
    if (!m_dx || m_cruise)
        return;
    const double mm = m_dx / m_xPerMm;
    m_dx = 0;
    const double hires = mm * m_hiresPerMm * m_sign;
    m_tickHires += hires;
    output(hires);
}

void Scroller::output(double hires)
{
    if (m_smooth)
        m_backlog += hires;
    else
        addHires(hires);
}

void Scroller::flushBacklog()
{
    if (m_backlog != 0)
        addHires(m_backlog);
    m_backlog = 0;
}

const Scroller::Slot *Scroller::capturedSlot() const
{
    for (const auto &[slot, s] : m_slots)
        if (s.state == State::Captured)
            return &s;
    return nullptr;
}

bool Scroller::synthAllowed() const
{
    return m_touchpadStyle && !m_cruise && m_slotCount >= 2 && !m_synthBlocked && hasCaptured();
}

void Scroller::startSynth()
{
    // Two fingers side by side in the middle of the pad, in the two highest
    // slots, which real touches reach last (and any new real touch ends this).
    const Slot *captured = capturedSlot();
    const double cx = (m_xInfo.min + m_xInfo.max) / 2.0;
    const double half = std::min(12.0 * m_xPerMm, (m_xInfo.max - m_xInfo.min) / 4.0);
    m_synthY = (m_yInfo.min + m_yInfo.max) / 2.0;
    for (int i = 0; i < 2; ++i) {
        const int slot = m_slotCount - 1 - i;
        sendAbs(slot, ABS_MT_TRACKING_ID, m_synthId);
        m_synthId = m_synthId >= 0xFFFF ? 0x7000 : m_synthId + 1;
        sendAbs(slot, ABS_MT_POSITION_X, int(std::lround(i ? cx + half : cx - half)));
        sendAbs(slot, ABS_MT_POSITION_Y, int(std::lround(m_synthY)));
        if (captured)
            for (const auto &[code, value] : captured->extras)
                sendAbs(slot, code, value);
    }
    m_synth = true;
    m_synthUsed = true;
}

void Scroller::moveSynth(double mm)
{
    // Sliding right scrolls up, which for two fingers means moving them up the
    // pad. The Speed setting scales the travel; it is 1:1 at the default.
    const double gain = kDefaultMmPerNotch * m_notchesPerMm;
    const double range = m_yInfo.max - m_yInfo.min;
    const double lo = m_yInfo.min + 0.15 * range;
    const double hi = m_yInfo.max - 0.15 * range;
    const double y = m_synthY - mm * gain * m_sign * m_yPerMm;
    if (y < lo || y > hi) {
        // Out of room: lift, land again in the middle next frame and carry the
        // movement over. A single jump can't be bigger than half the room.
        const double maxMm = 0.45 * (hi - lo) / (gain * m_yPerMm);
        m_synthCarry += std::clamp(mm, -maxMm, maxMm);
        endSynth();
        m_synthReland = true;
        return;
    }
    m_synthY = y;
    for (int i = 0; i < 2; ++i)
        sendAbs(m_slotCount - 1 - i, ABS_MT_POSITION_Y, int(std::lround(y)));
}

void Scroller::endSynth()
{
    for (int i = 0; i < 2; ++i)
        sendAbs(m_slotCount - 1 - i, ABS_MT_TRACKING_ID, -1);
    m_synth = false;
}

double Scroller::cruiseRate() const
{
    if (!m_cruise)
        return 0;
    // With two fingers in the strip, the one that has slid furthest decides.
    double best = 0;
    for (const auto &[slot, s] : m_slots) {
        if (s.state != State::Captured || !s.hasX)
            continue;
        const double mm = (s.x - s.anchorX) / m_xPerMm;
        const double beyond = std::abs(mm) - m_deadMm;
        if (beyond <= 0)
            continue;
        const double rate = std::min(m_cruiseMax,
                                     m_cruiseStart + beyond * m_notchesPerMm * kCruiseGain);
        if (rate > std::abs(best))
            best = mm < 0 ? -rate : rate;
    }
    return best * m_sign;
}

bool Scroller::hasCaptured() const
{
    return std::any_of(m_slots.begin(), m_slots.end(),
                       [](const auto &t) { return t.second.state == State::Captured; });
}

bool Scroller::needsTick() const
{
    // A strip finger needs the clock even when resting: it measures its speed
    // for the glide and its time down for taps.
    return cruising() || m_glide != 0 || m_backlog != 0 || hasCaptured() || m_tapWaiting;
}

bool Scroller::isTap(const Slot &s) const
{
    return !s.moved && m_now - s.downAt <= kTapSeconds;
}

void Scroller::onStripLift(const Slot &s, bool tap)
{
    if (!m_rightClick)
        return;
    if (!tap || hasCaptured()) {
        m_tapWaiting = false;   // a slide, or two fingers in the strip: not a double tap
        return;
    }
    if (m_tapWaiting && s.downAt - m_tapAt <= kDoubleTapGap) {
        m_tapWaiting = false;
        rightClick();
        return;
    }
    m_tapWaiting = true;
    m_tapAt = m_now;
}

void Scroller::rightClick()
{
    m_scroll.write(EV_KEY, BTN_RIGHT, 1);
    m_scroll.syn();
    m_scroll.write(EV_KEY, BTN_RIGHT, 0);
    m_scroll.syn();
}

void Scroller::beginGlide()
{
    m_glide = 0;
    if (!m_inertia)
        return;
    const double v = m_cruise ? cruiseRate() * kHiresPerNotch : m_vel;
    if (std::abs(v) >= kMinGlide)
        m_glide = v;
    m_vel = 0;
}

void Scroller::stopCoasting()
{
    if (hasCaptured())
        return;
    m_glide = 0;
    m_backlog = 0;
}

void Scroller::tick(double seconds)
{
    if (seconds <= 0)
        return;

    m_now += seconds;
    if (m_tapWaiting && m_now - m_tapAt > kDoubleTapGap)
        m_tapWaiting = false;   // too slow for a double tap

    if (m_glide != 0) {
        output(m_glide * seconds);
        m_glide *= std::exp(-seconds / m_tau);
        if (std::abs(m_glide) < kMinGlide)
            m_glide = 0;
    }

    // Measure how fast a finger is sliding, so lifting it can carry that speed on.
    if (m_inertia && !m_cruise && hasCaptured()) {
        const double blend = 1 - std::exp(-seconds / kVelocitySmoothing);
        m_vel += blend * (m_tickHires / seconds - m_vel);
    }
    m_tickHires = 0;

    const double rate = cruiseRate();
    if (rate != 0)
        output(rate * kHiresPerNotch * seconds);

    // Smooth scrolling: send a share of what is waiting, so movement eases out
    // over the smoothing time instead of arriving all at once.
    if (m_backlog != 0) {
        double take = m_backlog * (1 - std::exp(-seconds / m_smoothTau));
        if (std::abs(m_backlog - take) < 1.0)
            take = m_backlog;
        m_backlog -= take;
        addHires(take);
    }
}

void Scroller::addHires(double hires)
{
    m_hiresAcc += hires;
    // Truncates toward zero and the remainder carries over. The nudge stops
    // rounding error from the smoothing turning 240 into 239.999... and a lost notch.
    const int whole = int(m_hiresAcc + (m_hiresAcc < 0 ? -1e-6 : 1e-6));
    if (!whole)
        return;
    m_hiresAcc -= whole;
    m_scroll.write(EV_REL, REL_WHEEL_HI_RES, whole);
    m_notchAcc += whole;
    const int notches = m_notchAcc / kHiresPerNotch;
    if (notches) {
        m_notchAcc -= notches * kHiresPerNotch;
        m_scroll.write(EV_REL, REL_WHEEL, notches);
    }
    m_scroll.syn();
}

void Scroller::reset()
{
    // The kernel dropped events: release everything we forwarded.
    for (const auto &[slot, s] : m_slots)
        if (s.state == State::Forwarded)
            sendAbs(slot, ABS_MT_TRACKING_ID, -1);
    if (m_synth)
        endSynth();
    m_synthUsed = m_synthBlocked = m_synthReland = false;
    m_synthCarry = 0;
    m_backlog = 0;
    m_tapWaiting = false;
    m_slots.clear();
    m_glide = m_vel = 0;
    m_forwarded = 0;
    send(EV_KEY, BTN_TOUCH, 0);
    for (int btn : kToolButtons)
        send(EV_KEY, btn, 0);
    m_touch.syn();
    m_dirty = false;
}
