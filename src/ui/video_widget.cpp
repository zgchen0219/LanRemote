#include "ui/video_widget.hpp"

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
#include <QMouseEvent>
#include <QOpenGLContext>
#include <QOpenGLShaderProgram>
#include <QSurfaceFormat>
#include <QWheelEvent>
#include <QtMath>

#include <algorithm>
#include <array>
#include <utility>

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
void main() {
    if (layoutMode == 2) {
        color = vec4(texture(planeY, uv).rgb, 1.0);
        return;
    }
    float y = (texture(planeY, uv).r - 16.0 / 255.0) * 255.0 / 219.0;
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

VideoWidget::VideoWidget(QWidget* parent) : QOpenGLWidget(parent) {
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
}

VideoWidget::~VideoWidget() {
    if (context()) {
        QObject::disconnect(context(), nullptr, this, nullptr);
        cleanup();
    }
}

void VideoWidget::setFrame(RawVideoFrame frame) {
    if (frame.width <= 0 || frame.height <= 0 ||
        frame.data.size() != packedSize(frame.width, frame.height, frame.format)) {
        return;
    }
    frame_ = std::move(frame);
    pending_upload_ = true;
    updateLocalCursor();
    update();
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
        releaseInput();
        display_id_ = id;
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
    vertices_.destroy();
    vertex_array_.destroy();
    program_.reset();
    texture_width_ = 0;
    texture_height_ = 0;
    gl_ready_ = false;
    doneCurrent();
}

void VideoWidget::uploadFrame() {
    const auto& frame = *frame_;
    const bool resize = texture_width_ != frame.width || texture_height_ != frame.height ||
                        texture_format_ != frame.format;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    const auto upload = [&](int index, GLint internal, GLenum external, int width, int height,
                            std::size_t offset) {
        glActiveTexture(GL_TEXTURE0 + index);
        glBindTexture(GL_TEXTURE_2D, textures_[index]);
        const auto* data = frame.data.data() + offset;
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
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glActiveTexture(GL_TEXTURE0);
    texture_width_ = frame.width;
    texture_height_ = frame.height;
    texture_format_ = frame.format;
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
    if (!program_ || !frame_) {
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
    glViewport(left, bottom, right - left, top - bottom);

    for (std::size_t i = 0; i < textures_.size(); ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, textures_[i]);
    }
    glActiveTexture(GL_TEXTURE0);
    QOpenGLVertexArrayObject::Binder binding(&vertex_array_);
    program_->bind();
    const int mode = frame_->format == PixelFormat::NV12 ? 0 : (frame_->format == PixelFormat::YUV420P ? 1 : 2);
    program_->setUniformValue("layoutMode", mode);
    const bool bt709 = frame_->color_matrix == ColorMatrix::Bt709 ||
        (frame_->color_matrix == ColorMatrix::Unknown && (frame_->height >= 720 || frame_->width >= 1280));
    program_->setUniformValue("bt709", bt709);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    program_->release();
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

void VideoWidget::mouseMoveEvent(QMouseEvent* event) {
    cursor_position_ = event->position();
    updateLocalCursor();
    if (dispatchMouse(MouseEventKind::Move, MouseButton::None, event->position(), !pressed_buttons_.empty())) {
        event->accept();
    } else {
        event->ignore();
    }
}

void VideoWidget::mousePressEvent(QMouseEvent* event) {
    const auto button = fromQtButton(event->button());
    if (button != MouseButton::None && dispatchMouse(MouseEventKind::ButtonDown, button, event->position(), false)) {
        pressed_buttons_.insert(button);
        setFocus(Qt::MouseFocusReason);
        event->accept();
    } else {
        event->ignore();
    }
}

void VideoWidget::mouseDoubleClickEvent(QMouseEvent* event) { mousePressEvent(event); }

void VideoWidget::mouseReleaseEvent(QMouseEvent* event) {
    const auto button = fromQtButton(event->button());
    if (pressed_buttons_.erase(button) != 0) {
        dispatchMouse(MouseEventKind::ButtonUp, button, event->position(), true);
        event->accept();
    } else {
        event->ignore();
    }
}

void VideoWidget::wheelEvent(QWheelEvent* event) {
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
        cursor_active_ = false;
        updateLocalCursor();
    } else if (event->type() == QEvent::WindowActivate) {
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

void VideoWidget::dispatchKey(QKeyEvent* event, bool down) {
    flushMouse();
    const auto usage = keyUsage(*event);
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
    if (cursor_position_) {
        cursor_position_ = mapFromGlobal(QCursor::pos());
        updateLocalCursor();
    }
}

void VideoWidget::hideEvent(QHideEvent* event) {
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
