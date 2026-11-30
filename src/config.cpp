#include "config.h"

#include <QDir>
#include <QFileInfo>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>

#include <algorithm>

QString Config::defaultPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
           + "/topscroll/topscroll.conf";
}

void Config::clamp()
{
    stripMm = std::clamp(stripMm, kMinStripMm, kMaxStripMm);
    mmPerNotch = std::clamp(mmPerNotch, kMinMmPerNotch, kMaxMmPerNotch);
    deadMm = std::clamp(deadMm, kMinDeadMm, kMaxDeadMm);
    cruiseStart = std::clamp(cruiseStart, kMinCruiseStart, kMaxCruiseStart);
    cruiseMax = std::clamp(cruiseMax, kMinCruiseMax, kMaxCruiseMax);
    glideSeconds = std::clamp(glideSeconds, kMinGlideSeconds, kMaxGlideSeconds);
    smoothSeconds = std::clamp(smoothSeconds, kMinSmoothSeconds, kMaxSmoothSeconds);
}

Config Config::load(const QString &path)
{
    Config c;
    if (QFileInfo::exists(path)) {
        QSettings s(path, QSettings::IniFormat);
        c.enabled = s.value("enabled", c.enabled).toBool();
        c.stripMm = s.value("strip_mm", c.stripMm).toDouble();
        c.mmPerNotch = s.value("mm_per_notch", c.mmPerNotch).toDouble();
        c.invert = s.value("invert", c.invert).toBool();
        c.cruise = s.value("cruise", c.cruise).toBool();
        c.deadMm = s.value("dead_mm", c.deadMm).toDouble();
        c.cruiseStart = s.value("cruise_start", c.cruiseStart).toDouble();
        c.cruiseMax = s.value("cruise_max", c.cruiseMax).toDouble();
        c.inertia = s.value("inertia", c.inertia).toBool();
        c.glideSeconds = s.value("glide_seconds", c.glideSeconds).toDouble();
        c.smooth = s.value("smooth", c.smooth).toBool();
        c.smoothSeconds = s.value("smooth_seconds", c.smoothSeconds).toDouble();
        c.touchpadStyle = s.value("touchpad_style", c.touchpadStyle).toBool();
        c.doubleTapRightClick = s.value("double_tap_right_click", c.doubleTapRightClick).toBool();
    }
    c.clamp();
    return c;
}

bool Config::save(const QString &path) const
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    // Written beside the target and renamed, so the daemon never reads a half-written file.
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text))
        return false;
    const QString text = QStringLiteral("[General]\nenabled=%1\nstrip_mm=%2\nmm_per_notch=%3\ninvert=%4\ncruise=%5\ndead_mm=%6\ncruise_start=%7\ncruise_max=%8\ninertia=%9\nglide_seconds=%10\n")
                             .arg(enabled ? "true" : "false")
                             .arg(stripMm, 0, 'f', 1)
                             .arg(mmPerNotch, 0, 'f', 1)
                             .arg(invert ? "true" : "false")
                             .arg(cruise ? "true" : "false")
                             .arg(deadMm, 0, 'f', 1)
                             .arg(cruiseStart, 0, 'f', 1)
                             .arg(cruiseMax, 0, 'f', 0)
                             .arg(inertia ? "true" : "false")
                             .arg(glideSeconds, 0, 'f', 1);
    const QString more = QStringLiteral("smooth=%1\nsmooth_seconds=%2\ntouchpad_style=%3\ndouble_tap_right_click=%4\n")
                             .arg(smooth ? "true" : "false")
                             .arg(smoothSeconds, 0, 'f', 2)
                             .arg(touchpadStyle ? "true" : "false")
                             .arg(doubleTapRightClick ? "true" : "false");
    f.write((text + more).toUtf8());
    return f.commit();
}
