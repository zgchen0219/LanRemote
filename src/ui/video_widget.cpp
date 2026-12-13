#include "ui/video_widget.hpp"
#ifdef Q_OS_MACOS
#include "platform/macos/pixel_buffer.hpp"
#include "ui/metal_video_surface_macos.hpp"
#endif

#include "core/file_transfer.hpp"
#include "ui/file_urls.hpp"
#include <QColor>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFocusEvent>
#include <QFontMetrics>
#include <QMimeData>
#include <QPainter>
#include <QRegion>
#include <QRect>
#include <QSizeF>
#include <QPainterPath>
#include <QPen>
#include <QShowEvent>
#include <QLineF>

#include "core/cursor_visibility.hpp"

#include "core/keycode_map.hpp"

#include <QCursor>
#include <QImage>
#include <QPixmap>
#include <QEnterEvent>
#include <QHideEvent>
#include <QResizeEvent>

#include <QDebug>
#include <QEvent>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMetaObject>
#include <QMouseEvent>
#include <QOpenGLContext>
#include <QOpenGLShaderProgram>
#include <QScreen>
#include <QSurfaceFormat>
#include <QWheelEvent>
#include <QWindow>
#include <QtGlobal>
#include <QtMath>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace lanremote {
namespace {

constexpr char vertexShader[] = R"(
#version 330 core
layout(location = 0) in vec2 position;
layout(location = 1) in vec2 texCoord;
out vec2 uv;
void main() {
    uv = texCoord;
    gl_Position = vec4(position, 0.0, 1.0);
}
)";

constexpr char fragmentShader[] = R"(
#version 330 core
in vec2 uv;
out vec4 color;
uniform sampler2D planeY;
uniform sampler2D planeU;
uniform sampler2D planeV;
uniform int layoutMode;
uniform bool bt709;
uniform bool sharpenLuma;

float sampleLuma() {
    float center = texture(planeY, uv).r;
    if (!sharpenLuma) return center;
    vec2 texel = 1.0 / vec2(textureSize(planeY, 0));
    float left = texture(planeY, uv - vec2(texel.x, 0.0)).r;
    float right = texture(planeY, uv + vec2(texel.x, 0.0)).r;
    float up = texture(planeY, uv - vec2(0.0, texel.y)).r;
    float down = texture(planeY, uv + vec2(0.0, texel.y)).r;
    float lo = min(center, min(min(left, right), min(up, down)));
    float hi = max(center, max(max(left, right), max(up, down)));
    float contrast = smoothstep(0.02, 0.15, hi - lo);
    float neighborhood = (left + right + up + down) * 0.25;
    return clamp(center + contrast * 0.30 * (center - neighborhood), lo, hi);
}

void main() {
    if (layoutMode == 2) {
        color = vec4(texture(planeY, uv).rgb, 1.0);
        return;
    }
    float y = (sampleLuma() - 16.0 / 255.0) * 255.0 / 219.0;
    vec2 cbcr = layoutMode == 0
        ? texture(planeU, uv).rg
        : vec2(texture(planeU, uv).r, texture(planeV, uv).r);
    cbcr = (cbcr - vec2(128.0 / 255.0)) * 255.0 / 224.0;
    float kr = bt709 ? 0.2126 : 0.299;
    float kb = bt709 ? 0.0722 : 0.114;
    float r = y + 2.0 * (1.0 - kr) * cbcr.y;
    float b = y + 2.0 * (1.0 - kb) * cbcr.x;
    float g = (y - kr * r - kb * b) / (1.0 - kr - kb);
    color = vec4(clamp(vec3(r, g, b), 0.0, 1.0), 1.0);
}
)";

constexpr std::array<GLfloat, 16> quad{
    -1, 1, 0, 0,   -1, -1, 0, 1,
     1, 1, 1, 0,    1, -1, 1, 1
};

std::size_t packedSize(int width, int height, PixelFormat format) {
    const auto luma = static_cast<std::size_t>(width) * height;
    if (format == PixelFormat::BGRA) {
        return 4 * luma;
    }
    const auto chroma = ((static_cast<std::size_t>(width) + 1) / 2) *
                        ((static_cast<std::size_t>(height) + 1) / 2);
    return luma + 2 * chroma;
}

MouseButton fromQtButton(Qt::MouseButton button) {
    switch (button) {
    case Qt::LeftButton: return MouseButton::Left;
    case Qt::RightButton: return MouseButton::Right;
    case Qt::MiddleButton: return MouseButton::Middle;
    case Qt::BackButton: return MouseButton::Back;
    case Qt::ForwardButton: return MouseButton::Forward;
    default: return MouseButton::None;
    }
}

std::optional<std::uint16_t> fallbackUsage(int key) {
    if (key >= Qt::Key_A && key <= Qt::Key_Z) {
        return hid::A + key - Qt::Key_A;
    }
    if (key >= Qt::Key_1 && key <= Qt::Key_9) {
        return hid::Digit1 + key - Qt::Key_1;
    }
    if (key >= Qt::Key_F1 && key <= Qt::Key_F12) {
        return hid::F1 + key - Qt::Key_F1;
    }
    switch (key) {
    case Qt::Key_0: return hid::Digit0;
    case Qt::Key_Enter:
    case Qt::Key_Return: return hid::Enter;
    case Qt::Key_Backspace: return hid::Backspace;
    case Qt::Key_Tab:
    case Qt::Key_Backtab: return hid::Tab;
    case Qt::Key_Escape: return hid::Escape;
    case Qt::Key_Space: return hid::Space;
    case Qt::Key_Left: return hid::Left;
    case Qt::Key_Right: return hid::Right;
    case Qt::Key_Up: return hid::Up;
    case Qt::Key_Down: return hid::Down;
    case Qt::Key_Minus:
    case Qt::Key_Underscore: return hid::Minus;
    case Qt::Key_Equal:
    case Qt::Key_Plus: return hid::Equal;
    case Qt::Key_BracketLeft:
    case Qt::Key_BraceLeft: return hid::LeftBracket;
    case Qt::Key_BracketRight:
    case Qt::Key_BraceRight: return hid::RightBracket;
    case Qt::Key_Backslash:
    case Qt::Key_Bar: return hid::Backslash;
    case Qt::Key_Semicolon:
    case Qt::Key_Colon: return hid::Semicolon;
    case Qt::Key_Apostrophe:
    case Qt::Key_QuoteDbl: return hid::Apostrophe;
    case Qt::Key_QuoteLeft:
    case Qt::Key_AsciiTilde: return hid::Grave;
    case Qt::Key_Comma:
    case Qt::Key_Less: return hid::Comma;
    case Qt::Key_Period:
    case Qt::Key_Greater: return hid::Period;
    case Qt::Key_Slash:
    case Qt::Key_Question: return hid::Slash;
    case Qt::Key_CapsLock: return hid::CapsLock;
    case Qt::Key_Shift: return hid::LeftShift;
    case Qt::Key_Alt: return hid::LeftAlt;
#ifdef Q_OS_MACOS
    case Qt::Key_Control: return hid::LeftMeta;
    case Qt::Key_Meta: return hid::LeftCtrl;
#else
    case Qt::Key_Control: return hid::LeftCtrl;
    case Qt::Key_Meta: return hid::LeftMeta;
#endif
    default: return std::nullopt;
    }
}

