#pragma once

#include "core/types.hpp"

#include <QAbstractButton>
#include <QColor>
#include <QString>
#include <QWidget>

class QApplication;
class QVariantAnimation;

namespace lanremote {

struct ThemePalette {
    bool dark{false};
    QColor windowBg;
    QColor sidebarBg;
    QColor cardBg;
    QColor cardHoverBg;
    QColor insetBg;
    QColor border;
    QColor borderStrong;
    QColor textPrimary;
    QColor textSecondary;
    QColor textMuted;
    QColor accent;
    QColor accentHover;
    QColor accentPressed;
    QColor accentSoftBg;
    QColor accentSoftText;
    QColor success;
    QColor successSoftBg;
    QColor successSoftText;
    QColor info;
    QColor infoSoftBg;
    QColor infoSoftText;
    QColor warn;
    QColor warnSoftBg;
    QColor warnSoftText;
    QColor warnBorder;
    QColor danger;
    QColor dangerHover;
    QColor dangerSoftBg;
    QColor dangerSoftText;
};

enum class ThemeMode {
    System,
    Light,
    Dark,
};

bool isSystemDarkMode();
ThemeMode loadSavedThemeMode();
ThemeMode currentThemeMode();
void setThemeMode(QApplication& app, ThemeMode mode);
bool isEffectiveDarkMode();
ThemePalette currentThemePalette();
QString buildAppStylesheet(const ThemePalette& p);
void applyAppTheme(QApplication& app);

enum class StatusTone {
    Success,
    Info,
    Warning,
    Danger,
    Muted,
};

class BrandLogoWidget final : public QWidget {
public:
    explicit BrandLogoWidget(int size = 36, QWidget* parent = nullptr);

protected:
    void paintEvent(QPaintEvent* event) override;
};

class ToggleSwitch final : public QAbstractButton {
public:
    explicit ToggleSwitch(QWidget* parent = nullptr);
    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;
    void checkStateSet() override;
    void nextCheckState() override;

private:
    void animateTo(qreal target);

    qreal offset_{0.0};
    QVariantAnimation* animation_{};
};

class StatusDot final : public QWidget {
public:
    explicit StatusDot(StatusTone tone = StatusTone::Muted, QWidget* parent = nullptr);
    void setTone(StatusTone tone);
    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    StatusTone tone_{StatusTone::Muted};
};

class DeviceAvatar final : public QWidget {
public:
    explicit DeviceAvatar(OsType os = OsType::Unknown, bool online = false, bool wanOnly = false,
                          QWidget* parent = nullptr);
    void setState(OsType os, bool online, bool wanOnly);
    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    OsType os_{OsType::Unknown};
    bool online_{false};
    bool wan_only_{false};
};

} // namespace lanremote
