#include "ui/ui_theme.hpp"

#include <algorithm>

#include <QApplication>
#include <QEasingCurve>
#include <QFont>
#include <QFontDatabase>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QSettings>
#include <QVariantAnimation>

namespace lanremote {
namespace {

QString hex(const QColor& c) { return c.name(QColor::HexRgb); }

ThemeMode gThemeMode = ThemeMode::System;
bool gThemeModeLoaded = false;

QString themeModeToString(ThemeMode mode) {
    switch (mode) {
    case ThemeMode::Light: return QStringLiteral("light");
    case ThemeMode::Dark:  return QStringLiteral("dark");
    case ThemeMode::System: return QStringLiteral("system");
    }
    return QStringLiteral("system");
}

ThemeMode parseThemeMode(const QString& value) {
    if (value == QStringLiteral("light")) return ThemeMode::Light;
    if (value == QStringLiteral("dark"))  return ThemeMode::Dark;
    return ThemeMode::System;
}

} // namespace

bool isSystemDarkMode() {
    if (!qApp) return false;
    return qApp->palette().color(QPalette::Window).lightness() < 128;
}

ThemeMode loadSavedThemeMode() {
    if (!gThemeModeLoaded) {
        QSettings settings(QStringLiteral("LanRemote"), QStringLiteral("LanRemote"));
        gThemeMode = parseThemeMode(settings.value(QStringLiteral("ui/theme_mode"), QStringLiteral("system")).toString());
        gThemeModeLoaded = true;
    }
    return gThemeMode;
}

ThemeMode currentThemeMode() {
    return loadSavedThemeMode();
}

bool isEffectiveDarkMode() {
    switch (loadSavedThemeMode()) {
    case ThemeMode::Light: return false;
    case ThemeMode::Dark:  return true;
    case ThemeMode::System: return isSystemDarkMode();
    }
    return isSystemDarkMode();
}

void setThemeMode(QApplication& app, ThemeMode mode) {
    gThemeMode = mode;
    gThemeModeLoaded = true;
    QSettings settings(QStringLiteral("LanRemote"), QStringLiteral("LanRemote"));
    settings.setValue(QStringLiteral("ui/theme_mode"), themeModeToString(mode));
    applyAppTheme(app);
}

ThemePalette currentThemePalette() {
    const bool dark = isEffectiveDarkMode();
    ThemePalette p;
    p.dark = dark;
    if (!dark) {
        p.windowBg       = QColor(QStringLiteral("#F3F6FA"));
        p.sidebarBg      = QColor(QStringLiteral("#FFFFFF"));
        p.cardBg         = QColor(QStringLiteral("#FFFFFF"));
        p.cardHoverBg    = QColor(QStringLiteral("#F8FBFF"));
        p.insetBg        = QColor(QStringLiteral("#F1F5F9"));
        p.border         = QColor(QStringLiteral("#E2E8F0"));
        p.borderStrong   = QColor(QStringLiteral("#CBD5E1"));
        p.textPrimary    = QColor(QStringLiteral("#0F172A"));
        p.textSecondary  = QColor(QStringLiteral("#475569"));
        p.textMuted      = QColor(QStringLiteral("#64748B"));
        p.accent         = QColor(QStringLiteral("#0D9488"));
        p.accentHover    = QColor(QStringLiteral("#0F766E"));
        p.accentPressed  = QColor(QStringLiteral("#115E59"));
        p.accentSoftBg   = QColor(QStringLiteral("#CCFBF1"));
        p.accentSoftText = QColor(QStringLiteral("#0F766E"));
        p.success        = QColor(QStringLiteral("#10B981"));
        p.successSoftBg  = QColor(QStringLiteral("#DCFCE7"));
        p.successSoftText= QColor(QStringLiteral("#15803D"));
        p.info           = QColor(QStringLiteral("#0284C7"));
        p.infoSoftBg     = QColor(QStringLiteral("#E0F2FE"));
        p.infoSoftText   = QColor(QStringLiteral("#0369A1"));
        p.warn           = QColor(QStringLiteral("#D97706"));
        p.warnSoftBg     = QColor(QStringLiteral("#FFFBEB"));
        p.warnSoftText   = QColor(QStringLiteral("#92400E"));
        p.warnBorder     = QColor(QStringLiteral("#FDE68A"));
        p.danger         = QColor(QStringLiteral("#E11D48"));
        p.dangerHover    = QColor(QStringLiteral("#BE123C"));
        p.dangerSoftBg   = QColor(QStringLiteral("#FFE4E6"));
        p.dangerSoftText = QColor(QStringLiteral("#BE123C"));
    } else {
        p.windowBg       = QColor(QStringLiteral("#0B1220"));
        p.sidebarBg      = QColor(QStringLiteral("#111A2C"));
        p.cardBg         = QColor(QStringLiteral("#162136"));
        p.cardHoverBg    = QColor(QStringLiteral("#1C2A44"));
        p.insetBg        = QColor(QStringLiteral("#0E1728"));
        p.border         = QColor(QStringLiteral("#24334D"));
        p.borderStrong   = QColor(QStringLiteral("#334766"));
        p.textPrimary    = QColor(QStringLiteral("#F1F5F9"));
        p.textSecondary  = QColor(QStringLiteral("#CBD5E1"));
        p.textMuted      = QColor(QStringLiteral("#8FA3BF"));
        p.accent         = QColor(QStringLiteral("#14B8A6"));
        p.accentHover    = QColor(QStringLiteral("#2DD4BF"));
        p.accentPressed  = QColor(QStringLiteral("#0D9488"));
        p.accentSoftBg   = QColor(QStringLiteral("#12393A"));
        p.accentSoftText = QColor(QStringLiteral("#5EEAD4"));
        p.success        = QColor(QStringLiteral("#34D399"));
        p.successSoftBg  = QColor(QStringLiteral("#0E3829"));
        p.successSoftText= QColor(QStringLiteral("#6EE7B7"));
        p.info           = QColor(QStringLiteral("#38BDF8"));
        p.infoSoftBg     = QColor(QStringLiteral("#0E304A"));
        p.infoSoftText   = QColor(QStringLiteral("#7DD3FC"));
        p.warn           = QColor(QStringLiteral("#FBBF24"));
        p.warnSoftBg     = QColor(QStringLiteral("#36260A"));
        p.warnSoftText   = QColor(QStringLiteral("#FDE68A"));
        p.warnBorder     = QColor(QStringLiteral("#6B4A10"));
        p.danger         = QColor(QStringLiteral("#F43F5E"));
        p.dangerHover    = QColor(QStringLiteral("#FB7185"));
        p.dangerSoftBg   = QColor(QStringLiteral("#421422"));
        p.dangerSoftText = QColor(QStringLiteral("#FDA4AF"));
    }
    return p;
}

QString buildAppStylesheet(const ThemePalette& p) {
    const QString primaryBtnText = p.dark ? QStringLiteral("#06201E") : QStringLiteral("#FFFFFF");
    const QString dangerBtnText  = QStringLiteral("#FFFFFF");
    const QString monoFamily = QFontDatabase::systemFont(QFontDatabase::FixedFont).family();

    return QStringLiteral(R"(
QMainWindow, QDialog {
    background-color: %1;
    color: %2;
}
QWidget {
    color: %2;
    font-size: 13px;
}

/* Sidebar & Cards */
QFrame#sidebarPanel {
    background-color: %3;
    border-right: 1px solid %4;
}
QFrame#infoCard, QFrame#heroCard {
    background-color: %5;
    border: 1px solid %4;
    border-radius: 12px;
}
QFrame#sidebarCard {
    background-color: %6;
    border: 1px solid %4;
    border-radius: 12px;
}
QFrame#pinDisplayBox {
    background-color: %5;
    border: 1px solid %4;
    border-radius: 10px;
}
QFrame#deviceCard {
    background-color: %5;
    border: 1px solid %4;
    border-radius: 12px;
}
QFrame#deviceCard:hover {
    background-color: %7;
    border-color: %8;
}
QFrame#emptyStateCard {
    background-color: %5;
    border: 1px dashed %9;
    border-radius: 14px;
}
QFrame#bannerWarn {
    background-color: %10;
    border: 1px solid %11;
    border-radius: 10px;
}
QFrame#bannerWarn QLabel {
    color: %12;
}
QFrame#segmentedBox {
    background-color: %6;
    border: 1px solid %4;
    border-radius: 8px;
}