std::optional<std::uint16_t> keyUsage(const QKeyEvent& event) {
#ifdef Q_OS_MACOS
    const auto code = event.nativeVirtualKey();
    // Cocoa reports zero for the physical A key, as do synthetic Qt key events.
    if (code <= UINT16_MAX && (code != 0 || event.spontaneous() || event.key() == Qt::Key_A)) {
        if (const auto usage = macosKeyCodeToHid(static_cast<std::uint16_t>(code))) {
            return usage;
        }
    }
#else
    const auto code = event.nativeScanCode();
    const auto platform = QGuiApplication::platformName();
    if ((platform == QStringLiteral("xcb") || platform.startsWith(QStringLiteral("wayland"))) &&
        code >= 8 && code - 8 <= UINT16_MAX) {
        if (const auto usage = linuxEvdevToHid(static_cast<std::uint16_t>(code - 8))) {
            return usage;
        }
    }
#endif
    return fallbackUsage(event.key());
}

std::uint8_t modifierMask(const std::set<std::uint16_t>& pressed, Qt::KeyboardModifiers qt,
                          std::uint16_t changed) {
    std::uint8_t result{};
    for (auto key : pressed) {
        if (key >= hid::LeftCtrl && key <= hid::RightMeta) {
            result |= static_cast<std::uint8_t>(1u << (key - hid::LeftCtrl));
        }
    }
#ifdef Q_OS_MACOS
    constexpr auto qtCtrl = Qt::MetaModifier;
    constexpr auto qtMeta = Qt::ControlModifier;
#else
    constexpr auto qtCtrl = Qt::ControlModifier;
    constexpr auto qtMeta = Qt::MetaModifier;
#endif
    const auto fallback = [&](Qt::KeyboardModifier flag, hid::Usage left, hid::Usage right,
                              std::uint8_t left_mask, std::uint8_t right_mask) {
        if (qt.testFlag(flag) && changed != left && changed != right &&
            (result & (left_mask | right_mask)) == 0) {
            result |= left_mask;
        }
    };
    fallback(qtCtrl, hid::LeftCtrl, hid::RightCtrl, ModLeftCtrl, ModRightCtrl);
    fallback(qtMeta, hid::LeftMeta, hid::RightMeta, ModLeftMeta, ModRightMeta);
    fallback(Qt::ShiftModifier, hid::LeftShift, hid::RightShift, ModLeftShift, ModRightShift);
    fallback(Qt::AltModifier, hid::LeftAlt, hid::RightAlt, ModLeftAlt, ModRightAlt);
    return result;
}

} // namespace

namespace {

class DropHint final : public QWidget {
public:
    explicit DropHint(QWidget* parent) : QWidget(parent) {
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
    }

    void setScene(const QString& label, std::optional<QPointF> point, std::optional<QRectF> bounds,
                  QColor color, std::optional<DragResult> result, double opacity) {
        const bool stationary = point == point_ || (point && point_ &&
            std::hypot((point->x() - point_->x()) * width(), (point->y() - point_->y()) * height()) < 1.0);
        if (stationary && label == label_ && bounds == bounds_ && color == color_ &&
            result == result_ && opacity == opacity_) return;
        const auto previous = dirtyRegion();
        label_ = label;
        point_ = point;
        bounds_ = bounds;
        color_ = color;
        result_ = result;
        opacity_ = opacity;
        update(previous | dirtyRegion());
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setOpacity(opacity_);
        QRectF selection;
        if (point_) {
            const QPointF point(point_->x() * width(), point_->y() * height());
            selection = selectionRect(point);
            if (selection.width() >= 8 && selection.height() >= 8) {
                QColor glow(color_);
                glow.setAlpha(60);
                painter.setBrush(Qt::NoBrush);
                painter.setPen(QPen(glow, 8));
                painter.drawRoundedRect(selection, bounds_ ? 4 : 10, bounds_ ? 4 : 10);
                QColor fill(color_);
                fill.setAlpha(24);
                painter.setBrush(fill);
                painter.setPen(QPen(color_, 2.5));
                painter.drawRoundedRect(selection, bounds_ ? 4 : 10, bounds_ ? 4 : 10);
                const auto length = std::min({14.0, selection.width() / 3, selection.height() / 3});
                QPainterPath corners;
                for (int dx : {-1, 1}) {
                    for (int dy : {-1, 1}) {
                        const QPointF corner(dx > 0 ? selection.left() : selection.right(),
                                             dy > 0 ? selection.top() : selection.bottom());
                        corners.moveTo(corner + QPointF(dx * length, 0));
                        corners.lineTo(corner);
                        corners.lineTo(corner + QPointF(0, dy * length));
                    }
                }
                painter.setBrush(Qt::NoBrush);
                painter.setPen(QPen(color_, 4.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                painter.drawPath(corners);
            }
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(color_, 2));
            const double radius = bounds_ ? 9.0 : 17.0;
            painter.drawEllipse(point, radius, radius);
            painter.setBrush(color_);
            painter.setPen(Qt::NoPen);
            painter.drawEllipse(point, 3.0, 3.0);
        }

        const auto capsule = capsuleRect(selection);
        if (capsule.isEmpty()) return;
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(17, 29, 43, 235));
        painter.drawRoundedRect(capsule, 15, 15);
        painter.setPen(Qt::white);
        painter.drawText(capsule.adjusted(12, 4, -12, -4), Qt::AlignCenter | Qt::TextWordWrap, label_);
    }

private:
    QRectF selectionRect(QPointF point) const {
        const auto box = bounds_
            ? QRectF(bounds_->x() * width(), bounds_->y() * height(),
                     bounds_->width() * width(), bounds_->height() * height())
            : QRectF(point.x() - 54, point.y() - 38, 108, 76);
        return box.intersected(QRectF(rect()).adjusted(3, 3, -3, -3));
    }

    QRectF capsuleRect(const QRectF& selection) const {
        const int available = width() - 16;
        if (available < 40 || height() < 38) return {};
        const int capsuleWidth = std::min(fontMetrics().horizontalAdvance(label_) + 28, available);
        const auto textBounds = fontMetrics().boundingRect(QRect(0, 0, capsuleWidth - 24, height()),
                                                                   Qt::TextWordWrap, label_);
        const int capsuleHeight = std::min(height() - 16, std::max(30, textBounds.height() + 12));
        const double anchor = bounds_ && !selection.isEmpty() ? selection.center().x() : width() / 2.0;
        const double left = std::clamp(anchor - capsuleWidth / 2.0, 8.0, width() - capsuleWidth - 8.0);
        const double top = bounds_ && selection.top() > capsuleHeight + 10
            ? selection.top() - capsuleHeight - 6 : height() - capsuleHeight - 8;
        return QRectF(left, top, capsuleWidth, capsuleHeight);
    }

