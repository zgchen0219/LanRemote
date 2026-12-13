#pragma once

#include "core/office_keys.hpp"
#include "core/cursor_visibility.hpp"
#include "core/frame_pacer.hpp"
#include "ui/presentation_stats.hpp"
#include <QCursor>
#include <QColor>
#include <QElapsedTimer>
#include <Qt>
#include "core/mouse_coalescer.hpp"
#include <QTimer>
#include "core/protocol.hpp"

#include <QMetaObject>
#include <QOpenGLBuffer>
#include <QOpenGLFunctions>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLWidget>
#include <QPointF>
#include <QRectF>
#include <QString>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

class QOpenGLShaderProgram;
class QDragEnterEvent;
class QDragLeaveEvent;
class QDragMoveEvent;
class QDropEvent;
class QMimeData;

namespace lanremote {

#ifdef Q_OS_MACOS
class MetalVideoSurface;
#endif

class VideoWidget final : public QOpenGLWidget, protected QOpenGLFunctions {
public:
    explicit VideoWidget(QWidget* parent = nullptr);
    ~VideoWidget() override;

    void setFrame(RawVideoFrame frame);
    void setHideLocalCursor(bool enabled);
    void setCursorOffload(bool enabled, bool embedded);
    void setCursorShape(const CursorShape& shape);
    void setDisplay(std::uint32_t id);
    std::uint32_t displayId() const { return display_id_; }
    void setDragTargetHint(const DragTargetHint& hint);
    std::optional<QRectF> dragTargetBounds() const;
    void showDropResultOverlay(const QPointF& normPoint, const std::optional<QRectF>& normBounds,
                               DragResult result, const QString& label);
    void hideDropOverlay();
    void releaseInput();
    void setShortcutMapping(OsType local, OsType remote, bool enabled);
    void setReverseScroll(bool enabled) { reverse_scroll_ = enabled; }
    std::function<void(const MouseEvent&)> onMouse;
    std::function<void(const KeyEvent&)> onKey;
    std::function<bool()> canDropToTarget;
    std::function<bool()> canReverseDrag;
    std::function<bool(const DragReverseProbe&)> onReverseProbe;
    std::function<void(std::string_view)> onReverseCancel;
    bool takeReverseOffer(std::string_view drag);
    void acknowledgeReverseHandoff();
    std::function<DndBackend()> dropBackend;
    std::function<bool(const DragMessage&)> onDrag;
    std::function<void(const std::vector<std::filesystem::path>&, const std::optional<DragEnter>&)> onFileDrop;
    void setSeamlessDropsEnabled(bool enabled);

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
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void focusInEvent(QFocusEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dragLeaveEvent(QDragLeaveEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    bool presentFrame();
    void storeFrame(RawVideoFrame frame);
    void refreshCurrentFrame();
    void suspendPresentation();
    void applyFrame(RawVideoFrame frame, VideoFramePacer::Clock::time_point now);
    void drainPacedFrames();
    void schedulePacedPresent(VideoFramePacer::Clock::time_point now);
    std::chrono::microseconds displayRefreshInterval() const;
    void renderDropOverlay();
    void discardDropHint();
    void reconcileModifiers(Qt::KeyboardModifiers actual, std::optional<std::uint16_t> ignoreUsage = std::nullopt);
#ifdef Q_OS_MACOS
    void ensureMetalSurface();
    std::unique_ptr<MetalVideoSurface> metal_;
    FrameBufferPool fallbackBuffers_;
    bool metalFailed_{};
    bool metal_presenting_{};
    QMetaObject::Connection screen_changed_;
#endif
    QRectF videoRect() const;
    void updateLocalCursor(bool shapeChanged = false);
    void cleanup();
    void uploadFrame();
    bool dispatchMouse(MouseEventKind kind, MouseButton button, QPointF point,
                       bool allow_outside, QPointF delta = {}, bool pixel_scroll = false);
    void flushMouse();
    void scheduleMouseFlush();
    void dispatchKey(QKeyEvent* event, bool down);
    void updateDrag(QPointF point);
    void clearDrag(bool leave);
    void updateDropHint();
    void positionDropHint();
    void trackReverseGesture(const QMouseEvent& event);
    void cancelReverseProbe();

    std::optional<RawVideoFrame> frame_;
    VideoFramePacer pacer_;
    PresentationStats presentation_;
    QTimer present_timer_;
    QMetaObject::Connection window_state_changed_;
    std::unique_ptr<QOpenGLShaderProgram> program_;
    QOpenGLBuffer vertices_{QOpenGLBuffer::VertexBuffer};
    QOpenGLVertexArrayObject vertex_array_;
    std::array<QOpenGLBuffer, 2> pbos_{QOpenGLBuffer(QOpenGLBuffer::PixelUnpackBuffer),
                                      QOpenGLBuffer(QOpenGLBuffer::PixelUnpackBuffer)};
    std::array<int, 2> pbo_sizes_{0, 0};
    std::size_t next_pbo_{};
    std::array<GLuint, 3> textures_{};
    int texture_width_{};
    int texture_height_{};
    PixelFormat texture_format_{};
    bool pending_upload_{};
    bool gl_present_pending_{false};
    bool gl_ready_{};
    bool nearest_luma_{};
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
    bool seamless_drops_{true};
    bool drag_has_directories_{};
    std::vector<std::filesystem::path> drag_paths_;
    std::optional<DragEnter> target_drag_;
    std::optional<DragTargetHint> target_hint_;
    struct DropScene {
        QString label;
        std::optional<QPointF> point;
        std::optional<QRectF> bounds;
        QColor color;
        std::optional<DragResult> result;
        double opacity{1.0};
    };
    std::optional<DropScene> drop_scene_;
    QTimer drop_timer_;
    QElapsedTimer drop_elapsed_;
    std::chrono::steady_clock::time_point last_drop_hint_update_{};
    std::chrono::steady_clock::time_point last_drag_move_;
    QWidget* drop_hint_{};
    QTimer reverse_probe_timer_;
    std::optional<QPointF> reverse_inside_;
    double reverse_distance_{};
    bool reverse_attempted_{};
    bool reverse_handoff_{};
    std::string reverse_probe_id_;
    std::chrono::steady_clock::time_point reverse_probe_deadline_;
};

} // namespace lanremote