/* Typography roles */
QLabel[textRole="title"] {
    font-size: 16px;
    font-weight: 700;
    color: %2;
}
QLabel[textRole="section"] {
    font-size: 12px;
    font-weight: 700;
    color: %13;
}
QLabel[textRole="cardTitle"] {
    font-size: 14px;
    font-weight: 600;
    color: %2;
}
QLabel[textRole="secondary"] {
    font-size: 12px;
    color: %14;
}
QLabel[textRole="muted"] {
    font-size: 12px;
    color: %13;
}
QLabel[textRole="monoValue"] {
    font-family: "%28", monospace;
    font-size: 12px;
    font-weight: 600;
    color: %2;
}
QLabel[textRole="pinDigits"] {
    font-family: "%28", monospace;
    font-size: 22px;
    font-weight: 700;
    color: %2;
    letter-spacing: 1px;
}

/* Badges / Pills */
QLabel[badge="version"] {
    background-color: %6;
    color: %13;
    border: 1px solid %4;
    border-radius: 6px;
    padding: 2px 7px;
    font-size: 11px;
    font-weight: 600;
}
QLabel[badge="online"] {
    background-color: %15;
    color: %16;
    border-radius: 6px;
    padding: 2px 7px;
    font-size: 11px;
    font-weight: 600;
}
QLabel[badge="lan"] {
    background-color: %15;
    color: %16;
    border-radius: 6px;
    padding: 2px 7px;
    font-size: 11px;
    font-weight: 600;
}
QLabel[badge="wan"] {
    background-color: %17;
    color: %18;
    border-radius: 6px;
    padding: 2px 7px;
    font-size: 11px;
    font-weight: 600;
}
QLabel[badge="dual"] {
    background-color: %19;
    color: %20;
    border-radius: 6px;
    padding: 2px 7px;
    font-size: 11px;
    font-weight: 600;
}
QLabel[badge="trusted"] {
    background-color: %19;
    color: %20;
    border-radius: 6px;
    padding: 2px 7px;
    font-size: 11px;
    font-weight: 600;
}
QLabel[badge="pinned"] {
    color: %21;
    font-size: 13px;
    font-weight: 700;
}