    QRegion dirtyRegion() const {
        QRegion region;
        QRectF selection;
        if (point_) {
            const QPointF point(point_->x() * width(), point_->y() * height());
            selection = selectionRect(point);
            region += selection.adjusted(-7, -7, 7, 7).toAlignedRect();
            region += QRectF(point.x() - 20, point.y() - 20, 40, 40).toAlignedRect();
        }
        region += capsuleRect(selection).adjusted(-2, -2, 2, 2).toAlignedRect();
        return region;
    }

    QString label_;
    std::optional<QPointF> point_;
    std::optional<QRectF> bounds_;
    QColor color_;
    std::optional<DragResult> result_;
    double opacity_{1.0};
};

} // namespace

VideoWidget::VideoWidget(QWidget* parent)
    : QOpenGLWidget(parent), mouse_moves_(std::chrono::milliseconds(4)) {
    setAcceptDrops(true);
    connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
        if (state != Qt::ApplicationActive) releaseInput();
    });
    drop_timer_.setSingleShot(true);
    drop_timer_.setTimerType(Qt::PreciseTimer);
    connect(&drop_timer_, &QTimer::timeout, this, [this] {
        if (!drop_scene_) return;
        const auto remaining = 1400 - drop_elapsed_.elapsed();
        if (remaining <= 0) {
            hideDropOverlay();
            return;
        }
        drop_scene_->opacity = std::min(1.0, remaining / 550.0);
        renderDropOverlay();
        drop_timer_.start(static_cast<int>(std::min<qint64>(50, remaining)));
    });
    reverse_probe_timer_.setSingleShot(true);
    reverse_probe_timer_.setTimerType(Qt::PreciseTimer);
    connect(&reverse_probe_timer_, &QTimer::timeout, this, &VideoWidget::cancelReverseProbe);
    QSurfaceFormat format;
    format.setRenderableType(QSurfaceFormat::OpenGL);
    format.setVersion(3, 3);
    format.setProfile(QSurfaceFormat::CoreProfile);
    setFormat(format);
    setMinimumSize(240, 135);
    setMouseTracking(true);
    mouse_flush_.setSingleShot(true);
    mouse_flush_.setTimerType(Qt::PreciseTimer);
    connect(&mouse_flush_, &QTimer::timeout, this, [this] {
        const auto due = mouse_moves_.deadline();
        if (due && *due <= MouseMoveCoalescer::Clock::now()) {
            flushMouse();
        } else {
            scheduleMouseFlush();
        }
    });
    setFocusPolicy(Qt::StrongFocus);
    setAccessibleName(tr("远程画面"));
    present_timer_.setSingleShot(true);
    present_timer_.setTimerType(Qt::PreciseTimer);
    connect(&present_timer_, &QTimer::timeout, this, [this] { drainPacedFrames(); });
}

VideoWidget::~VideoWidget() {
    QObject::disconnect(window_state_changed_);
#ifdef Q_OS_MACOS
    QObject::disconnect(screen_changed_);
    metal_.reset();
#endif
    if (context()) {
        QObject::disconnect(context(), nullptr, this, nullptr);
        cleanup();
    }
}

void VideoWidget::setFrame(RawVideoFrame frame) {
    bool native = false;
#ifdef Q_OS_MACOS
    native = static_cast<bool>(frame.macos_pixel_buffer);
#endif
    if (frame.width <= 0 || frame.height <= 0 ||
        (!native && frame.data.size() != packedSize(frame.width, frame.height, frame.format))) {
        return;
    }
    if (!isVisible() || (window() && window()->isMinimized())) {
        suspendPresentation();
        storeFrame(std::move(frame));
        return;
    }
    const auto now = VideoFramePacer::Clock::now();
#ifdef Q_OS_MACOS
    if (native) {
        ensureMetalSurface();
        if (metal_ && metal_->usesHardwareVSync()) {
            pacer_.clear();
            present_timer_.stop();
            gl_present_pending_ = false;
            applyFrame(std::move(frame), now);
            return;
        }
    }
#endif
    pacer_.setRefreshInterval(displayRefreshInterval());
    const auto before = presentation_.enabled ? pacer_.pendingCount() : 0;
    if (auto ready = pacer_.push(std::move(frame), now, gl_present_pending_)) {
        applyFrame(std::move(*ready), now);
    } else {
        if (presentation_.enabled) presentation_.dropped += before + 1 - pacer_.pendingCount();
        if (gl_present_pending_) update();
    }
    schedulePacedPresent(now);
}

void VideoWidget::storeFrame(RawVideoFrame frame) {
    const bool geometryChanged = !frame_ || frame_->width != frame.width || frame_->height != frame.height;
    frame_ = std::move(frame);
    pending_upload_ = true;
    if (drop_hint_ && drop_hint_->isVisible()) positionDropHint();
    if (geometryChanged) updateLocalCursor();
}

void VideoWidget::applyFrame(RawVideoFrame frame, VideoFramePacer::Clock::time_point now) {
    storeFrame(std::move(frame));
    if (!presentFrame() && pending_upload_) {
        pacer_.markSkipped(now);
        schedulePacedPresent(now);
    }
}

void VideoWidget::refreshCurrentFrame() {
    if (!frame_ || !isVisible() || (window() && window()->isMinimized())) return;
    if (!presentFrame() && pending_upload_) {
        const auto now = VideoFramePacer::Clock::now();
        pacer_.markSkipped(now);
        schedulePacedPresent(now);
    }
}

void VideoWidget::suspendPresentation() {
    pacer_.clear();
    present_timer_.stop();
    gl_present_pending_ = false;
#ifdef Q_OS_MACOS
    if (metal_) metal_->hide();
    metal_presenting_ = false;
#endif
}

void VideoWidget::drainPacedFrames() {
    if (!isVisible() || (window() && window()->isMinimized()) || gl_present_pending_) return;
    pacer_.setRefreshInterval(displayRefreshInterval());
    const auto now = VideoFramePacer::Clock::now();
    if (auto next = pacer_.popDue(now)) {
        applyFrame(std::move(*next), now);
    } else if (pacer_.consumeRetryDue(now) && frame_ && pending_upload_) {
        refreshCurrentFrame();
    }
    schedulePacedPresent(VideoFramePacer::Clock::now());
}

void VideoWidget::schedulePacedPresent(VideoFramePacer::Clock::time_point now) {
    if (gl_present_pending_) {
        present_timer_.stop();
        return;
    }
    const auto delay = pacer_.delayUntilDue(now);
    if (!delay) {
        present_timer_.stop();
        return;
    }
    const int ms = static_cast<int>(std::clamp<std::int64_t>(delay->count(), 0, 100));
    if (!present_timer_.isActive() || present_timer_.remainingTime() > ms + 1) {
        present_timer_.start(ms);
    }
}

