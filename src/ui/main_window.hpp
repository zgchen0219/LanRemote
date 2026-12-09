#pragma once

#include "core/types.hpp"
#include "net/connection_arbiter.hpp"
#include "net/wan_config.hpp"

#include <QMainWindow>
#include <QPointer>

#include <filesystem>
#include <memory>
#include <thread>
#include <vector>

class QCheckBox;
class QDragEnterEvent;
class QDropEvent;
class QLabel;
class QLineEdit;
class QMessageBox;
class QPushButton;
class QTableWidget;
class QSystemTrayIcon;
class QWidget;

namespace lanremote {

class Discovery;
class IInputInjector;
class IDragDropBackend;
class IPermissionChecker;
class IPowerAssertion;
class IScreenCapturer;
class SessionHost;
class SessionViewer;
class QtClipboard;
class TlsContext;
class TrustStore;
class ViewerWindow;
class WanDialContext;
class WanHostRuntime;

class MainWindow final : public QMainWindow {
public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

protected:
    void closeEvent(QCloseEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    struct ViewerUiState;

    void sendFilesToViewer(const std::vector<std::filesystem::path>& paths);
    void refreshPermission();
    void setupTray();
    void toggleHost(bool enabled);
    void toggleWanStandby(bool enabled);
    void applyWanAccessPolicy();
    void updatePowerAssertion();
    void refreshWanStatus();
    void openWanSettingsDialog();
    void copyDeviceCard();
    void refreshPin();
    void restartDiscovery();
    void observeDevice(const DeviceInfo& device);
    void expireDevices();
    void connectSelected();
    void connectManual();
    void connectTarget(ConnectionTarget target, QString name, QString pin);
    void rememberRecentPeer(const ConnectionTarget& target, const QString& name);
    void promptFingerprint(const std::shared_ptr<ViewerUiState>& state, QString fingerprint, QString name);
    void stopViewer(QString reason = {});
    void shutdown();

    std::unique_ptr<IScreenCapturer> capture_;
    std::unique_ptr<IInputInjector> input_;
    std::unique_ptr<IPermissionChecker> permissions_;
    std::unique_ptr<IPowerAssertion> power_assertion_;
    std::unique_ptr<QtClipboard> clipboard_;
    std::unique_ptr<IDragDropBackend> drag_backend_;
    std::unique_ptr<TlsContext> identity_;
    std::unique_ptr<TrustStore> trust_;
    std::unique_ptr<WanConfigStore> wan_store_;
    WanConfig wan_config_;
    std::unique_ptr<SessionHost> host_;
    std::unique_ptr<WanHostRuntime> wan_host_;
    std::unique_ptr<Discovery> discovery_;
    std::unique_ptr<SessionViewer> viewer_;
    std::shared_ptr<ViewerUiState> viewer_state_;
    std::jthread connect_worker_;
    QPointer<ViewerWindow> viewer_window_;
    QPointer<QMessageBox> trust_dialog_;
    QSystemTrayIcon* tray_{};

    QString local_name_;
    QString pin_;
    QString fingerprint_prefix_;
    QString local_short_id_;
    QWidget* permission_bar_{};
    QLabel* permission_text_{};
    QWidget* proxy_warning_bar_{};
    QLabel* proxy_warning_text_{};
    QLabel* host_state_{};
    QPushButton* host_send_files_{};
    QLabel* pin_label_{};
    QLabel* port_label_{};
    QLabel* lan_ipv4_label_{};
    QLabel* fingerprint_label_{};
    QLabel* wan_id_label_{};
    QLabel* wan_status_label_{};
    QCheckBox* host_enabled_{};
    QCheckBox* wan_enabled_{};
    QCheckBox* wan_trusted_only_{};
    QCheckBox* wan_allow_pin_{};
    QCheckBox* prevent_sleep_{};
    QPushButton* copy_card_{};
    QPushButton* wan_settings_{};
    QPushButton* refresh_pin_{};
    QTableWidget* devices_{};
    QPushButton* connect_selected_{};
    QPushButton* connect_manual_{};
    QPushButton* cancel_connection_{};
    QLineEdit* address_{};
    QLineEdit* remote_pin_{};
    bool closing_{};
};

} // namespace lanremote
