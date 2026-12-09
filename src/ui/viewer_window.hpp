#pragma once

#include "core/protocol.hpp"
#include <filesystem>

#include <QMainWindow>
#include <QRectF>
#include <QStringList>

#include <functional>
#include <optional>

class QComboBox;
class QAction;
class QDragEnterEvent;
class QDropEvent;
class QLabel;
class QWidget;

namespace lanremote {

struct ViewerStats;
struct FileTransferProgress;
class FileTransferPanel;
class SessionViewer;
class VideoWidget;

class ViewerWindow final : public QMainWindow {
public:
    ViewerWindow(SessionViewer& session, QString peer_name, std::vector<DisplayInfo> displays,
                 QWidget* parent = nullptr);

    void setFrame(RawVideoFrame frame);
    void setCursorOffload(bool enabled, bool embedded);
    void setCursorShape(const CursorShape& shape);
    void setStats(const ViewerStats& stats);
    void setReconnecting(bool active, const QString& message = {});
    void setTransferProgress(const FileTransferProgress& progress);
    void setDragTargetHint(const DragTargetHint& hint);
    void setDragFeedback(const DragFeedback& feedback);
    void handleReverseOffer(const DragReverseOffer& offer);
    std::function<void()> onClose;
    std::function<void()> onActivated;
    std::function<void()> onClipboardEnabled;

protected:
    bool event(QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    void selectDisplay();
    void sendFiles(const QStringList& paths);
    void sendDrop(const std::vector<std::filesystem::path>& paths, const std::optional<DragEnter>& target);

    SessionViewer& session_;
    VideoWidget* video_{};
    QComboBox* displays_{};
    QComboBox* bitrate_{};
    QComboBox* resolution_{};
    QAction* cursor_action_{};
    bool cursor_offload_{};
    bool cursor_embedded_{true};
    QLabel* stats_{};
    QWidget* reconnecting_bar_{};
    QLabel* reconnecting_label_{};
    FileTransferPanel* transfers_{};
    std::string pending_target_drop_;
    DragPosition pending_drop_position_;
    std::optional<QRectF> pending_drop_bounds_;
    std::string reverse_drag_;
};

} // namespace lanremote