std::chrono::microseconds VideoWidget::displayRefreshInterval() const {
    const auto* scr = screen();
    const double hz = scr ? scr->refreshRate() : 60.0;
    const double clampedHz = (std::isfinite(hz) && hz >= 30.0 && hz <= 240.0) ? hz : 60.0;
    return std::chrono::microseconds(static_cast<std::int64_t>(std::llround(1'000'000.0 / clampedHz)));
}

#ifdef Q_OS_MACOS
void VideoWidget::ensureMetalSurface() {
    if (metal_ || metalFailed_ || QGuiApplication::platformName() != QStringLiteral("cocoa") ||
        qgetenv("LANREMOTE_DISABLE_METAL") == "1" || qgetenv("LANREMOTE_DISABLE_MACOS_ZEROCOPY") == "1") return;
    auto surface = std::make_unique<MetalVideoSurface>(*this, [this] {
        if (metal_) metal_->clearDropOverlay();
        metal_.reset();
        metalFailed_ = true;
        renderDropOverlay();
        refreshCurrentFrame();
    });
    if (surface->isValid()) {
        metal_ = std::move(surface);
        renderDropOverlay();
    } else {
        metalFailed_ = true;
    }
}
#endif

bool VideoWidget::presentFrame() {
    if (!frame_ || !isVisible() || (window() && window()->isMinimized())) return false;
#ifdef Q_OS_MACOS
    if (frame_->macos_pixel_buffer) {
        ensureMetalSurface();
        if (metal_) {
            const auto result = metal_->submit(*frame_, videoRect());
            if (result == MetalDrawResult::Submitted) {
                pending_upload_ = false;
                if (metal_->usesHardwareVSync()) {
                    pacer_.clear();
                    present_timer_.stop();
                } else {
                    pacer_.markPresented(VideoFramePacer::Clock::now());
                }
                if (!std::exchange(metal_presenting_, true)) {
                    renderDropOverlay();
                    update();
                }
                return true;
            }
            // A zero-sized surface becomes drawable on the next resize/show.
            if (result == MetalDrawResult::Skipped) return metal_->usesHardwareVSync();
            metal_->clearDropOverlay();
            metal_.reset();
            metalFailed_ = true;
            renderDropOverlay();
        }
        if (!macos::copyNv12(static_cast<CVPixelBufferRef>(frame_->macos_pixel_buffer.get()), *frame_, fallbackBuffers_)) {
            // Retrying a malformed buffer would keep the software timer active.
            pending_upload_ = false;
            return false;
        }
        pending_upload_ = true;
    } else if (metal_ && metal_presenting_) {
        metal_->hide();
        renderDropOverlay();
    }
    metal_presenting_ = false;
#endif
    gl_present_pending_ = true;
    update();
    return true;
}

void VideoWidget::setHideLocalCursor(bool enabled) {
    hide_local_cursor_ = enabled;
    updateLocalCursor();
}

void VideoWidget::setCursorOffload(bool enabled, bool embedded) {
    cursor_offload_ = enabled;
    cursor_embedded_ = embedded;
    updateLocalCursor();
}

void VideoWidget::setCursorShape(const CursorShape& shape) {
    remote_cursor_visible_ = shape.visible;
    remote_cursor_.reset();
    if (shape.visible && !shape.rgba.empty()) {
        const QImage image(shape.rgba.data(), shape.width, shape.height, shape.width * 4, QImage::Format_RGBA8888);
        auto pixmap = QPixmap::fromImage(image);
        const auto ratio = std::clamp(shape.scale_factor, 0.25f, 8.0f);
        pixmap.setDevicePixelRatio(ratio);
        remote_cursor_.emplace(pixmap, qRound(shape.hotspot_x / ratio), qRound(shape.hotspot_y / ratio));
    }
    updateLocalCursor(true);
}

void VideoWidget::updateLocalCursor(bool shapeChanged) {
    const auto desired = cursorVisibility(hide_local_cursor_, frame_.has_value(),
        cursor_position_ && videoRect().contains(*cursor_position_), cursor_active_,
        cursor_offload_, cursor_embedded_, remote_cursor_visible_);
    if (desired == cursor_visibility_ && (!shapeChanged || desired != CursorVisibility::UseRemoteShape)) {
        return;
    }
    cursor_visibility_ = desired;
    if (desired == CursorVisibility::HideLocal) {
        setCursor(Qt::BlankCursor);
    } else if (desired == CursorVisibility::UseRemoteShape && remote_cursor_) {
        setCursor(*remote_cursor_);
    } else {
        unsetCursor();
    }
}

void VideoWidget::setDisplay(std::uint32_t id) {
    if (display_id_ != id) {
        clearDrag(true);
        cancelReverseProbe();
        releaseInput();
        display_id_ = id;
        suspendPresentation();
        frame_.reset();
        pending_upload_ = false;
        updateLocalCursor();
        update();
    }
}

QRectF VideoWidget::videoRect() const {
    if (!frame_ || width() <= 0 || height() <= 0) {
        return {};
    }
    QSizeF video(frame_->width, frame_->height);
    video.scale(QSizeF(size()), Qt::KeepAspectRatio);
    const auto dpr = devicePixelRatioF();
    const auto snap = [dpr](qreal position) { return qRound(position * dpr) / dpr; };
    const auto left = (width() - video.width()) / 2;
    const auto top = (height() - video.height()) / 2;
    // Use the same physical edges for drawing and mouse mapping, even with half-pixel letterboxing.
    return QRectF(QPointF(snap(left), snap(top)),
                  QPointF(snap(left + video.width()), snap(top + video.height())));
}

void VideoWidget::setSeamlessDropsEnabled(bool enabled) {
    seamless_drops_ = enabled;
    if (!enabled) {
        clearDrag(true);
        cancelReverseProbe();
    }
}

void VideoWidget::positionDropHint() {
    if (!drop_hint_) return;
    const auto rect = videoRect();
    const auto aligned = (rect.isEmpty() ? QRectF(this->rect()) : rect).toAlignedRect();
    if (drop_hint_->geometry() != aligned) drop_hint_->setGeometry(aligned);
}

void VideoWidget::setDragTargetHint(const DragTargetHint& hint) {
    if (!target_drag_ || hint.drag_id != target_drag_->drag_id || hint.display_id != display_id_) return;
    if (target_hint_ == hint) return;
    target_hint_ = hint;
    updateDropHint();
}

std::optional<QRectF> VideoWidget::dragTargetBounds() const {
    if (!target_hint_ || !target_hint_->has_bounds) return {};
    return QRectF(target_hint_->norm_x, target_hint_->norm_y, target_hint_->norm_w, target_hint_->norm_h);
}

