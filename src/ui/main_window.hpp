#pragma once

#include "core/types.hpp"
#include "net/connection_arbiter.hpp"
#include "net/saved_devices.hpp"
#include "net/wan_config.hpp"

#include <QMainWindow>
#include <QPointer>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

class QDragEnterEvent;
class QDropEvent;
class QEvent;
class QFrame;
class QLabel;
class QCheckBox;
class QLineEdit;
class QMessageBox;
class QPushButton;
class QSystemTrayIcon;
class QTimer;
class QVBoxLayout;
class QWidget;

namespace lanremote {

class Discovery;
class IInputInjector;
class IDragDropBackend;
class IPermissionChecker;
class IPowerAssertion;
class IScreenCapturer;
class IPrivacyCurtain;
class SessionHost;
class SessionViewer;
class StatusDot;
class ToggleSwitch;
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
    void changeEvent(QEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    struct ViewerUiState;

    enum class DeviceFilter {
        All,
        Saved,
        Lan,
    };

    struct DiscoveredPeer {
        QString name;
        QString host;
        std::uint16_t port{17890};
        OsType os{OsType::Unknown};
        QString fingerprint_prefix;
        qint64 last_seen_ms{0};
    };

    struct PendingConnectMeta {
        std::string saved_device_id;
        QString suggested_name;
        OsType hinted_os{OsType::Unknown};
        std::string lan_host;
        std::uint16_t lan_port{0};
        std::string short_id;
        std::string expected_fingerprint;
    };

    void buildUi();
    void sendFilesToViewer(const std::vector<std::filesystem::path>& paths);
    void refreshPermission();
    void setupTray();
    void toggleHost(bool enabled);
    void probeLocalSsh();
    void probePrivacyStatus();
    void configureSsh(const std::string& deviceId);
    void openVsCodeSsh(const QString& alias);
    void toggleWanStandby(bool enabled);
    void setWanAllowPinPolicy(bool allowPin);
    void applyWanAccessPolicy();
    void selectThemeMode(int modeValue);
    void refreshThemeButtons();
    void updatePowerAssertion();
    void refreshWanStatus();
    void openWanSettingsDialog();
    void openDeviceEditorDialog(const std::optional<SavedDevice>& existing = std::nullopt);
    void promptPinAndConnect(const QString& title, const QString& subtitle,
                             std::function<void(const QString& pin)> onSubmit);
    void copyDeviceCard();
    void copyPin();
    void copyLanIp();
    void refreshPin();
    void restartDiscovery();
    void observeDevice(const DeviceInfo& device);
    void expireDevices();
    void setDeviceFilter(DeviceFilter filter);
    void rebuildDeviceList();
    std::optional<DiscoveredPeer> findLiveLanMatch(const SavedDevice& saved) const;
    void connectSavedDevice(const std::string& savedId,
                            std::optional<SavedConnectionMode> modeOverride = std::nullopt,
                            bool forcePinPrompt = false);
    void connectDiscoveredPeer(const DiscoveredPeer& peer, bool forcePinPrompt = false);
    void connectManual();
    void connectTarget(ConnectionTarget target, PendingConnectMeta meta, QString pin);
    void recordConnectedDevice(const PendingConnectMeta& meta,
                               const std::string& verifiedFingerprint,
                               const std::string& remoteHostName,
                               OsType remoteOs,
                               TransportKind transportKind,
                               const std::string& connectedLanHost,
                               std::uint16_t connectedLanPort);
    void rememberRecentPeer(const ConnectionTarget& target, const QString& name);
    void saveDevicesToDisk();
    void promptFingerprint(const std::shared_ptr<ViewerUiState>& state, QString fingerprint, QString name);
    void stopViewer(QString reason = {});
    void shutdown();

    std::unique_ptr<IScreenCapturer> capture_;
    std::unique_ptr<IPrivacyCurtain> privacy_curtain_;
    std::unique_ptr<IInputInjector> input_;
    std::unique_ptr<IPermissionChecker> permissions_;
    std::unique_ptr<IPowerAssertion> power_assertion_;
    std::unique_ptr<QtClipboard> clipboard_;
    std::unique_ptr<IDragDropBackend> drag_backend_;
    std::unique_ptr<TlsContext> identity_;
    std::unique_ptr<TrustStore> trust_;
    std::unique_ptr<WanConfigStore> wan_store_;
    std::unique_ptr<SavedDeviceStore> saved_store_;
    WanConfig wan_config_;
    std::vector<SavedDevice> saved_devices_;
    std::vector<DiscoveredPeer> discovered_peers_;
    std::unique_ptr<SessionHost> host_;
    std::unique_ptr<WanHostRuntime> wan_host_;
    std::unique_ptr<Discovery> discovery_;
    std::unique_ptr<SessionViewer> viewer_;
    std::shared_ptr<ViewerUiState> viewer_state_;
    std::jthread connect_worker_;
    std::jthread ssh_probe_;
    bool ssh_probe_running_{};
    std::jthread privacy_probe_;
    bool privacy_probe_running_{};
    QPointer<ViewerWindow> viewer_window_;
    QPointer<QMessageBox> trust_dialog_;
    QSystemTrayIcon* tray_{};

    QString local_name_;
    QString pin_;
    QString fingerprint_prefix_;
    QString local_short_id_;
    bool wan_allow_pin_mode_{false};
    DeviceFilter filter_{DeviceFilter::All};
    qint64 last_relative_refresh_ms_{0};

    // Left sidebar controls
    StatusDot* host_dot_{};
    QLabel* host_state_{};
    QCheckBox* ssh_enabled_{};
    QLabel* ssh_status_{};
    ToggleSwitch* host_enabled_{};
    QCheckBox* privacy_allowed_{};
    QLabel* privacy_status_{};
    QLabel* pin_label_{};
    QPushButton* copy_pin_btn_{};
    QPushButton* refresh_pin_{};
    QLabel* lan_ipv4_label_{};
    QPushButton* copy_ip_btn_{};
    QLabel* fingerprint_label_{};
    QPushButton* show_fingerprint_{};
    StatusDot* wan_dot_{};
    ToggleSwitch* wan_enabled_{};
    QPushButton* wan_settings_{};
    QLabel* wan_status_label_{};
    QLabel* wan_id_label_{};
    QPushButton* copy_card_{};
    QPushButton* policy_trusted_btn_{};
    QPushButton* policy_pin_btn_{};
    ToggleSwitch* prevent_sleep_{};
    QPushButton* host_send_files_{};
    QPushButton* theme_system_btn_{};
    QPushButton* theme_light_btn_{};
    QPushButton* theme_dark_btn_{};
    QVBoxLayout* sidebar_extra_layout_{};

    // Right workspace controls
    QFrame* permission_bar_{};
    QLabel* permission_text_{};
    QFrame* proxy_warning_bar_{};
    QLabel* proxy_warning_text_{};
    QLineEdit* address_{};
    QLineEdit* remote_pin_{};
    QPushButton* connect_manual_{};
    QPushButton* cancel_connection_{};
    QPushButton* tab_all_{};
    QPushButton* tab_saved_{};
    QPushButton* tab_lan_{};
    QLineEdit* search_input_{};
    QPushButton* add_device_btn_{};
    QWidget* device_list_container_{};
    QVBoxLayout* device_list_layout_{};

    void updateHostSendButton();
    void updateClipboardSessionState();
    QTimer* portal_status_{};
    bool host_session_active_{};
    bool closing_{};
    bool applying_theme_{};
};

} // namespace lanremote