/* Buttons */
QPushButton {
    background-color: %5;
    color: %2;
    border: 1px solid %9;
    border-radius: 8px;
    padding: 6px 12px;
    font-weight: 500;
}
QPushButton:hover {
    background-color: %6;
    border-color: %8;
}
QPushButton:pressed {
    background-color: %4;
}
QPushButton:disabled {
    color: %13;
    border-color: %4;
    background-color: %6;
}

QPushButton[buttonRole="primary"] {
    background-color: %8;
    color: %22;
    border: 1px solid %8;
    border-radius: 8px;
    padding: 7px 16px;
    font-weight: 600;
}
QPushButton[buttonRole="primary"]:hover {
    background-color: %23;
    border-color: %23;
}
QPushButton[buttonRole="primary"]:pressed {
    background-color: %24;
    border-color: %24;
}
QPushButton[buttonRole="primary"]:disabled {
    background-color: %4;
    border-color: %4;
    color: %13;
}

QPushButton[buttonRole="danger"] {
    background-color: %25;
    color: %26;
    border: 1px solid %25;
    border-radius: 8px;
    padding: 7px 14px;
    font-weight: 600;
}
QPushButton[buttonRole="danger"]:hover {
    background-color: %27;
    border-color: %27;
}

QPushButton[buttonRole="ghost"] {
    background-color: transparent;
    color: %14;
    border: 1px solid transparent;
    border-radius: 7px;
    padding: 4px 8px;
    font-weight: 500;
}
QPushButton[buttonRole="ghost"]:hover {
    background-color: %6;
    color: %2;
    border-color: %4;
}
QPushButton[buttonRole="ghost"]:pressed {
    background-color: %4;
}