void VideoWidget::showDropResultOverlay(const QPointF& normPoint, const std::optional<QRectF>& normBounds,
                                       DragResult result, const QString& label) {
    const auto color = result == DragResult::Delivered || result == DragResult::FallbackPaste
        ? QColor("#2ECC71") : QColor(result == DragResult::Pending ? "#4BB0FF" : "#F5A623");
    drop_scene_ = DropScene{label, normPoint, normBounds, color, result};
    drop_timer_.stop();
    if (result != DragResult::Pending) {
        drop_elapsed_.start();
        drop_timer_.start(850);
    }
    renderDropOverlay();
}

void VideoWidget::discardDropHint() {
    if (!drop_hint_) return;
    drop_hint_->hide();
    drop_hint_->deleteLater();
    drop_hint_ = nullptr;
}

void VideoWidget::renderDropOverlay() {
    if (!drop_scene_) return;
    const auto& scene = *drop_scene_;
#ifdef Q_OS_MACOS
    if (metal_ && metal_->isValid() && frame_ && frame_->macos_pixel_buffer) {
        discardDropHint();
        metal_->setDropOverlay({scene.label, scene.point, scene.bounds, scene.color.rgba(), scene.opacity}, videoRect());
        return;
    }
#endif
    // No native sibling is needed on the OpenGL fallback path.
    if (!drop_hint_) drop_hint_ = new DropHint(this);
    positionDropHint();
    static_cast<DropHint*>(drop_hint_)->setScene(scene.label, scene.point, scene.bounds, scene.color,
                                                 scene.result, scene.opacity);
    if (drop_hint_->isHidden()) {
        drop_hint_->show();
        drop_hint_->raise();
    }
}

void VideoWidget::hideDropOverlay() {
    drop_timer_.stop();
    drop_scene_.reset();
#ifdef Q_OS_MACOS
    if (metal_) metal_->clearDropOverlay();
#endif
    discardDropHint();
}

void VideoWidget::clearDrag(bool leave) {
    if (leave && target_drag_ && onDrag) onDrag(DragLeave{target_drag_->drag_id, "left"});
    target_drag_.reset();
    target_hint_.reset();
    drag_paths_.clear();
    drag_has_directories_ = false;
    if (leave || !drop_scene_ || !drop_scene_->result) hideDropOverlay();
}

void VideoWidget::updateDrag(QPointF point) {
    const auto rect = videoRect();
    const bool hadTarget = target_drag_.has_value();
    const bool validTarget = seamless_drops_ && !rect.isEmpty() && rect.contains(point) &&
        canDropToTarget && canDropToTarget() && onDrag;
    const bool validBatch = !drag_paths_.empty() && drag_paths_.size() <= dragFileLimit;
    const auto now = std::chrono::steady_clock::now();
    if (validTarget && validBatch) {
        const DragPosition position{display_id_,
            std::clamp((point.x() - rect.left()) / rect.width(), 0.0, 1.0),
            std::clamp((point.y() - rect.top()) / rect.height(), 0.0, 1.0)};
        if (!target_drag_) {
            DragEnter enter{generateRandomHex(16), position, {}};
            for (const auto& path : drag_paths_) {
                std::error_code error;
                const auto size = std::filesystem::file_size(path, error);
                if (error) break;
                enter.files.push_back({generateRandomHex(16), sanitizeFilename(path.filename().string()), size});
            }
            if (enter.files.size() == drag_paths_.size()) {
                try {
                    if (onDrag(enter)) {
                        target_drag_ = std::move(enter);
                        last_drag_move_ = now;
                    }
                } catch (const std::invalid_argument&) {
                    // Oversized metadata follows the existing default-download route.
                }
            }
        } else if (now - last_drag_move_ >= std::chrono::milliseconds(34)) {
            onDrag(DragMove{target_drag_->drag_id, position});
            last_drag_move_ = now;
        }
        if (target_drag_) target_drag_->position = position;
    } else if (target_drag_) {
        onDrag(DragLeave{target_drag_->drag_id, "left"});
        target_drag_.reset();
        target_hint_.reset();
    }
    if (!drop_scene_ || drop_scene_->result || hadTarget != target_drag_.has_value() ||
        now - last_drop_hint_update_ >= std::chrono::milliseconds(33)) {
        updateDropHint();
    }
}

void VideoWidget::updateDropHint() {
    last_drop_hint_update_ = std::chrono::steady_clock::now();
    QString label;
    std::optional<QPointF> point;
    QColor color("#4BB0FF");
    const auto count = static_cast<qsizetype>(drag_paths_.size());
    if (target_drag_) {
        point.emplace(target_drag_->position.norm_x, target_drag_->position.norm_y);
        if (target_hint_ && !target_hint_->accepts_drop) {
            color = QColor("#F5A623");
            label = tr("⚠ 当前窗口不支持直接拖放 · 松手将保存至默认下载目录");
        } else if (target_hint_ && target_hint_->has_bounds) {
            const auto title = QString::fromStdString(target_hint_->title);
            label = title.isEmpty() ? tr("✓ 已选中目标界面 · 松手投递 %1 个文件").arg(count)
                                    : tr("✓ 已选中目标界面：%1 · 松手投递 %2 个文件").arg(title).arg(count);
        } else if (dropBackend && dropBackend() == DndBackend::WaylandFallback) {
            label = tr("🎯 已锁定落点 · 请对准目标文件夹窗口空白处，松手自动粘贴 %1 个文件（未接收则存入下载目录）")
                .arg(count);
        } else {
            label = tr("松手投递 %1 个文件到远程落点").arg(count);
        }
    } else if (count > 0) {
        label = tr("松手发送 %1 个文件到默认下载目录").arg(count);
    }
    if (drag_has_directories_) {
        if (!label.isEmpty()) label += tr(" · ");
        label += tr("暂不支持拖放目录");
    }
    if (label.isEmpty()) return;
    const auto bounds = dragTargetBounds();
    if (drop_scene_ && !drop_scene_->result && drop_scene_->label == label && drop_scene_->color == color &&
        drop_scene_->bounds == bounds && point && drop_scene_->point) {
        const auto delta = *point - *drop_scene_->point;
        const auto size = videoRect().size();
        if (std::hypot(delta.x() * size.width(), delta.y() * size.height()) < 1.0) return;
    }
    drop_timer_.stop();
    drop_scene_ = DropScene{std::move(label), point, bounds, color, std::nullopt};
    renderDropOverlay();
}

void VideoWidget::dragEnterEvent(QDragEnterEvent* event) {
    if (!onFileDrop || !event->possibleActions().testFlag(Qt::CopyAction)) return;
    clearDrag(true);
    auto urls = localFileUrls(event->mimeData());
    drag_paths_ = std::move(urls.files);
    drag_has_directories_ = urls.has_directories;
    if (drag_paths_.empty() && !drag_has_directories_) return;
    updateDrag(event->position());
    event->setDropAction(Qt::CopyAction);
    event->accept();
}

