#pragma once

#include "core/office_keys.hpp"
#include "core/cursor_visibility.hpp"
#include <QCursor>
#include "core/mouse_coalescer.hpp"
#include <QTimer>
#include "core/types.hpp"

#include <QOpenGLBuffer>
#include <QOpenGLFunctions>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLWidget>
#include <QRectF>

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <set>

class QOpenGLShaderProgram;

namespace lanremote {

class VideoWidget final : public QOpenGLWidget, protected QOpenGLFunctions {
public:
    explicit VideoWidget(QWidget* parent = nullptr);
    ~VideoWidget() override;

    void setFrame(RawVideoFrame frame);
    void setHideLocalCursor(bool enabled);
    void setCursorOffload(bool enabled, bool embedded);
    void setCursorShape(const CursorShape& shape);
    void setDisplay(std::uint32_t id);
    void releaseInput();
    void setShortcutMapping(OsType local, OsType remote, bool enabled);
    void setReverseScroll(bool enabled) { reverse_scroll_ = enabled; }
    std::function<void(const MouseEvent&)> onMouse;
    std::function<void(const KeyEvent&)> onKey;

protected:
    void initializeGL() override;
    void paintGL() override;
    bool event(QEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void focusInEvent(QFocusEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;

private:
    QRectF videoRect() const;
    void updateLocalCursor(bool shapeChanged = false);
    void cleanup();
    void uploadFrame();
    bool dispatchMouse(MouseEventKind kind, MouseButton button, QPointF point,
                       bool allow_outside, QPointF delta = {}, bool pixel_scroll = false);
    void flushMouse();
    void scheduleMouseFlush();
    void dispatchKey(QKeyEvent* event, bool down);

    std::optional<RawVideoFrame> frame_;
    std::unique_ptr<QOpenGLShaderProgram> program_;
    QOpenGLBuffer vertices_{QOpenGLBuffer::VertexBuffer};
    QOpenGLVertexArrayObject vertex_array_;
    std::array<GLuint, 3> textures_{};
    int texture_width_{};
    int texture_height_{};
    PixelFormat texture_format_{};
    bool pending_upload_{};
    bool gl_ready_{};
    std::uint32_t display_id_{};
    std::set<MouseButton> pressed_buttons_;
    std::set<std::uint16_t> pressed_keys_;
    OfficeKeyTracker key_tracker_;
    bool reverse_scroll_{};
    MouseMoveCoalescer mouse_moves_;
    QTimer mouse_flush_;
    QPointF last_position_;
    std::optional<QPointF> cursor_position_;
    bool hide_local_cursor_{true};
    bool cursor_offload_{};
    bool cursor_embedded_{true};
    bool remote_cursor_visible_{true};
    std::optional<QCursor> remote_cursor_;
    CursorVisibility cursor_visibility_{CursorVisibility::UseLocalDefault};
    bool cursor_active_{true};
};

} // namespace lanremote