QPushButton[buttonRole="soft"] {
    background-color: %19;
    color: %20;
    border: 1px solid transparent;
    border-radius: 8px;
    padding: 6px 12px;
    font-weight: 600;
}
QPushButton[buttonRole="soft"]:hover {
    border-color: %8;
}
QPushButton[buttonRole="soft"]:disabled {
    background-color: %6;
    color: %13;
}

QPushButton[buttonRole="segment"] {
    background-color: transparent;
    color: %14;
    border: none;
    border-radius: 6px;
    padding: 5px 10px;
    font-size: 12px;
    font-weight: 500;
}
QPushButton[buttonRole="segment"]:hover {
    color: %2;
}
QPushButton[buttonRole="segment"][active="true"] {
    background-color: %5;
    color: %2;
    font-weight: 600;
    border: 1px solid %4;
}

QPushButton[buttonRole="tab"] {
    background-color: transparent;
    color: %14;
    border: 1px solid transparent;
    border-radius: 8px;
    padding: 6px 12px;
    font-size: 13px;
    font-weight: 500;
}
QPushButton[buttonRole="tab"]:hover {
    background-color: %6;
    color: %2;
}
QPushButton[buttonRole="tab"][active="true"] {
    background-color: %19;
    color: %20;
    border: 1px solid %8;
    font-weight: 600;
}

/* Inputs */
QLineEdit, QSpinBox, QComboBox {
    background-color: %5;
    color: %2;
    border: 1px solid %9;
    border-radius: 8px;
    padding: 7px 10px;
    selection-background-color: %8;
    selection-color: %22;
}
QLineEdit:focus, QSpinBox:focus, QComboBox:focus {
    border: 1.5px solid %8;
}
QLineEdit:disabled, QSpinBox:disabled, QComboBox:disabled {
    background-color: %6;
    color: %13;
}
QComboBox::drop-down {
    border: none;
    width: 22px;
}
QComboBox QAbstractItemView {
    background-color: %5;
    color: %2;
    border: 1px solid %9;
    selection-background-color: %19;
    selection-color: %20;
}
QCheckBox {
    color: %2;
    spacing: 7px;
}
QMessageBox {
    background-color: %1;
}

/* Menus */
QMenu {
    background-color: %5;
    color: %2;
    border: 1px solid %9;
    border-radius: 10px;
    padding: 5px;
}
QMenu::item {
    padding: 6px 14px;
    border-radius: 6px;
}
QMenu::item:selected {
    background-color: %19;
    color: %20;
}
QMenu::separator {
    height: 1px;
    background: %4;
    margin: 4px 8px;
}

/* ScrollArea & ScrollBars */
QScrollArea, QScrollArea > QWidget > QWidget {
    background: transparent;
    border: none;
}
QScrollBar:vertical {
    background: transparent;
    width: 8px;
    margin: 2px;
}
QScrollBar::handle:vertical {
    background: %9;
    border-radius: 4px;
    min-height: 28px;
}
QScrollBar::handle:vertical:hover {
    background: %13;
}
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical,
QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical {
    background: none;
    height: 0px;
}