void VideoWidget::dragMoveEvent(QDragMoveEvent* event) {
    if (drag_paths_.empty() && !drag_has_directories_) {
        auto urls = localFileUrls(event->mimeData());
        drag_paths_ = std::move(urls.files);
        drag_has_directories_ = urls.has_directories;
        if (drag_paths_.empty() && !drag_has_directories_) return;
    }
    updateDrag(event->position());
    event->setDropAction(Qt::CopyAction);
    event->accept();
}

void VideoWidget::dragLeaveEvent(QDragLeaveEvent* event) {
    if (!drag_paths_.empty() || drag_has_directories_) clearDrag(true);
    event->accept();
}

void VideoWidget::dropEvent(QDropEvent* event) {
    if (drag_paths_.empty()) drag_paths_ = localFileUrls(event->mimeData()).files;
    updateDrag(event->position());
    if (!drag_paths_.empty() && onFileDrop) {
        onFileDrop(drag_paths_, target_drag_);
    }
    clearDrag(false);
    event->setDropAction(Qt::CopyAction);
    event->accept();
}

void VideoWidget::initializeGL() {
    initializeOpenGLFunctions();
    gl_ready_ = true;
    connect(context(), &QOpenGLContext::aboutToBeDestroyed, this, &VideoWidget::cleanup,
            Qt::DirectConnection);
    program_ = std::make_unique<QOpenGLShaderProgram>();
    if (!program_->addShaderFromSourceCode(QOpenGLShader::Vertex, vertexShader) ||
        !program_->addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentShader) ||
        !program_->link()) {
        qWarning().noquote() << "LanRemote: video shader error:" << program_->log();
        program_.reset();
        return;
    }
    if (!vertex_array_.create() || !vertices_.create()) {
        qWarning("LanRemote: could not allocate OpenGL video buffers");
        program_.reset();
        return;
    }
    QOpenGLVertexArrayObject::Binder binding(&vertex_array_);
    vertices_.bind();
    vertices_.allocate(quad.data(), sizeof(quad));
    program_->bind();
    program_->setAttributeBuffer(0, GL_FLOAT, 0, 2, 4 * sizeof(GLfloat));
    program_->setAttributeBuffer(1, GL_FLOAT, 2 * sizeof(GLfloat), 2, 4 * sizeof(GLfloat));
    program_->enableAttributeArray(0);
    program_->enableAttributeArray(1);
    program_->setUniformValue("planeY", 0);
    program_->setUniformValue("planeU", 1);
    program_->setUniformValue("planeV", 2);
    program_->release();
    vertices_.release();

    nearest_luma_ = false;
    glGenTextures(static_cast<GLsizei>(textures_.size()), textures_.data());
    // The shader declares three samplers even when some planes are unused.
    const GLubyte neutral = 128;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (const auto texture : textures_) {
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 1, 1, 0, GL_RED, GL_UNSIGNED_BYTE, &neutral);
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, 0);
    pending_upload_ = frame_.has_value();
}

void VideoWidget::cleanup() {
    if (!gl_ready_) {
        return;
    }
    makeCurrent();
    if (textures_[0] != 0) {
        glDeleteTextures(static_cast<GLsizei>(textures_.size()), textures_.data());
        textures_.fill(0);
    }
    for (auto& pbo : pbos_) {
        pbo.destroy();
    }
    pbo_sizes_.fill(0);
    next_pbo_ = 0;
    vertices_.destroy();
    vertex_array_.destroy();
    program_.reset();
    texture_width_ = 0;
    texture_height_ = 0;
    gl_ready_ = false;
    doneCurrent();
}

void VideoWidget::uploadFrame() {
    using Clock = PresentationStats::Clock;
    const auto start = presentation_.enabled ? Clock::now() : Clock::time_point{};
    const auto& frame = *frame_;
    const bool resize = texture_width_ != frame.width || texture_height_ != frame.height ||
                        texture_format_ != frame.format;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    auto& pbo = pbos_[next_pbo_];
    auto& capacity = pbo_sizes_[next_pbo_];
    if (!pbo.isCreated()) capacity = 0;
    next_pbo_ = (next_pbo_ + 1) % pbos_.size();
    bool staged = false;
    if (frame.data.size() <= static_cast<std::size_t>(std::numeric_limits<int>::max()) &&
        (pbo.isCreated() || pbo.create()) && pbo.bind()) {
        const auto bytes = static_cast<int>(frame.data.size());
        if (capacity != bytes) {
            pbo.setUsagePattern(QOpenGLBuffer::StreamDraw);
            pbo.allocate(bytes);
            capacity = bytes;
        }
        if (auto* mapped = pbo.mapRange(0, bytes, QOpenGLBuffer::RangeWrite | QOpenGLBuffer::RangeInvalidateBuffer)) {
            std::memcpy(mapped, frame.data.data(), frame.data.size());
            staged = pbo.unmap();
        }
        if (!staged) pbo.release();
    }
    const auto upload = [&](int index, GLint internal, GLenum external, int width, int height,
                            std::size_t offset) {
        glActiveTexture(GL_TEXTURE0 + index);
        glBindTexture(GL_TEXTURE_2D, textures_[index]);
        const auto* data = staged ? reinterpret_cast<const void*>(static_cast<std::uintptr_t>(offset))
                                  : frame.data.data() + offset;
        if (resize) {
            glTexImage2D(GL_TEXTURE_2D, 0, internal, width, height, 0, external, GL_UNSIGNED_BYTE, data);
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, external, GL_UNSIGNED_BYTE, data);
        }
    };
    if (frame.format == PixelFormat::BGRA) {
        upload(0, GL_RGBA8, GL_BGRA, frame.width, frame.height, 0);
    } else {
        const auto luma = static_cast<std::size_t>(frame.width) * frame.height;
        const int cw = frame.width / 2 + frame.width % 2;
        const int ch = frame.height / 2 + frame.height % 2;
        upload(0, GL_R8, GL_RED, frame.width, frame.height, 0);
        if (frame.format == PixelFormat::NV12) {
            upload(1, GL_RG8, GL_RG, cw, ch, luma);
        } else {
            upload(1, GL_R8, GL_RED, cw, ch, luma);
            upload(2, GL_R8, GL_RED, cw, ch, luma + static_cast<std::size_t>(cw) * ch);
        }
    }
    if (staged) pbo.release();
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glActiveTexture(GL_TEXTURE0);
    texture_width_ = frame.width;
    texture_height_ = frame.height;
    texture_format_ = frame.format;
    if (presentation_.enabled) {
        presentation_.uploadMs += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        ++presentation_.uploads;
    }
    pending_upload_ = false;
}

