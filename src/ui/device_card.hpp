#pragma once

#include "core/types.hpp"
#include "net/saved_devices.hpp"

#include <QFrame>
#include <QString>

#include <cstdint>
#include <functional>

class QPushButton;

namespace lanremote {

struct DeviceCardData {
    bool is_saved{false};
    QString saved_id;
    QString title;
    OsType os{OsType::Unknown};
    QString lan_host;
    std::uint16_t lan_port{17890};
    QString short_id;
    QString fingerprint;
    QString fingerprint_prefix;
    QString last_transport;
    QString ssh_alias;
    QString ssh_user;
    SavedConnectionMode mode{SavedConnectionMode::Auto};
    bool pinned{false};
    bool trusted{false};
    bool online_lan{false};
    QString live_lan_host;
    std::uint16_t live_lan_port{0};
    std::int64_t last_connected_at{0};
    bool busy{false};
};

class DeviceCard final : public QFrame {
public:
    explicit DeviceCard(const DeviceCardData& data, QWidget* parent = nullptr);

    std::function<void()> onConnect;
    std::function<void()> onConnectWithPin;
    std::function<void(SavedConnectionMode)> onConnectModeOverride;
    std::function<void(bool)> onTogglePin;
    std::function<void()> onEdit;
    std::function<void()> onConfigureSsh;
    std::function<void()> onOpenVsCodeSsh;
    std::function<void()> onCopyInfo;
    std::function<void()> onForgetTrust;
    std::function<void()> onRemove;
    std::function<void()> onSaveDiscovered;

protected:
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;

private:
    void showActionMenu(const QPoint& globalPos);

    DeviceCardData data_;
    QPushButton* connect_btn_{};
    QPushButton* menu_btn_{};
};

} // namespace lanremote