/* Toolbar & StatusBar */
QToolBar {
    background-color: %3;
    border-bottom: 1px solid %4;
    spacing: 6px;
    padding: 5px 10px;
}
QToolBar QToolButton {
    background-color: transparent;
    color: %2;
    border: 1px solid transparent;
    border-radius: 7px;
    padding: 5px 9px;
    font-weight: 500;
}
QToolBar QToolButton:hover {
    background-color: %6;
    border-color: %4;
}
QToolBar QToolButton:checked {
    background-color: %19;
    color: %20;
    border-color: %8;
}
QToolBar QToolButton:disabled {
    background-color: transparent;
    color: %13;
    border-color: transparent;
}
QToolBarExtension, QToolBar QToolButton#qt_toolbar_ext_button {
    padding: 0px;
    margin: 0px;
    border: none;
    border-radius: 6px;
}
QToolBarExtension:hover, QToolBarExtension:pressed, QToolBarExtension:checked,
QToolBar QToolButton#qt_toolbar_ext_button:hover,
QToolBar QToolButton#qt_toolbar_ext_button:pressed,
QToolBar QToolButton#qt_toolbar_ext_button:checked {
    background-color: %6;
    border: none;
}
QToolBar::separator {
    background-color: %4;
    width: 1px;
    margin: 5px 4px;
}
QStatusBar {
    background-color: %3;
    border-top: 1px solid %4;
    color: %14;
    font-size: 12px;
    padding: 0px 10px;
}
QStatusBar::item {
    border: none;
}

/* Tables & Progress */
QTableWidget {
    background-color: %5;
    alternate-background-color: %6;
    border: 1px solid %4;
    border-radius: 10px;
    gridline-color: %4;
    selection-background-color: %19;
    selection-color: %20;
}
QHeaderView::section {
    background-color: %6;
    color: %14;
    border: none;
    border-bottom: 1px solid %4;
    padding: 7px 10px;
    font-weight: 600;
    font-size: 12px;
}
QProgressBar {
    background-color: %6;
    border: 1px solid %4;
    border-radius: 5px;
    text-align: center;
    height: 12px;
    font-size: 10px;
}
QProgressBar::chunk {
    background-color: %8;
    border-radius: 4px;
}
)")
        .arg(hex(p.windowBg))         // %1
        .arg(hex(p.textPrimary))      // %2
        .arg(hex(p.sidebarBg))        // %3
        .arg(hex(p.border))           // %4
        .arg(hex(p.cardBg))           // %5
        .arg(hex(p.insetBg))          // %6
        .arg(hex(p.cardHoverBg))      // %7
        .arg(hex(p.accent))           // %8
        .arg(hex(p.borderStrong))     // %9
        .arg(hex(p.warnSoftBg))       // %10
        .arg(hex(p.warnBorder))       // %11
        .arg(hex(p.warnSoftText))     // %12
        .arg(hex(p.textMuted))        // %13
        .arg(hex(p.textSecondary))    // %14
        .arg(hex(p.successSoftBg))    // %15
        .arg(hex(p.successSoftText))  // %16
        .arg(hex(p.infoSoftBg))       // %17
        .arg(hex(p.infoSoftText))     // %18
        .arg(hex(p.accentSoftBg))     // %19
        .arg(hex(p.accentSoftText))   // %20
        .arg(hex(p.warn))             // %21
        .arg(primaryBtnText)          // %22
        .arg(hex(p.accentHover))      // %23
        .arg(hex(p.accentPressed))    // %24
        .arg(hex(p.danger))           // %25
        .arg(dangerBtnText)           // %26
        .arg(hex(p.dangerHover))      // %27
        .arg(monoFamily);             // %28
}

void applyAppTheme(QApplication& app) {
    loadSavedThemeMode();
    app.setStyleSheet(buildAppStylesheet(currentThemePalette()));
    for (auto* top : app.topLevelWidgets()) {
        top->update();
        for (auto* child : top->findChildren<QWidget*>()) {
            child->update();
        }
    }
}

// --- BrandLogoWidget ---

BrandLogoWidget::BrandLogoWidget(int size, QWidget* parent) : QWidget(parent) {
    setFixedSize(size, size);
}

