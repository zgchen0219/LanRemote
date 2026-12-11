#pragma once

#include "core/protocol.hpp"
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <QMainWindow>
#include <QPointer>
#include <QRectF>
#include <QStringList>


class QComboBox;
class QAction;
class QToolButton;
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
class RemoteFilesDialog;

class ViewerWindow final : public QMainWindow {
public:
    ViewerWindow(SessionViewer& session, QString peer_name, std::vector<DisplayInfo> displays,
                 QWidget* parent = nullptr);

    void setFrame(RawVideoFrame frame);
    void setCursorOffload(bool enabled, bool embedded);
    void setCursorShape(const CursorShape& shape);
    void setStats(const ViewerStats& stats);
    void refreshPrivacyCapabilities();
    void setPrivacyState(const PrivacyModeState& state);
    void setPrivacyPreferences(bool automatic, bool lock, bool mute);
    std::function<void(bool automatic, bool lock, bool mute)> onPrivacyPreferences;
    void setReconnecting(bool active, const QString& message = {});
    void setTransferProgress(const FileTransferProgress& progress);
    void setRemoteFileList(const FileListResponse& response);
    void showClipboardFilesSynced(std::size_t count);
    void showClipboardFilesTooLarge();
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
    void requestPrivacy(bool active);
    void sendFiles(const QStringList& paths);
    void sendDrop(const std::vector<std::filesystem::path>& paths, const std::optional<DragEnter>& target);

    SessionViewer& session_;
    VideoWidget* video_{};
    QComboBox* displays_{};
    QComboBox* bitrate_{};
    QComboBox* quality_{};
    QComboBox* resolution_{};
    QAction* cursor_action_{};
    QToolButton* privacy_button_{};
    QAction* privacy_audio_{};
    QAction* privacy_input_{};
    QAction* privacy_auto_{};
    QLabel* privacy_status_{};
    bool privacy_cooldown_{};
    bool privacy_request_pending_{};
    bool privacy_preferences_ready_{};
    bool privacy_reconnecting_{};
    bool cursor_offload_{};
    bool cursor_embedded_{true};
    QLabel* stats_{};
    QWidget* reconnecting_bar_{};
    QLabel* reconnecting_label_{};
    FileTransferPanel* transfers_{};
    QPointer<RemoteFilesDialog> remote_files_dialog_;
    std::string pending_target_drop_;
    DragPosition pending_drop_position_;
    std::optional<QRectF> pending_drop_bounds_;
    std::string reverse_drag_;
};

} // namespace lanremote