void VideoWidget::paintGL() {
    if (!gl_ready_) {
        return;
    }
    const auto dpr = devicePixelRatioF();
    glViewport(0, 0, qRound(width() * dpr), qRound(height() * dpr));
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!program_ || !frame_ || frame_->data.empty() || !isVisible() || (window() && window()->isMinimized())) {
        return;
    }
    if (pending_upload_) {
        uploadFrame();
    }

    const auto rect = videoRect();
    const int left = qRound(rect.left() * dpr);
    const int right = qRound(rect.right() * dpr);
    const int framebufferHeight = qRound(height() * dpr);
    const int bottom = framebufferHeight - qRound(rect.bottom() * dpr);
    const int top = framebufferHeight - qRound(rect.top() * dpr);
    const int viewportW = right - left;
    const int viewportH = top - bottom;
    glViewport(left, bottom, viewportW, viewportH);
    const bool exactPixels = viewportW == texture_width_ && viewportH == texture_height_;

    for (std::size_t i = 0; i < textures_.size(); ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, textures_[i]);
    }
    glActiveTexture(GL_TEXTURE0);
    if (nearest_luma_ != exactPixels) {
        const auto filter = exactPixels ? GL_NEAREST : GL_LINEAR;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        nearest_luma_ = exactPixels;
    }
    QOpenGLVertexArrayObject::Binder binding(&vertex_array_);
    program_->bind();
    program_->setUniformValue("sharpenLuma", !exactPixels);
    const int mode = frame_->format == PixelFormat::NV12 ? 0 : (frame_->format == PixelFormat::YUV420P ? 1 : 2);
    program_->setUniformValue("layoutMode", mode);
    const bool bt709 = frame_->color_matrix == ColorMatrix::Bt709 ||
        (frame_->color_matrix == ColorMatrix::Unknown && (frame_->height >= 720 || frame_->width >= 1280));
    program_->setUniformValue("bt709", bt709);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    program_->release();
    if (std::exchange(gl_present_pending_, false)) {
        const auto now = VideoFramePacer::Clock::now();
        if (presentation_.enabled) presentation_.presented("OpenGL", "pacer_dropped", now);
        pacer_.markPresented(now);
        schedulePacedPresent(now);
    }
}

bool VideoWidget::dispatchMouse(MouseEventKind kind, MouseButton button, QPointF point,
                                bool allow_outside, QPointF delta, bool pixel_scroll) {
    const auto rect = videoRect();
    if (!onMouse || rect.isEmpty() || (!allow_outside && !rect.contains(point))) {
        return false;
    }
    last_position_ = point;
    const auto x = static_cast<float>(std::clamp((point.x() - rect.left()) / rect.width(), 0.0, 1.0));
    const auto y = static_cast<float>(std::clamp((point.y() - rect.top()) / rect.height(), 0.0, 1.0));
    mouse_moves_.submit({display_id_, kind, x, y, button, static_cast<float>(delta.x()),
                         static_cast<float>(delta.y()), pixel_scroll}, MouseMoveCoalescer::Clock::now(),
                        [this](const MouseEvent& event) { onMouse(event); });
    scheduleMouseFlush();
    return true;
}

void VideoWidget::cancelReverseProbe() {
    reverse_probe_timer_.stop();
    const auto drag = std::exchange(reverse_probe_id_, {});
    if (!drag.empty() && onReverseCancel) onReverseCancel(drag);
}

bool VideoWidget::takeReverseOffer(std::string_view drag) {
    if (reverse_probe_id_ != drag || !reverse_probe_timer_.isActive()) return false;
    if (std::chrono::steady_clock::now() >= reverse_probe_deadline_) {
        cancelReverseProbe();
        return false;
    }
    reverse_probe_timer_.stop();
    reverse_probe_id_.clear();
    return true;
}

void VideoWidget::acknowledgeReverseHandoff() {
    reverse_handoff_ = true;
    pressed_buttons_.erase(MouseButton::Left);
    releaseInput();
}

void VideoWidget::trackReverseGesture(const QMouseEvent& event) {
    if (reverse_attempted_ || !event.buttons().testFlag(Qt::LeftButton) ||
        !pressed_buttons_.contains(MouseButton::Left)) return;
    const auto point = event.position();
    const auto video = videoRect();
    if (video.contains(point)) {
        if (reverse_inside_) reverse_distance_ += QLineF(*reverse_inside_, point).length();
        reverse_inside_ = point;
    } else {
        reverse_inside_.reset();
    }
    const double margin = dropBackend && dropBackend() == DndBackend::WaylandFallback ? 20.0 : 0.0;
    if (reverse_distance_ < 12 || QRectF(rect()).adjusted(-margin, -margin, margin, margin).contains(point) || video.isEmpty() ||
        !seamless_drops_ || !canReverseDrag || !canReverseDrag() || !onReverseProbe) return;
    reverse_attempted_ = true;
    flushMouse();
    DragReverseProbe probe{generateRandomHex(16), {display_id_,
        std::clamp((point.x() - video.left()) / video.width(), 0.0, 1.0),
        std::clamp((point.y() - video.top()) / video.height(), 0.0, 1.0)}};
    if (onReverseProbe(probe)) {
        reverse_probe_id_ = std::move(probe.drag_id);
        reverse_probe_deadline_ = std::chrono::steady_clock::now() + reverseDragProbeTimeout;
        reverse_probe_timer_.start(reverseDragProbeTimeout);
    }
}

void VideoWidget::mouseMoveEvent(QMouseEvent* event) {
    reconcileModifiers(event->modifiers());
    cursor_position_ = event->position();
    updateLocalCursor();
    if (reverse_handoff_ && event->buttons().testFlag(Qt::LeftButton)) {
        event->accept();
        return;
    }
    reverse_handoff_ = false;
    const bool sent = dispatchMouse(MouseEventKind::Move, MouseButton::None, event->position(), !pressed_buttons_.empty());
    trackReverseGesture(*event);
    if (sent) {
        event->accept();
    } else {
        event->ignore();
    }
}

void VideoWidget::mousePressEvent(QMouseEvent* event) {
    reconcileModifiers(event->modifiers());
    const auto button = fromQtButton(event->button());
    if (button != MouseButton::None && dispatchMouse(MouseEventKind::ButtonDown, button, event->position(), false)) {
        pressed_buttons_.insert(button);
        if (button == MouseButton::Left) {
            cancelReverseProbe();
            reverse_handoff_ = false;
            reverse_attempted_ = false;
            reverse_distance_ = 0;
            reverse_inside_ = event->position();
        }
        setFocus(Qt::MouseFocusReason);
        event->accept();
    } else {
        event->ignore();
    }
}

void VideoWidget::mouseDoubleClickEvent(QMouseEvent* event) { mousePressEvent(event); }

void VideoWidget::mouseReleaseEvent(QMouseEvent* event) {
    reconcileModifiers(event->modifiers());
    const auto button = fromQtButton(event->button());
    if (button == MouseButton::Left) {
        reverse_handoff_ = false;
        reverse_inside_.reset();
    }
    if (pressed_buttons_.erase(button) != 0) {
        dispatchMouse(MouseEventKind::ButtonUp, button, event->position(), true);
        event->accept();
    } else {
        event->ignore();
    }
}