void BrandLogoWidget::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const qreal s = std::min(width(), height());
    p.translate((width() - s) / 2.0, (height() - s) / 2.0);
    p.scale(s / 100.0, s / 100.0);

    // Rounded deep navy background matching packaging/assets/lanremote.svg
    QPainterPath bg;
    bg.addRoundedRect(QRectF(2, 2, 96, 96), 24, 24);
    p.fillPath(bg, QColor(QStringLiteral("#13263C")));

    // Monitor body
    QPainterPath monitor;
    monitor.addRoundedRect(QRectF(20, 24, 60, 42), 7, 7);
    p.fillPath(monitor, QColor(QStringLiteral("#1D3F55")));
    QPen framePen(QColor(QStringLiteral("#E6F3FA")), 4.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(framePen);
    p.drawPath(monitor);

    // Monitor stand
    p.drawLine(QPointF(50, 66), QPointF(50, 76));
    p.drawLine(QPointF(37, 76), QPointF(63, 76));

    // Bidirectional mint arrows
    QPen arrowPen(QColor(QStringLiteral("#6EE7C8")), 4.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(arrowPen);
    p.drawLine(QPointF(34, 41), QPointF(66, 41));
    p.drawLine(QPointF(59, 34), QPointF(66, 41));
    p.drawLine(QPointF(59, 48), QPointF(66, 41));

    p.drawLine(QPointF(66, 51), QPointF(34, 51));
    p.drawLine(QPointF(41, 44), QPointF(34, 51));
    p.drawLine(QPointF(41, 58), QPointF(34, 51));
}

// --- ToggleSwitch ---

ToggleSwitch::ToggleSwitch(QWidget* parent) : QAbstractButton(parent) {
    setCheckable(true);
    setCursor(Qt::PointingHandCursor);
    setFixedSize(38, 22);
    animation_ = new QVariantAnimation(this);
    animation_->setDuration(140);
    animation_->setEasingCurve(QEasingCurve::InOutCubic);
    connect(animation_, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
        offset_ = value.toReal();
        update();
    });
}

QSize ToggleSwitch::sizeHint() const { return {38, 22}; }

void ToggleSwitch::animateTo(qreal target) {
    animation_->stop();
    animation_->setStartValue(offset_);
    animation_->setEndValue(target);
    animation_->start();
}

void ToggleSwitch::checkStateSet() {
    QAbstractButton::checkStateSet();
    if (animation_) {
        animation_->stop();
    }
    offset_ = isChecked() ? 1.0 : 0.0;
    update();
}

void ToggleSwitch::nextCheckState() {
    QAbstractButton::nextCheckState();
    animateTo(isChecked() ? 1.0 : 0.0);
}

void ToggleSwitch::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const auto palette = currentThemePalette();
    const QRectF track(1, 1, width() - 2, height() - 2);
    const qreal radius = track.height() / 2.0;

    QColor offColor = palette.dark ? QColor(QStringLiteral("#334155")) : QColor(QStringLiteral("#CBD5E1"));
    QColor onColor = palette.accent;
    if (!isEnabled()) {
        offColor.setAlpha(120);
        onColor.setAlpha(120);
    }

    // Blend track color smoothly with offset_
    QColor trackColor(
        static_cast<int>(offColor.red() + (onColor.red() - offColor.red()) * offset_),
        static_cast<int>(offColor.green() + (onColor.green() - offColor.green()) * offset_),
        static_cast<int>(offColor.blue() + (onColor.blue() - offColor.blue()) * offset_),
        static_cast<int>(offColor.alpha() + (onColor.alpha() - offColor.alpha()) * offset_));

    p.setPen(Qt::NoPen);
    p.setBrush(trackColor);
    p.drawRoundedRect(track, radius, radius);

    const qreal margin = 3.0;
    const qreal thumbD = height() - margin * 2.0;
    const qreal minX = margin;
    const qreal maxX = width() - margin - thumbD;
    const qreal thumbX = minX + (maxX - minX) * offset_;

    p.setBrush(QColor(QStringLiteral("#FFFFFF")));
    p.drawEllipse(QRectF(thumbX, margin, thumbD, thumbD));
}

// --- StatusDot ---

StatusDot::StatusDot(StatusTone tone, QWidget* parent) : QWidget(parent), tone_(tone) {
    setFixedSize(12, 12);
}

void StatusDot::setTone(StatusTone tone) {
    if (tone_ != tone) {
        tone_ = tone;
        update();
    }
}

QSize StatusDot::sizeHint() const { return {12, 12}; }

void StatusDot::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto pal = currentThemePalette();
    QColor core;
    switch (tone_) {
    case StatusTone::Success: core = pal.success; break;
    case StatusTone::Info:    core = pal.info; break;
    case StatusTone::Warning: core = pal.warn; break;
    case StatusTone::Danger:  core = pal.danger; break;
    case StatusTone::Muted:   core = pal.textMuted; break;
    }
    if (tone_ == StatusTone::Success || tone_ == StatusTone::Info) {
        QColor halo = core;
        halo.setAlpha(55);
        p.setPen(Qt::NoPen);
        p.setBrush(halo);
        p.drawEllipse(QRectF(0.5, 0.5, 11.0, 11.0));
    }
    p.setPen(Qt::NoPen);
    p.setBrush(core);
    p.drawEllipse(QRectF(2.5, 2.5, 7.0, 7.0));
}

// --- DeviceAvatar ---

DeviceAvatar::DeviceAvatar(OsType os, bool online, bool wanOnly, QWidget* parent)
    : QWidget(parent), os_(os), online_(online), wan_only_(wanOnly) {
    setFixedSize(44, 44);
}

void DeviceAvatar::setState(OsType os, bool online, bool wanOnly) {
    os_ = os;
    online_ = online;
    wan_only_ = wanOnly;
    update();
}

QSize DeviceAvatar::sizeHint() const { return {44, 44}; }

void DeviceAvatar::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto pal = currentThemePalette();

    const QColor bg = online_ ? pal.successSoftBg : (wan_only_ ? pal.infoSoftBg : pal.insetBg);
    const QColor fg = online_ ? pal.successSoftText : (wan_only_ ? pal.infoSoftText : pal.textSecondary);

    QPainterPath box;
    box.addRoundedRect(QRectF(2, 2, 38, 38), 11, 11);
    p.fillPath(box, bg);

    QPen pen(fg, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);

    if (os_ == OsType::MacOS) {
        // Sleek laptop silhouette
        p.drawRoundedRect(QRectF(11.5, 12.5, 19, 13.5), 2.5, 2.5);
        p.drawLine(QPointF(8.5, 29.0), QPointF(33.5, 29.0));
    } else if (os_ == OsType::Linux) {
        // Terminal window icon (>_)
        p.drawRoundedRect(QRectF(10.5, 12.5, 21, 16.5), 3.0, 3.0);
        p.drawLine(QPointF(14.5, 18.0), QPointF(18.0, 21.0));
        p.drawLine(QPointF(18.0, 21.0), QPointF(14.5, 24.0));
        p.drawLine(QPointF(21.0, 24.0), QPointF(26.5, 24.0));
    } else {
        // Crisp desktop monitor
        p.drawRoundedRect(QRectF(10.5, 12.0, 21, 14.5), 2.8, 2.8);
        p.drawLine(QPointF(21.0, 26.5), QPointF(21.0, 30.5));
        p.drawLine(QPointF(15.5, 30.5), QPointF(26.5, 30.5));
    }

    if (online_) {
        p.setPen(QPen(pal.cardBg, 2.2));
        p.setBrush(pal.success);
        p.drawEllipse(QRectF(31.0, 31.0, 11.0, 11.0));
    }
}

} // namespace lanremote