void VideoWidget::wheelEvent(QWheelEvent* event) {
    reconcileModifiers(event->modifiers());
    const bool pixel = !event->pixelDelta().isNull();
    QPointF delta = pixel ? QPointF(event->pixelDelta()) : QPointF(event->angleDelta()) / 120.0;
    if (reverse_scroll_) {
        delta.setY(-delta.y());
    }
    if (!delta.isNull() && dispatchMouse(MouseEventKind::Scroll, MouseButton::None, event->position(),
                                         false, delta, pixel)) {
        event->accept();
    } else {
        event->ignore();
    }
}

bool VideoWidget::event(QEvent* event) {
    if (event->type() == QEvent::WindowDeactivate) {
        releaseInput();
        cursor_active_ = false;
        updateLocalCursor();
    } else if (event->type() == QEvent::WindowActivate) {
        reconcileModifiers(QGuiApplication::queryKeyboardModifiers());
        cursor_active_ = hasFocus();
        updateLocalCursor();
    }
    if (event->type() == QEvent::ShortcutOverride && hasFocus()) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (keyUsage(*key)) {
            key->accept();
            return true;
        }
    } else if (event->type() == QEvent::KeyPress && hasFocus()) {
        // QWidget normally reserves Tab and Shift-Tab for focus navigation.
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Tab || key->key() == Qt::Key_Backtab) {
            dispatchKey(key, true);
            return key->isAccepted();
        }
    }
    return QOpenGLWidget::event(event);
}

void VideoWidget::flushMouse() {
    mouse_flush_.stop();
    mouse_moves_.flush(MouseMoveCoalescer::Clock::now(), [this](const MouseEvent& event) {
        if (onMouse) {
            onMouse(event);
        }
    });
}

void VideoWidget::scheduleMouseFlush() {
    if (const auto due = mouse_moves_.deadline()) {
        const auto delay = std::chrono::ceil<std::chrono::milliseconds>(*due - MouseMoveCoalescer::Clock::now());
        mouse_flush_.start(std::max(delay, std::chrono::milliseconds{1}));
    } else {
        mouse_flush_.stop();
    }
}

void VideoWidget::reconcileModifiers(Qt::KeyboardModifiers actual, std::optional<std::uint16_t> ignoreUsage) {
    const auto first = pressed_keys_.lower_bound(hid::LeftCtrl);
    if (first == pressed_keys_.end() || *first > hid::RightMeta) return;
    // Qt exposes groups, not sides. Keep both sides while the group is down.
    const auto left = modifierMask({}, actual, 0);
    const auto mask = static_cast<std::uint8_t>(left | (left << 4));
    for (auto it = first; it != pressed_keys_.end() && *it <= hid::RightMeta;) {
        if (*it != ignoreUsage && !(mask & (1u << (*it - hid::LeftCtrl)))) {
            it = pressed_keys_.erase(it);
        } else {
            ++it;
        }
    }
    const auto releases = key_tracker_.reconcileModifiers(mask, ignoreUsage);
    if (!releases.empty()) flushMouse();
    if (onKey) {
        for (const auto& key : releases) onKey(key);
    }
}

void VideoWidget::dispatchKey(QKeyEvent* event, bool down) {
    flushMouse();
    const auto usage = keyUsage(*event);
    reconcileModifiers(event->modifiers(), usage);
    if (!onKey || !usage || !frame_) {
        event->ignore();
        return;
    }
    event->accept();
    if (event->isAutoRepeat() && (!down || !pressed_keys_.contains(*usage))) {
        return;
    }
    if (down) {
        pressed_keys_.insert(*usage);
    } else if (pressed_keys_.erase(*usage) == 0) {
        return;
    }
    const KeyEvent physical{*usage, down, modifierMask(pressed_keys_, event->modifiers(), *usage)};
    for (const auto& translated : key_tracker_.process(physical)) {
        onKey(translated);
    }
}

void VideoWidget::keyPressEvent(QKeyEvent* event) { dispatchKey(event, true); }
void VideoWidget::keyReleaseEvent(QKeyEvent* event) { dispatchKey(event, false); }

void VideoWidget::releaseInput() {
    flushMouse();
    for (const auto button : pressed_buttons_) {
        dispatchMouse(MouseEventKind::ButtonUp, button, last_position_, true);
    }
    pressed_buttons_.clear();
    const auto releases = key_tracker_.releaseAll();
    pressed_keys_.clear();
    if (onKey) {
        for (const auto& release : releases) {
            onKey(release);
        }
    }
}

void VideoWidget::setShortcutMapping(OsType local, OsType remote, bool enabled) {
    flushMouse();
    const auto releases = key_tracker_.configure(local, remote, enabled);
    pressed_keys_.clear();
    if (onKey) {
        for (const auto& release : releases) {
            onKey(release);
        }
    }
}

void VideoWidget::enterEvent(QEnterEvent* event) {
    reconcileModifiers(QGuiApplication::queryKeyboardModifiers());
    cursor_position_ = event->position();
    updateLocalCursor();
    QOpenGLWidget::enterEvent(event);
}

void VideoWidget::leaveEvent(QEvent* event) {
    cursor_position_.reset();
    updateLocalCursor();
    QOpenGLWidget::leaveEvent(event);
}

void VideoWidget::resizeEvent(QResizeEvent* event) {
    QOpenGLWidget::resizeEvent(event);
#ifdef Q_OS_MACOS
    if (frame_ && frame_->macos_pixel_buffer) refreshCurrentFrame();
#endif
    positionDropHint();
    if (cursor_position_) {
        cursor_position_ = mapFromGlobal(QCursor::pos());
        updateLocalCursor();
    }
}

void VideoWidget::showEvent(QShowEvent* event) {
    QOpenGLWidget::showEvent(event);
    QObject::disconnect(window_state_changed_);
    if (auto* handle = window()->windowHandle()) {
        window_state_changed_ = connect(handle, &QWindow::windowStateChanged, this, [this](Qt::WindowState state) {
            if (state == Qt::WindowMinimized) suspendPresentation();
            else refreshCurrentFrame();
        });
#ifdef Q_OS_MACOS
        QObject::disconnect(screen_changed_);
        screen_changed_ = connect(handle, &QWindow::screenChanged, this, [this](QScreen*) {
            if (metal_) metal_->updateDisplayScreen();
            refreshCurrentFrame();
        });
#endif
    }
#ifdef Q_OS_MACOS
    if (metal_) metal_->updateDisplayScreen();
#endif
    refreshCurrentFrame();
}

void VideoWidget::hideEvent(QHideEvent* event) {
    suspendPresentation();
    cancelReverseProbe();
    clearDrag(true);
    cursor_position_.reset();
    updateLocalCursor();
    QOpenGLWidget::hideEvent(event);
}

void VideoWidget::focusInEvent(QFocusEvent* event) {
    QOpenGLWidget::focusInEvent(event);
    cursor_active_ = true;
    updateLocalCursor();
}

void VideoWidget::focusOutEvent(QFocusEvent* event) {
    cursor_active_ = false;
    updateLocalCursor();
    releaseInput();
    QOpenGLWidget::focusOutEvent(event);
}

} // namespace lanremote
