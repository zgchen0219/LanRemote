#include "ui/main_window.hpp"

#include "core/file_transfer.hpp"
#include "core/protocol.hpp"
#include "core/session_host.hpp"
#include "core/session_viewer.hpp"
#include "net/discovery.hpp"
#include "net/network_utils.hpp"
#include "net/tls_context.hpp"
#include "net/trust_store.hpp"
#include "net/wan_runtime.hpp"
#include "platform/factory.hpp"
#include "platform/interfaces.hpp"
#include "ui/clipboard_qt.hpp"
#include "ui/file_transfer_ui.hpp"
#include "ui/file_urls.hpp"
#include "ui/viewer_window.hpp"

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QDialog>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFile>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStatusBar>
#include <QStringList>
#include <QStyle>
#include <QSysInfo>
#include <QSystemTrayIcon>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace lanremote {
namespace {

constexpr std::uint16_t defaultPort = 17890;
constexpr auto deviceRole = Qt::UserRole;
constexpr auto hostRole = Qt::UserRole + 1;
constexpr auto portRole = Qt::UserRole + 2;
constexpr auto lastSeenRole = Qt::UserRole + 3;

constexpr auto localOs =
#ifdef Q_OS_MACOS
    OsType::MacOS;
#elif defined(Q_OS_LINUX)
    OsType::Linux;
#else
    OsType::Unknown;
#endif

QString text(const std::string& content) { return QString::fromStdString(content); }

QString connectionReason(const std::string& reason, bool connecting) {
    const auto detail = text(reason);
    const auto lower = detail.toLower();
    if (lower.contains(QStringLiteral("targetoffline"))) {
        return MainWindow::tr("目标离线");
    }
    if (lower.contains(QStringLiteral("wan access requires a trusted device")) ||
        lower.contains(QStringLiteral("trusted reconnect denied")) ||
        lower.contains(QStringLiteral("wan access is disabled"))) {
        return MainWindow::tr("被控端仅允许已信任设备公网接入");
    }
    if (lower.contains(QStringLiteral("pin temporarily locked"))) {
        return MainWindow::tr("PIN 连续输错已锁定");
    }
    if (lower.contains(QStringLiteral("proxyinterference"))) {
        return MainWindow::tr("检测到代理 TUN 可能拦截公网打洞");
    }
    if (lower.contains(QStringLiteral("signalunreachable"))) {
        return MainWindow::tr("无法连接信令 UDP 17891（可能被当前网络拦截）");
    }
    if (lower.contains(QStringLiteral("symmetricnatblocked"))) {
        return MainWindow::tr("双端对称 NAT 且无 IPv6 无法 P2P 直连（请确认信令服务端已升级并开启加密中继兜底）");
    }
    if (lower.contains(QStringLiteral("relaydisabled"))) {
        return MainWindow::tr("P2P 直连受阻，且信令服务器未启用加密中继兜底（请升级服务端或去掉 --relay-kbps 0）");
    }
    if (lower.contains(QStringLiteral("relaybusy"))) {
        return MainWindow::tr("P2P 直连受阻，且信令服务器加密中继并发数已满，请稍后再试");
    }
    if (lower.contains(QStringLiteral("ambiguousid"))) {
        return MainWindow::tr("短 ID 存在冲突，请粘贴完整设备名片（含完整指纹）连接。");
    }
    if (lower.contains(QStringLiteral("incorrect pin"))) {
        return MainWindow::tr("PIN 不正确，请使用被控端当前显示的六位 PIN。");
    }
    if (lower.contains(QStringLiteral("display")) || lower.contains(QStringLiteral("screen recording"))) {
        return MainWindow::tr("被控端没有可用画面，请检查屏幕录制权限。");
    }
    if (lower.contains(QStringLiteral("wanpunchtimeout")) ||
        lower.contains(QStringLiteral("wan punch timed out")) ||
        lower.contains(QStringLiteral("wan handshake timed out")) ||
        lower.contains(QStringLiteral("quic connection cancelled or timed out")) ||
        lower == QStringLiteral("timeout")) {
        return MainWindow::tr("公网连接超时，请确认双端「公网状态」均显示公网就绪，检查是否存在随机端口对称 NAT 或双端对称 NAT，并排查 UDP 防火墙或代理干扰。详情：%1")
            .arg(detail);
    }
    if (lower.contains(QStringLiteral("timed out")) || lower.contains(QStringLiteral("timeout")) ||
        lower.contains(QStringLiteral("refused")) || lower.contains(QStringLiteral("unreachable")) ||
        lower.contains(QStringLiteral("permission denied")) ||
        (connecting && lower.contains(QStringLiteral("unexpected session message")))) {
        return MainWindow::tr("连接失败，请核对被控端的局域网 IP、确认已开启主机模式，并检查两端防火墙是否放行 TCP 17890 或自定义端口。详情：%1")
            .arg(detail);
    }
    return connecting ? MainWindow::tr("连接失败 · %1").arg(detail)
                      : MainWindow::tr("连接结束 · %1").arg(detail);
}

QString natTypeLabel(signal::NatType nat) {
    switch (nat) {
    case signal::NatType::Open: return MainWindow::tr("公网直通");
    case signal::NatType::Cone: return MainWindow::tr("锥形 NAT");
    case signal::NatType::Symmetric: return MainWindow::tr("对称 NAT");
    case signal::NatType::Unknown: return MainWindow::tr("NAT 探测中");
    }
    return MainWindow::tr("未知 NAT");
}

QString localIpv4() {
    QStringList addresses;
    for (const auto& interface : localLanInterfaces(false)) {
        addresses.append(QString::fromStdString(interface.address));
    }
    addresses.removeDuplicates();
    return addresses.isEmpty() ? QStringLiteral("—") : addresses.join(QStringLiteral(" · "));
}

QString osLabel(OsType os) {
    switch (os) {
    case OsType::MacOS: return QStringLiteral("macOS");
    case OsType::Linux: return QStringLiteral("Linux");
    case OsType::Unknown: return QObject::tr("未知");
    }
    return QObject::tr("未知");
}

QLabel* valueLabel(QString value, QWidget* parent) {
    auto* label = new QLabel(std::move(value), parent);
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return label;
}

void configurePinField(QLineEdit& field) {
    field.setMaxLength(6);
    field.setEchoMode(QLineEdit::Password);
    field.setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("[0-9]{6}")), &field));
}

bool acceptablePin(const QLineEdit& field) {
    return field.text().isEmpty() || field.hasAcceptableInput();
}

qlonglong monotonicMilliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

QString groupFingerprint(const QString& fingerprint) {
    QStringList groups;
    for (qsizetype i = 0; i < fingerprint.size(); i += 8) {
        groups.append(fingerprint.mid(i, 8));
    }
    return groups.join(QLatin1Char(' '));
}

} // namespace

struct MainWindow::ViewerUiState {
    std::mutex mutex;
    std::condition_variable decided;
    std::optional<bool> accepted;
    bool remember{};
    bool cancelled{};
    std::optional<RawVideoFrame> latest_frame;
    std::optional<CursorShape> cursor;
    bool cursor_offload{};
    bool cursor_embedded{true};
    bool frame_posted{};
    std::map<std::string, FileTransferProgress> pending_progress;
    bool progress_posted{};
    std::shared_ptr<WanDialContext> active_wan_dial;
};

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent), capture_(createScreenCapturer()), input_(createInputInjector()),
      permissions_(createPermissionChecker()), power_assertion_(createPowerAssertion()),
      clipboard_(std::make_unique<QtClipboard>()), drag_backend_(createDragDropBackend(input_.get())),
      discovery_(std::make_unique<Discovery>()),
      local_name_(QSysInfo::machineHostName()), pin_(text(generatePin6())) {
    if (local_name_.isEmpty()) {
        local_name_ = QStringLiteral("LanRemote");
    }
    setWindowTitle(QStringLiteral("LanRemote"));
    resize(880, 720);
    setMinimumWidth(680);

    auto* content = new QWidget(this);
    setCentralWidget(content);
    auto* sections = new QVBoxLayout(content);
    sections->setContentsMargins(20, 18, 20, 14);
    sections->setSpacing(14);

    permission_bar_ = new QWidget(content);
    auto* permissions = new QHBoxLayout(permission_bar_);
    permissions->setContentsMargins(0, 0, 0, 0);
    permission_text_ = valueLabel({}, permission_bar_);
    permission_text_->setWordWrap(true);
    auto permissionFont = permission_text_->font();
    permissionFont.setBold(true);
    permission_text_->setFont(permissionFont);
    auto* open_settings = new QPushButton(usesWaylandPortal()
        ? tr("授权屏幕录制与远程控制") : tr("打开系统权限设置"), permission_bar_);
    auto* check_permissions = new QPushButton(tr("重新检测"), permission_bar_);
    permissions->addWidget(permission_text_, 1);
    permissions->addWidget(open_settings);
    permissions->addWidget(check_permissions);
    sections->addWidget(permission_bar_);
    connect(check_permissions, &QPushButton::clicked, this, [this] { refreshPermission(); });
    connect(open_settings, &QPushButton::clicked, this, [this] {
        if (!permissions_->canCaptureScreen()) {
            permissions_->requestScreenCapture();
        } else if (!permissions_->canInjectInput()) {
            permissions_->requestInputInjection();
        }
        refreshPermission();
    });

    if (usesWaylandPortal()) {
        auto* portal_status = new QTimer(this);
        portal_status->setInterval(750);
        connect(portal_status, &QTimer::timeout, this, [this] { refreshPermission(); });
        portal_status->start();
    }

    proxy_warning_bar_ = new QWidget(content);
    proxy_warning_bar_->setStyleSheet(QStringLiteral(
        "background-color: #FFF8DC; color: #5C4300; border: 1px solid #E5C158; border-radius: 4px;"));
    auto* proxy_layout = new QHBoxLayout(proxy_warning_bar_);
    proxy_layout->setContentsMargins(10, 6, 10, 6);
    proxy_warning_text_ = valueLabel(
        tr("检测到代理 TUN（如 Clash）可能拦截公网打洞：建议在「公网信令设置」中启用「公网直绑物理网卡绕过代理 TUN」，或在代理分流中放行信令 IP。"),
        proxy_warning_bar_);
    proxy_warning_text_->setWordWrap(true);
    auto* open_wan_cfg = new QPushButton(tr("公网信令设置…"), proxy_warning_bar_);
    proxy_layout->addWidget(proxy_warning_text_, 1);
    proxy_layout->addWidget(open_wan_cfg);
    proxy_warning_bar_->hide();
    sections->addWidget(proxy_warning_bar_);
    connect(open_wan_cfg, &QPushButton::clicked, this, [this] { openWanSettingsDialog(); });

    auto* local = new QGroupBox(tr("本机被控"), content);
    auto* local_layout = new QGridLayout(local);
    host_enabled_ = new QCheckBox(tr("启用 Host"), local);
    host_enabled_->setChecked(true);
    host_state_ = valueLabel(tr("正在启动"), local);
    auto* host_controls = new QHBoxLayout;
    host_controls->addWidget(host_state_, 1);
    host_controls->addWidget(host_enabled_);
    local_layout->addLayout(host_controls, 0, 0, 1, 4);

    const auto add_value = [&](QString label, QLabel* value, int row, int column) {
        auto* caption = new QLabel(std::move(label), local);
        local_layout->addWidget(caption, row, column);
        local_layout->addWidget(value, row, column + 1);
    };
    add_value(tr("本机名称"), valueLabel(local_name_, local), 1, 0);
    port_label_ = valueLabel(QStringLiteral("—"), local);
    add_value(tr("监听端口"), port_label_, 1, 2);
    lan_ipv4_label_ = valueLabel(localIpv4(), local);
    add_value(tr("局域网 IPv4"), lan_ipv4_label_, 2, 0);
    fingerprint_label_ = valueLabel(QStringLiteral("—"), local);
    auto* certificate = new QHBoxLayout;
    auto* show_fingerprint = new QPushButton(tr("查看"), local);
    show_fingerprint->setAccessibleName(tr("查看完整证书指纹"));
    certificate->addWidget(fingerprint_label_);
    certificate->addWidget(show_fingerprint);
    certificate->addStretch();
    local_layout->addWidget(new QLabel(tr("证书指纹"), local), 2, 2);
    local_layout->addLayout(certificate, 2, 3);
    connect(show_fingerprint, &QPushButton::clicked, this, [this] {
        if (identity_) {
            try {
                QMessageBox box(QMessageBox::Information, tr("本机证书指纹"),
                    groupFingerprint(text(identity_->getCertFingerprintSha256())), QMessageBox::Ok, this);
                box.setTextFormat(Qt::PlainText);
                box.setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
                box.exec();
            } catch (const std::exception& error) {
                statusBar()->showMessage(tr("读取指纹失败 · %1").arg(text(error.what())), 6000);
            }
        }
    });

    pin_label_ = valueLabel(pin_, local);
    auto pin_font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    pin_font.setPointSize(29);
    pin_font.setBold(true);
    pin_label_->setFont(pin_font);
    add_value(tr("临时 PIN"), pin_label_, 3, 0);
    host_send_files_ = new QPushButton(tr("发送文件给控制端…"), local);
    host_send_files_->setEnabled(false);
    setAcceptDrops(true);
    connect(host_send_files_, &QPushButton::clicked, this, [this] {
        if (!host_ || !host_->hasActiveSession()) return;
        std::vector<std::filesystem::path> paths;
        for (const auto& name : QFileDialog::getOpenFileNames(this, tr("发送文件给控制端"))) {
            paths.emplace_back(QFile::encodeName(name).constData());
        }
        sendFilesToViewer(paths);
    });
    auto* hostSessionTimer = new QTimer(this);
    connect(hostSessionTimer, &QTimer::timeout, this, [this] {
        host_send_files_->setEnabled(!closing_ && host_ && host_->hasActiveSession());
    });
    hostSessionTimer->start(300);
    refresh_pin_ = new QPushButton(tr("刷新 PIN"), local);
    local_layout->addWidget(refresh_pin_, 3, 2, 1, 2, Qt::AlignRight);

    wan_enabled_ = new QCheckBox(tr("公网 P2P 待机"), local);
    wan_id_label_ = valueLabel(QStringLiteral("—"), local);
    auto id_font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    id_font.setBold(true);
    wan_id_label_->setFont(id_font);
    copy_card_ = new QPushButton(tr("复制设备名片（含完整指纹）"), local);
    wan_settings_ = new QPushButton(tr("公网信令设置…"), local);
    auto* wan_row = new QHBoxLayout;
    wan_row->addWidget(wan_enabled_);
    wan_row->addSpacing(8);
    wan_row->addWidget(new QLabel(tr("短 ID："), local));
    wan_row->addWidget(wan_id_label_);
    wan_row->addWidget(copy_card_);
    wan_row->addStretch();
    wan_row->addWidget(wan_settings_);
    local_layout->addLayout(wan_row, 4, 0, 1, 4);

    wan_status_label_ = valueLabel(tr("公网未启用"), local);
    local_layout->addWidget(new QLabel(tr("公网状态"), local), 5, 0);
    local_layout->addWidget(wan_status_label_, 5, 1, 1, 3);

    wan_trusted_only_ = new QCheckBox(tr("仅允许已信任设备公网连入"), local);
    wan_trusted_only_->setChecked(true);
    wan_allow_pin_ = new QCheckBox(tr("临时允许陌生设备凭 6 位 PIN 从公网连入"), local);
    wan_allow_pin_->setChecked(false);
    auto* policy_row = new QHBoxLayout;
    policy_row->addWidget(wan_trusted_only_);
    policy_row->addSpacing(12);
    policy_row->addWidget(wan_allow_pin_);
#ifdef Q_OS_MACOS
    prevent_sleep_ = new QCheckBox(tr("公网待机防休眠（允许息屏）"), local);
    policy_row->addSpacing(12);
    policy_row->addWidget(prevent_sleep_);
    connect(prevent_sleep_, &QCheckBox::toggled, this, [this](bool checked) {
        wan_config_.prevent_sleep_on_wan = checked;
        if (wan_store_) {
            try { wan_store_->save(wan_config_); } catch (...) {}
        }
        updatePowerAssertion();
    });
#endif
    policy_row->addStretch();
    local_layout->addLayout(policy_row, 6, 0, 1, 4);

    local_layout->setColumnStretch(1, 2);
    local_layout->setColumnStretch(3, 1);
    sections->addWidget(local);
    connect(host_enabled_, &QCheckBox::toggled, this, [this](bool enabled) { toggleHost(enabled); });
    connect(refresh_pin_, &QPushButton::clicked, this, [this] { refreshPin(); });
    connect(wan_enabled_, &QCheckBox::toggled, this, [this](bool enabled) { toggleWanStandby(enabled); });
    connect(copy_card_, &QPushButton::clicked, this, [this] { copyDeviceCard(); });
    connect(wan_settings_, &QPushButton::clicked, this, [this] { openWanSettingsDialog(); });
    connect(wan_trusted_only_, &QCheckBox::toggled, this, [this](bool checked) {
        const QSignalBlocker blocker(wan_allow_pin_);
        wan_allow_pin_->setChecked(!checked);
        applyWanAccessPolicy();
    });
    connect(wan_allow_pin_, &QCheckBox::toggled, this, [this](bool checked) {
        const QSignalBlocker blocker(wan_trusted_only_);
        wan_trusted_only_->setChecked(!checked);
        applyWanAccessPolicy();
    });

    auto* lan = new QGroupBox(tr("局域网设备"), content);
    auto* lan_layout = new QVBoxLayout(lan);
    devices_ = new QTableWidget(0, 4, lan);
    devices_->setHorizontalHeaderLabels({tr("设备名"), tr("系统"), tr("IP:端口"), tr("指纹前缀")});
    devices_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    for (int i = 1; i < devices_->columnCount(); ++i) {
        devices_->horizontalHeader()->setSectionResizeMode(i, QHeaderView::ResizeToContents);
    }
    devices_->verticalHeader()->hide();
    devices_->setSelectionMode(QAbstractItemView::SingleSelection);
    devices_->setSelectionBehavior(QAbstractItemView::SelectRows);
    devices_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    devices_->setAlternatingRowColors(true);
    devices_->setAccessibleName(tr("发现的远程设备"));
    lan_layout->addWidget(devices_, 1);
    connect_selected_ = new QPushButton(tr("连接所选设备"), lan);
    connect_selected_->setEnabled(false);
    lan_layout->addWidget(connect_selected_, 0, Qt::AlignRight);
    connect(devices_, &QTableWidget::itemSelectionChanged, this, [this] {
        connect_selected_->setEnabled(devices_->currentRow() >= 0 && !viewer_);
    });
    connect(devices_, &QTableWidget::cellDoubleClicked, this, [this] { connectSelected(); });
    connect(connect_selected_, &QPushButton::clicked, this, [this] { connectSelected(); });
    sections->addWidget(lan, 1);

    auto* manual = new QGroupBox(tr("直连 / 公网连接"), content);
    auto* manual_layout = new QHBoxLayout(manual);
    address_ = new QLineEdit(manual);
    address_->setPlaceholderText(tr("192.168.1.20:17890 或公网短 ID（XXX-XXX-XXXX）/ 设备名片"));
    address_->setAccessibleName(tr("远程地址或公网设备名片"));
    remote_pin_ = new QLineEdit(manual);
    configurePinField(*remote_pin_);
    remote_pin_->setPlaceholderText(tr("六位 PIN"));
    remote_pin_->setAccessibleName(tr("远程 PIN"));
    remote_pin_->setToolTip(tr("已信任的设备可留空。"));
    remote_pin_->setMaximumWidth(132);
    connect_manual_ = new QPushButton(tr("连接"), manual);
    cancel_connection_ = new QPushButton(tr("取消连接"), manual);
    cancel_connection_->hide();
    manual_layout->addWidget(address_, 1);
    manual_layout->addWidget(remote_pin_);
    manual_layout->addWidget(connect_manual_);
    manual_layout->addWidget(cancel_connection_);
    sections->addWidget(manual);
    connect(connect_manual_, &QPushButton::clicked, this, [this] { connectManual(); });
    connect(address_, &QLineEdit::returnPressed, this, [this] { connectManual(); });
    connect(remote_pin_, &QLineEdit::returnPressed, this, [this] { connectManual(); });
    connect(cancel_connection_, &QPushButton::clicked, this, [this] { stopViewer(tr("已取消连接")); });

    statusBar()->showMessage(tr("正在扫描局域网"));
    refreshPermission();
    connect(qApp, &QApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
        if (state == Qt::ApplicationActive && !closing_) {
            refreshPermission();
        }
    });
    auto* expiry = new QTimer(this);
    connect(expiry, &QTimer::timeout, this, [this] {
        expireDevices();
        refreshWanStatus();
    });
    expiry->start(2000);

    try {
        const auto directory = defaultConfigDirectory();
        identity_ = std::make_unique<TlsContext>(directory);
        trust_ = std::make_unique<TrustStore>(directory);
        wan_store_ = std::make_unique<WanConfigStore>(directory);
        wan_config_ = wan_store_->load();
        const auto fullFp = identity_->getCertFingerprintSha256();
        fingerprint_prefix_ = text(fullFp).left(12);
        fingerprint_label_->setText(fingerprint_prefix_);
        signal::Fingerprint parsedFp{};
        if (signal::parseFingerprint(std::span(fullFp.data(), fullFp.size()), parsedFp)) {
            local_short_id_ = QString::fromLatin1(signal::formatId(signal::shortId(parsedFp)).data());
            wan_id_label_->setText(local_short_id_);
        }
        host_ = std::make_unique<SessionHost>(*capture_, *input_, *identity_, *trust_);
        wan_host_ = std::make_unique<WanHostRuntime>(*identity_, *host_);
        {
            const QSignalBlocker b1(wan_trusted_only_);
            const QSignalBlocker b2(wan_allow_pin_);
            const bool allowPin = wan_config_.access_policy == "trusted_or_pin";
            wan_trusted_only_->setChecked(!allowPin);
            wan_allow_pin_->setChecked(allowPin);
            host_->setWanAccessPolicy(allowPin ? WanAccessPolicy::TrustedOrPin : WanAccessPolicy::TrustedOnly);
        }
        if (prevent_sleep_) {
            const QSignalBlocker blocker(prevent_sleep_);
            prevent_sleep_->setChecked(wan_config_.prevent_sleep_on_wan);
        }
        {
            const QSignalBlocker blocker(wan_enabled_);
            wan_enabled_->setChecked(wan_config_.enabled);
        }
        host_->setPinRotatedCallback([this](std::string) {
            QMetaObject::invokeMethod(this, [this] {
                if (!closing_) {
                    pin_ = text(host_->currentPin());
                    pin_label_->setText(pin_);
                    statusBar()->showMessage(tr("警告：PIN 连续验证失败达到上限，已自动更换临时 PIN。"), 10000);
                }
            }, Qt::QueuedConnection);
        });
        host_->setClipboard(clipboard_.get());
        host_->setDragDropBackend(drag_backend_.get());
        host_->setOpenDropDirectory([this](std::filesystem::path path) {
            QMetaObject::invokeMethod(this, [this, path = std::move(path)] {
                if (!closing_) QDesktopServices::openUrl(QUrl::fromLocalFile(QFile::decodeName(path.c_str())));
            }, Qt::QueuedConnection);
        });
        local_layout->addWidget(host_send_files_, local_layout->rowCount(), 0, 1, 4);
        if (usesWaylandPortal()) {
            auto* paste = new QCheckBox(tr("Wayland 拖放时自动粘贴"), local);
            paste->setChecked(true);
            local_layout->addWidget(paste, local_layout->rowCount(), 0, 1, 4);
            connect(paste, &QCheckBox::toggled, this, [this](bool enabled) { host_->setWaylandPasteFallback(enabled); });
            auto* reverse = new QCheckBox(tr("Wayland 拖出时自动捕获文件"), local);
            reverse->setChecked(true);
            reverse->setToolTip(tr("新连接建立时协商 Wayland 反向拖出能力"));
            local_layout->addWidget(reverse, local_layout->rowCount(), 0, 1, 4);
            connect(reverse, &QCheckBox::toggled, this, [this](bool enabled) { host_->setWaylandReverseCapture(enabled); });
        }
        auto* transfers = new FileTransferPanel(this);
        statusBar()->addPermanentWidget(transfers, 1);
        transfers->onCancel = [this](const std::string& id) { host_->cancelFile(id); };
        host_->setFileTransferProgress([transfers](FileTransferProgress progress) {
            transfers->postTransfer(std::move(progress));
        });
        QTimer::singleShot(0, this, [this] {
            if (!closing_) {
                toggleHost(host_enabled_->isChecked());
                if (wan_config_.enabled) {
                    toggleWanStandby(true);
                }
            }
        });
    } catch (const std::exception& error) {
        host_enabled_->setEnabled(false);
        host_enabled_->setChecked(false);
        wan_enabled_->setEnabled(false);
        copy_card_->setEnabled(false);
        wan_settings_->setEnabled(false);
        show_fingerprint->setEnabled(false);
        refresh_pin_->setEnabled(false);
        connect_manual_->setEnabled(false);
        host_state_->setText(tr("身份初始化失败 · %1").arg(text(error.what())));
    }
    clipboard_->onFilesSynced = [this](std::size_t count) {
        if (!closing_ && viewer_window_) viewer_window_->showClipboardFilesSynced(count);
    };
    clipboard_->onChange = [this] {
        if (!closing_) {
            try {
                if (host_) {
                    host_->clipboardChanged();
                }
                if (viewer_) {
                    viewer_->clipboardChanged();
                }
            } catch (const std::exception& error) {
                statusBar()->showMessage(tr("剪贴板同步失败 · %1").arg(text(error.what())), 5000);
            }
        }
    };
    setupTray();
}

MainWindow::~MainWindow() { shutdown(); }

void MainWindow::closeEvent(QCloseEvent* event) {
    if (tray_ && tray_->isVisible() && !closing_) {
        hide();
        event->ignore();
        return;
    }
    shutdown();
    QMainWindow::closeEvent(event);
}

void MainWindow::shutdown() {
    if (closing_) {
        return;
    }
    closing_ = true;
    if (tray_) {
        tray_->hide();
    }
    stopViewer();
    if (wan_host_) {
        wan_host_->stop();
    }
    if (power_assertion_) {
        power_assertion_->setActive(false);
    }
    discovery_->stop();
    if (host_) {
        host_->stop();
    }
}

void MainWindow::setupTray() {
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        return;
    }
    tray_ = new QSystemTrayIcon(style()->standardIcon(QStyle::SP_ComputerIcon), this);
    tray_->setToolTip(windowTitle());
    auto* menu = new QMenu(this);
    tray_->setContextMenu(menu);

    auto* showWindow = menu->addAction(tr("显示主窗口"));
    const auto reveal = [this] {
        showNormal();
        raise();
        activateWindow();
    };
    connect(showWindow, &QAction::triggered, this, reveal);
    connect(tray_, &QSystemTrayIcon::activated, this, [reveal](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) {
            reveal();
        }
    });
    auto* viewPin = menu->addAction(tr("查看当前 PIN"));
    connect(viewPin, &QAction::triggered, this, [this, reveal] {
        reveal();
        QMessageBox::information(this, tr("当前 PIN"), pin_);
    });
    auto* copyPin = menu->addAction(tr("复制当前 PIN"));
    connect(copyPin, &QAction::triggered, this, [this] { clipboard_->copyLocalText(pin_); });
    menu->addSeparator();
    auto* quit = menu->addAction(tr("退出 LanRemote"));
    connect(quit, &QAction::triggered, this, [this] {
        shutdown();
        QApplication::quit();
    });

    QApplication::setQuitOnLastWindowClosed(false);
    tray_->show();
}

void MainWindow::dragEnterEvent(QDragEnterEvent* event) {
    if (host_ && host_->hasActiveSession() && event->possibleActions().testFlag(Qt::CopyAction) &&
        !localFileUrls(event->mimeData()).files.empty()) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
    }
}

void MainWindow::dropEvent(QDropEvent* event) {
    if (!host_ || !host_->hasActiveSession() || !event->possibleActions().testFlag(Qt::CopyAction)) return;
    const auto paths = localFileUrls(event->mimeData()).files;
    if (paths.empty()) return;
    sendFilesToViewer(paths);
    event->setDropAction(Qt::CopyAction);
    event->accept();
}

void MainWindow::sendFilesToViewer(const std::vector<std::filesystem::path>& paths) {
    if (!host_ || paths.empty()) return;
    std::size_t queued{};
    for (const auto& path : paths) {
        try {
            if (!host_->sendFile(path).empty()) ++queued;
        } catch (const std::exception&) {
            break;
        }
    }
    statusBar()->showMessage(tr("已排队发送 %1 / %2 个文件给控制端，请查看传输进度").arg(queued).arg(paths.size()), 6000);
}

void MainWindow::refreshPermission() {
    const bool capture = permissions_->canCaptureScreen();
    const bool input = permissions_->canInjectInput();
    permission_bar_->setVisible(!capture || !input);
    QStringList missing;
    if (!capture) {
        missing.append(tr("屏幕录制"));
    }
    if (!input) {
        missing.append(tr("输入控制"));
    }
    permission_text_->setText(tr("被控需要授权 · %1").arg(missing.join(tr("、"))));
}

void MainWindow::toggleHost(bool enabled) {
    if (!host_ || closing_) {
        return;
    }
    if (enabled) {
        try {
            host_->start(pin_.toStdString(), "0.0.0.0", defaultPort);
            host_state_->setText(tr("正在监听"));
            port_label_->setText(QString::number(host_->port()));
        } catch (const std::exception& error) {
            const QSignalBlocker blocker(host_enabled_);
            host_enabled_->setChecked(false);
            host_state_->setText(tr("监听失败 · %1").arg(text(error.what())));
            port_label_->setText(QStringLiteral("—"));
        }
    } else {
        if (wan_host_) {
            wan_host_->stop();
        }
        host_->stop();
        host_state_->setText(tr("已停止"));
        port_label_->setText(QStringLiteral("—"));
    }
    if (enabled && wan_enabled_->isChecked()) {
        toggleWanStandby(true);
    }
    updatePowerAssertion();
    refreshWanStatus();
    restartDiscovery();
}

void MainWindow::toggleWanStandby(bool enabled) {
    if (!wan_host_ || closing_) {
        return;
    }
    wan_config_.enabled = enabled;
    if (!enabled) {
        wan_host_->stop();
        if (wan_store_) {
            try { wan_store_->save(wan_config_); } catch (...) {}
        }
        updatePowerAssertion();
        refreshWanStatus();
        return;
    }
    if (!host_enabled_->isChecked()) {
        statusBar()->showMessage(tr("请先启用本机 Host 服务再开启公网 P2P 待机。"), 5000);
        const QSignalBlocker blocker(wan_enabled_);
        wan_enabled_->setChecked(false);
        wan_config_.enabled = false;
        return;
    }
    if (wan_config_.signal_host.empty() && wan_config_.signal_ipv6_host.empty()) {
        openWanSettingsDialog();
        if (wan_config_.signal_host.empty() && wan_config_.signal_ipv6_host.empty()) {
            const QSignalBlocker blocker(wan_enabled_);
            wan_enabled_->setChecked(false);
            wan_config_.enabled = false;
            refreshWanStatus();
            return;
        }
    }
    try {
        wan_host_->start(wan_config_);
        if (wan_store_) {
            wan_store_->save(wan_config_);
        }
    } catch (const std::exception& error) {
        const QSignalBlocker blocker(wan_enabled_);
        wan_enabled_->setChecked(false);
        wan_config_.enabled = false;
        wan_status_label_->setText(tr("公网启动失败 · %1").arg(text(error.what())));
        statusBar()->showMessage(tr("公网待机启动失败 · %1").arg(text(error.what())), 6000);
    }
    updatePowerAssertion();
    refreshWanStatus();
}

void MainWindow::applyWanAccessPolicy() {
    const bool allowPin = wan_allow_pin_ && wan_allow_pin_->isChecked();
    wan_config_.access_policy = allowPin ? "trusted_or_pin" : "trusted_only";
    if (host_) {
        host_->setWanAccessPolicy(allowPin ? WanAccessPolicy::TrustedOrPin : WanAccessPolicy::TrustedOnly);
    }
    if (wan_store_) {
        try {
            wan_store_->save(wan_config_);
        } catch (const std::exception& error) {
            statusBar()->showMessage(tr("保存公网策略失败 · %1").arg(text(error.what())), 5000);
        }
    }
}

void MainWindow::updatePowerAssertion() {
    if (!power_assertion_) {
        return;
    }
    const bool active = !closing_ && host_enabled_ && host_enabled_->isChecked() &&
        wan_enabled_ && wan_enabled_->isChecked() && wan_host_ && wan_host_->status().active &&
        wan_config_.prevent_sleep_on_wan;
    power_assertion_->setActive(active);
}

void MainWindow::refreshWanStatus() {
    if (!wan_status_label_) {
        return;
    }
    if (!wan_host_ || !wan_enabled_ || !wan_enabled_->isChecked()) {
        wan_status_label_->setText(tr("公网未启用"));
        proxy_warning_bar_->hide();
        return;
    }
    const auto st = wan_host_->status();
    if (!st.active) {
        wan_status_label_->setText(st.error.empty() ? tr("公网未就绪") : tr("公网异常 · %1").arg(text(st.error)));
        proxy_warning_bar_->hide();
        return;
    }
    QStringList parts;
    if (st.signal.v4_online || st.signal.v6_online) {
        parts.append(tr("公网就绪"));
    } else if (st.signal.suspected_proxy_interference) {
        parts.append(tr("信令受阻（疑似代理 TUN 干扰）"));
    } else {
        parts.append(tr("正在注册信令"));
    }
    parts.append(st.signal.v6_online ? tr("IPv6 ✓") : tr("IPv6 —"));
    parts.append(st.signal.v4_online ? tr("IPv4 ✓") : tr("IPv4 —"));
    parts.append(natTypeLabel(st.signal.nat_type));
    if (!st.bound_interface.empty()) {
        parts.append(tr("已直绑 %1").arg(text(st.bound_interface)));
    } else if (wan_config_.bypass_tun_proxy) {
        parts.append(tr("未直绑（已回退）"));
    }
    wan_status_label_->setText(parts.join(QStringLiteral(" · ")));

    const bool showProxyWarn = ((!wan_config_.bypass_tun_proxy || st.bound_interface.empty()) && st.proxy_tun_detected) ||
        st.signal.suspected_proxy_interference;
    proxy_warning_bar_->setVisible(showProxyWarn);
}

void MainWindow::copyDeviceCard() {
    if (!identity_ || local_short_id_.isEmpty()) {
        return;
    }
    const auto card = WanConfigStore::formatDeviceCard(
        local_short_id_.toStdString(),
        identity_->getCertFingerprintSha256(),
        local_name_.toStdString());
    clipboard_->copyLocalText(text(card));
    statusBar()->showMessage(tr("已复制设备名片（短 ID：%1，含完整 SHA-256 指纹）").arg(local_short_id_), 5000);
}

void MainWindow::openWanSettingsDialog() {
    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("公网信令设置"));
    auto* layout = new QFormLayout(dialog);

    auto* serverHost = new QLineEdit(text(wan_config_.signal_host), dialog);
    serverHost->setPlaceholderText(tr("必填：信令服务器公网 IP（如 203.0.113.10）或域名"));
    auto* serverPort = new QSpinBox(dialog);
    serverPort->setRange(1, 65535);
    serverPort->setValue(wan_config_.signal_port ? wan_config_.signal_port : signal::mainPort);
    auto* auxPort = new QSpinBox(dialog);
    auxPort->setRange(1, 65535);
    auxPort->setValue(wan_config_.signal_aux_port ? wan_config_.signal_aux_port : signal::auxiliaryPort);
    auto* serverV6 = new QLineEdit(text(wan_config_.signal_ipv6_host), dialog);
    serverV6->setPlaceholderText(tr("可选，原生 IPv6 地址"));
    auto* pskField = new QLineEdit(text(wan_config_.psk_hex), dialog);
    pskField->setEchoMode(QLineEdit::Password);
    pskField->setPlaceholderText(tr("64 位十六进制 PSK（本地 0600 权限保存）"));
    auto* bypassTun = new QCheckBox(tr("公网直绑物理网卡绕过代理 TUN（默认开启）"), dialog);
    bypassTun->setChecked(wan_config_.bypass_tun_proxy);

    layout->addRow(tr("信令服务器地址"), serverHost);
    layout->addRow(tr("信令主端口 (UDP)"), serverPort);
    layout->addRow(tr("NAT 探测辅端口 (UDP)"), auxPort);
    layout->addRow(tr("信令 IPv6 地址"), serverV6);
    layout->addRow(tr("共享密钥 PSK"), pskField);
    layout->addRow(QString(), bypassTun);

#ifdef Q_OS_MACOS
    auto* preventSleep = new QCheckBox(tr("公网待机防系统休眠（允许息屏）"), dialog);
    preventSleep->setChecked(wan_config_.prevent_sleep_on_wan);
    layout->addRow(QString(), preventSleep);
#endif

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, dialog);
    buttons->button(QDialogButtonBox::Save)->setText(tr("保存"));
    buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
    layout->addRow(buttons);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, dialog, [=, this] {
        const auto pskText = pskField->text().trimmed().toStdString();
        if (!pskText.empty()) {
            signal::Key key{};
            const bool valid = WanConfigStore::parsePskHex(pskText, key);
            if (!valid) {
                QMessageBox::warning(dialog, tr("PSK 格式错误"), tr("PSK 必须为 64 位十六进制字符（32 字节）。"));
                return;
            }
        }
        wan_config_.signal_host = serverHost->text().trimmed().toStdString();
        wan_config_.signal_port = static_cast<std::uint16_t>(serverPort->value());
        wan_config_.signal_aux_port = static_cast<std::uint16_t>(auxPort->value());
        wan_config_.signal_ipv6_host = serverV6->text().trimmed().toStdString();
        wan_config_.psk_hex = pskText;
        wan_config_.bypass_tun_proxy = bypassTun->isChecked();
#ifdef Q_OS_MACOS
        wan_config_.prevent_sleep_on_wan = preventSleep->isChecked();
        if (prevent_sleep_) {
            const QSignalBlocker blocker(prevent_sleep_);
            prevent_sleep_->setChecked(wan_config_.prevent_sleep_on_wan);
        }
#endif
        if (wan_store_) {
            try {
                wan_store_->save(wan_config_);
            } catch (const std::exception& error) {
                QMessageBox::warning(dialog, tr("保存失败"), text(error.what()));
                return;
            }
        }
        dialog->accept();
        if (wan_enabled_->isChecked()) {
            toggleWanStandby(true);
        } else {
            refreshWanStatus();
        }
    });
    dialog->exec();
}

void MainWindow::refreshPin() {
    try {
        const auto new_pin = generatePin6();
        if (host_) {
            host_->setPin(new_pin);
        }
        pin_ = text(new_pin);
        pin_label_->setText(pin_);
    } catch (const std::exception& error) {
        statusBar()->showMessage(tr("刷新 PIN 失败 · %1").arg(text(error.what())), 6000);
    }
}

void MainWindow::restartDiscovery() {
    discovery_->stop();
    try {
        std::optional<DeviceInfo> advertisement;
        if (host_enabled_->isChecked()) {
            advertisement = DeviceInfo{local_name_.toStdString(), {}, host_->port(), localOs,
                                       fingerprint_prefix_.toStdString()};
        }
        discovery_->start([this](const DeviceInfo& device) {
            QMetaObject::invokeMethod(this, [this, device] {
                if (!closing_) {
                    observeDevice(device);
                }
            }, Qt::QueuedConnection);
        }, std::move(advertisement));
        statusBar()->showMessage(tr("正在扫描局域网"));
    } catch (const std::exception& error) {
        statusBar()->showMessage(tr("局域网扫描不可用 · %1").arg(text(error.what())));
    }
}

void MainWindow::observeDevice(const DeviceInfo& device) {
    const auto host = text(device.host);
    const auto endpoint = QStringLiteral("%1:%2").arg(host).arg(device.port);
    const auto prefix = text(device.fingerprint_prefix);
    if (!prefix.isEmpty() && prefix == fingerprint_prefix_) {
        return;
    }
    int row = 0;
    while (row < devices_->rowCount() && devices_->item(row, 2)->text() != endpoint) {
        ++row;
    }
    if (row == devices_->rowCount()) {
        devices_->insertRow(row);
        for (int i = 0; i < devices_->columnCount(); ++i) {
            devices_->setItem(row, i, new QTableWidgetItem);
        }
    }
    auto* item = devices_->item(row, 0);
    item->setText(text(device.device_name));
    item->setData(deviceRole, item->text());
    item->setData(hostRole, host);
    item->setData(portRole, device.port);
    item->setData(lastSeenRole, monotonicMilliseconds());
    devices_->item(row, 1)->setText(osLabel(device.os));
    devices_->item(row, 2)->setText(endpoint);
    devices_->item(row, 3)->setText(prefix.isEmpty() ? QStringLiteral("—") : prefix);
}

void MainWindow::expireDevices() {
    const auto addresses = localIpv4();
    if (lan_ipv4_label_->text() != addresses) lan_ipv4_label_->setText(addresses);
    const auto now = monotonicMilliseconds();
    for (int row = devices_->rowCount() - 1; row >= 0; --row) {
        const auto* item = devices_->item(row, 0);
        const auto host = item->data(hostRole).toString().toStdString();
        asio::error_code error;
        const auto address = asio::ip::make_address_v4(host, error);
        const bool offSubnet = !error && signal::isPrivateV4(toSignalEndpoint({address, 1})) &&
            !isLocalLanPeer(host);
        if (now - item->data(lastSeenRole).toLongLong() > 12'000 || offSubnet) {
            devices_->removeRow(row);
        }
    }
}

void MainWindow::connectSelected() {
    const auto row = devices_->currentRow();
    if (viewer_ || !identity_ || !trust_ || row < 0) {
        return;
    }
    const auto* item = devices_->item(row, 0);
    const auto device = item->data(deviceRole).toString();
    const auto host = item->data(hostRole).toString();
    const auto port = static_cast<std::uint16_t>(item->data(portRole).toUInt());

    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("连接远程设备"));
    auto* layout = new QFormLayout(dialog);
    layout->addRow(valueLabel(tr("%1  ·  %2:%3").arg(device, host).arg(port), dialog));
    auto* pin = new QLineEdit(dialog);
    configurePinField(*pin);
    pin->setPlaceholderText(tr("已信任的设备可留空"));
    layout->addRow(tr("PIN"), pin);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("连接"));
    buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
    layout->addRow(buttons);
    connect(pin, &QLineEdit::textChanged, dialog, [pin, buttons] {
        buttons->button(QDialogButtonBox::Ok)->setEnabled(acceptablePin(*pin));
    });
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
    connect(dialog, &QDialog::accepted, this, [this, host, port, device, pin] {
        if (acceptablePin(*pin)) {
            ConnectionTarget target;
            target.lan.push_back({host.toStdString(), port, true});
            target.mode = ConnectionMode::LanOnly;
            target.allowWan = false;
            connectTarget(std::move(target), device, pin->text());
        }
    });
    dialog->open();
}

void MainWindow::connectManual() {
    if (viewer_ || connect_worker_.joinable() || !identity_ || !trust_) {
        return;
    }
    const auto rawInput = address_->text().trimmed();
    if (rawInput.isEmpty()) {
        statusBar()->showMessage(tr("请输入局域网 IP:端口、公网短 ID 或设备名片。"), 5000);
        address_->setFocus();
        return;
    }
    if (!acceptablePin(*remote_pin_)) {
        statusBar()->showMessage(tr("PIN 必须为六位数字。"), 5000);
        remote_pin_->setFocus();
        return;
    }

    ConnectionTarget target;
    QString displayName;
    if (const auto card = WanConfigStore::parseDeviceCard(rawInput.toStdString())) {
        target.shortId = card->short_id;
        target.expectedFingerprint = card->fingerprint;
        target.mode = ConnectionMode::PreferLan;
        target.allowWan = true;
        displayName = !card->name.empty() ? text(card->name)
            : (!card->short_id.empty() ? text(card->short_id) : text(card->fingerprint).left(12));

        // Gather eligible LAN candidates from mDNS discovery table & recent WAN peers.
        const auto fpPrefix = !card->fingerprint.empty() ? text(card->fingerprint).left(12) : QString{};
        for (int row = 0; row < devices_->rowCount(); ++row) {
            const auto rowPrefix = devices_->item(row, 3)->text();
            const auto rowHost = devices_->item(row, 0)->data(hostRole).toString().toStdString();
            const auto rowPort = static_cast<std::uint16_t>(devices_->item(row, 0)->data(portRole).toUInt());
            if (!fpPrefix.isEmpty() && rowPrefix == fpPrefix && rowPort &&
                (rowHost == "127.0.0.1" || rowHost == "::1" || isLocalLanPeer(rowHost))) {
                target.lan.push_back({rowHost, rowPort, true});
            }
        }
        for (const auto& peer : wan_config_.recent_wan_peers) {
            const bool matchFp = !card->fingerprint.empty() && !peer.fingerprint.empty() &&
                peer.fingerprint == card->fingerprint;
            const bool matchShort = !card->short_id.empty() && !peer.short_id.empty() &&
                peer.short_id == card->short_id;
            if (matchFp || matchShort) {
                if (target.expectedFingerprint.empty() && !peer.fingerprint.empty()) {
                    target.expectedFingerprint = peer.fingerprint;
                }
                if (!peer.last_lan_host.empty() && peer.last_lan_port) {
                    target.lan.push_back({peer.last_lan_host, peer.last_lan_port, false});
                }
            }
        }
    } else {
        const QUrl parsed(QStringLiteral("lanremote://") + rawInput, QUrl::StrictMode);
        const auto port = parsed.port(defaultPort);
        if (!parsed.isValid() || parsed.host().isEmpty() || !parsed.userInfo().isEmpty() ||
            !parsed.path().isEmpty() || parsed.hasQuery() || parsed.hasFragment() || port <= 0 || port > 65535) {
            statusBar()->showMessage(tr("请输入有效的 IP:端口、公网短 ID（XXX-XXX-XXXX）或设备名片。"), 5000);
            address_->setFocus();
            return;
        }
        target.lan.push_back({parsed.host().toStdString(), static_cast<std::uint16_t>(port), false});
        target.mode = ConnectionMode::LanOnly;
        target.allowWan = false;
        displayName = QStringLiteral("%1:%2").arg(parsed.host()).arg(port);
    }

    const auto pinText = remote_pin_->text();
    remote_pin_->clear();
    connectTarget(std::move(target), std::move(displayName), pinText);
}

void MainWindow::rememberRecentPeer(const ConnectionTarget& target, const QString& name) {
    if (!wan_store_ || (target.shortId.empty() && target.expectedFingerprint.empty())) {
        return;
    }
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    auto& list = wan_config_.recent_wan_peers;
    auto found = std::ranges::find_if(list, [&](const RecentWanPeer& peer) {
        return (!target.expectedFingerprint.empty() && peer.fingerprint == target.expectedFingerprint) ||
               (!target.shortId.empty() && peer.short_id == target.shortId);
    });
    RecentWanPeer updated;
    if (found != list.end()) {
        updated = *found;
        list.erase(found);
    }
    if (!name.isEmpty()) updated.name = name.toStdString();
    if (!target.shortId.empty()) updated.short_id = target.shortId;
    if (!target.expectedFingerprint.empty()) updated.fingerprint = target.expectedFingerprint;
    if (!target.lan.empty()) {
        updated.last_lan_host = target.lan.front().host;
        updated.last_lan_port = target.lan.front().port;
    }
    updated.last_seen = now;
    list.insert(list.begin(), std::move(updated));
    if (list.size() > 32) list.resize(32);
    try { wan_store_->save(wan_config_); } catch (...) {}
}

void MainWindow::connectTarget(ConnectionTarget target, QString name, QString pin) {
    if (viewer_ || connect_worker_.joinable() || closing_) {
        return;
    }
    connect_manual_->setEnabled(false);
    connect_selected_->setEnabled(false);
    cancel_connection_->show();
    statusBar()->showMessage(tr("正在连接 %1").arg(name));

    auto state = std::make_shared<ViewerUiState>();
    viewer_state_ = state;
    const auto wanCfg = wan_config_;
    const bool wanConfigured = !wanCfg.signal_host.empty() || !wanCfg.signal_ipv6_host.empty();
    if (target.allowWan && !wanConfigured && target.lan.empty()) {
        stopViewer(tr("尚未配置公网信令服务器，请先点击「公网信令设置…」。"));
        return;
    }

    auto makeDialer = [this, state, wanCfg, wanConfigured]() -> ConnectionArbiter::WanConnect {
        if (!wanConfigured) return {};
        return [this, state, wanCfg](const ConnectionTarget& dialTarget, std::stop_token stop) {
            auto dialCtx = std::make_shared<WanDialContext>(*identity_, wanCfg);
            auto channels = dialCtx->connector()(dialTarget, stop);
            std::shared_ptr<WanDialContext> previous;
            {
                std::lock_guard lock(state->mutex);
                if (state->cancelled) {
                    channels.cancel();
                    throw std::runtime_error("WAN attempt cancelled");
                }
                previous = std::exchange(state->active_wan_dial, std::move(dialCtx));
            }
            previous.reset();
            return channels;
        };
    };

    ViewerCallbacks callbacks;
    callbacks.onFrame = [this, state](RawVideoFrame frame) {
        {
            std::lock_guard lock(state->mutex);
            if (state->cancelled) {
                return;
            }
            state->latest_frame = std::move(frame);
            if (state->frame_posted) {
                return;
            }
            state->frame_posted = true;
        }
        QMetaObject::invokeMethod(this, [this, state] {
            if (viewer_state_ != state || !viewer_window_) {
                // Keep the newest frame while the connected callback creates the window.
                std::lock_guard lock(state->mutex);
                state->frame_posted = false;
                return;
            }
            std::optional<RawVideoFrame> frame;
            {
                std::lock_guard lock(state->mutex);
                frame.swap(state->latest_frame);
                state->frame_posted = false;
            }
            if (frame) {
                viewer_window_->setFrame(std::move(*frame));
            }
        }, Qt::QueuedConnection);
    };
    callbacks.onConnected = [this, state, name, target](std::vector<DisplayInfo> displays) {
        QMetaObject::invokeMethod(this, [this, state, name, target, displays = std::move(displays)]() mutable {
            if (viewer_state_ != state || !viewer_) {
                return;
            }
            cancel_connection_->hide();
            statusBar()->showMessage(tr("已连接 %1").arg(name));
            rememberRecentPeer(target, name);
            if (!viewer_window_) {
                viewer_window_ = new ViewerWindow(*viewer_, name, std::move(displays), this);
                viewer_window_->onClose = [this] {
                    viewer_window_.clear();
                    stopViewer(tr("已断开连接"));
                };
                viewer_window_->onActivated = [this] { clipboard_->refresh(); };
                viewer_window_->onClipboardEnabled = [this] {
                    clipboard_->refresh();
                    if (viewer_) viewer_->clipboardChanged();
                };
                viewer_window_->show();
            } else {
                viewer_window_->setReconnecting(false, tr("网络已恢复连接"));
            }
            clipboard_->refresh();
            viewer_->clipboardChanged();
            std::optional<CursorShape> cursor;
            bool cursorOffload;
            bool cursorEmbedded;
            std::optional<RawVideoFrame> pending;
            std::map<std::string, FileTransferProgress> transfers;
            {
                std::lock_guard lock(state->mutex);
                cursor = state->cursor;
                cursorOffload = state->cursor_offload;
                cursorEmbedded = state->cursor_embedded;
                pending.swap(state->latest_frame);
                transfers.swap(state->pending_progress);
            }
            viewer_window_->setCursorOffload(cursorOffload, cursorEmbedded);
            if (cursor) {
                viewer_window_->setCursorShape(*cursor);
            }
            if (pending) {
                viewer_window_->setFrame(std::move(*pending));
            }
            for (const auto& [id, progress] : transfers) {
                viewer_window_->setTransferProgress(progress);
            }
        }, Qt::QueuedConnection);
    };
    callbacks.onReconnecting = [this, state](int attempt, std::string status) {
        QMetaObject::invokeMethod(this, [this, state, attempt, status = text(status)] {
            if (viewer_state_ != state || !viewer_window_) {
                return;
            }
            if (attempt > 0) {
                viewer_window_->setReconnecting(true, tr("%1（第 %2 次尝试）").arg(status).arg(attempt));
            } else {
                viewer_window_->setReconnecting(false, status);
                clipboard_->refresh();
                if (viewer_) viewer_->clipboardChanged();
            }
        }, Qt::QueuedConnection);
    };
    callbacks.onCursorOffload = [state](bool offloaded, bool embedded) {
        std::lock_guard lock(state->mutex);
        state->cursor_offload = offloaded;
        state->cursor_embedded = embedded;
    };
    callbacks.onCursorShape = [this, state](CursorShape shape) {
        {
            std::lock_guard lock(state->mutex);
            if (state->cancelled) {
                return;
            }
            state->cursor = shape;
        }
        QMetaObject::invokeMethod(this, [this, state, shape = std::move(shape)] {
            if (viewer_state_ == state && viewer_window_) {
                viewer_window_->setCursorShape(shape);
            }
        }, Qt::QueuedConnection);
    };
    callbacks.onDisconnected = [this, state](std::string reason) {
        QMetaObject::invokeMethod(this, [this, state, reason = std::move(reason)] {
            if (viewer_state_ == state) {
                stopViewer(reason.empty() ? tr("已断开连接") : connectionReason(reason, !viewer_window_));
            }
        }, Qt::QueuedConnection);
    };
    callbacks.onStats = [this, state](ViewerStats stats) {
        QMetaObject::invokeMethod(this, [this, state, stats = std::move(stats)] {
            if (viewer_state_ == state && viewer_window_) {
                viewer_window_->setStats(stats);
            }
        }, Qt::QueuedConnection);
    };
    callbacks.onReverseOffer = [this, state](DragReverseOffer offer) {
        QMetaObject::invokeMethod(this, [this, state, offer = std::move(offer)] {
            if (viewer_state_ == state && viewer_window_) viewer_window_->handleReverseOffer(offer);
        }, Qt::QueuedConnection);
    };
    callbacks.onRemoteFileList = [this, state](FileListResponse response) {
        QMetaObject::invokeMethod(this, [this, state, response = std::move(response)] {
            if (viewer_state_ == state && viewer_window_) viewer_window_->setRemoteFileList(response);
        }, Qt::QueuedConnection);
    };
    callbacks.onClipboardFilesTooLarge = [this, state] {
        QMetaObject::invokeMethod(this, [this, state] {
            if (viewer_state_ == state && viewer_window_) viewer_window_->showClipboardFilesTooLarge();
        }, Qt::QueuedConnection);
    };
    callbacks.onDragTargetHint = [this, state](DragTargetHint hint) {
        QMetaObject::invokeMethod(this, [this, state, hint = std::move(hint)] {
            if (viewer_state_ == state && viewer_window_) viewer_window_->setDragTargetHint(hint);
        }, Qt::QueuedConnection);
    };
    callbacks.onDragFeedback = [this, state](DragFeedback feedback) {
        QMetaObject::invokeMethod(this, [this, state, feedback = std::move(feedback)] {
            if (viewer_state_ == state && viewer_window_) viewer_window_->setDragFeedback(feedback);
        }, Qt::QueuedConnection);
    };
    callbacks.onTransferProgress = [this, state](FileTransferProgress progress) {
        {
            std::lock_guard lock(state->mutex);
            if (state->cancelled) {
                return;
            }
            const auto id = progress.transfer_id;
            state->pending_progress.insert_or_assign(id, std::move(progress));
            if (state->progress_posted) {
                return;
            }
            state->progress_posted = true;
        }
        QMetaObject::invokeMethod(this, [this, state] {
            if (viewer_state_ != state) {
                return;
            }
            std::map<std::string, FileTransferProgress> updates;
            {
                std::lock_guard lock(state->mutex);
                state->progress_posted = false;
                if (!viewer_window_) {
                    return;
                }
                updates.swap(state->pending_progress);
            }
            for (const auto& [id, progress] : updates) {
                viewer_window_->setTransferProgress(progress);
            }
        }, Qt::QueuedConnection);
    };
    callbacks.onVerifyPeerFingerprint = [this, state](const std::string& fp, const std::string& peer) {
        QMetaObject::invokeMethod(this, [this, state, fingerprint = text(fp), name = text(peer)] {
            promptFingerprint(state, fingerprint, name);
        }, Qt::QueuedConnection);
        std::unique_lock lock(state->mutex);
        state->decided.wait_for(lock, std::chrono::minutes(2), [&] {
            return state->cancelled || state->accepted.has_value();
        });
        return !state->cancelled && state->accepted.value_or(false);
    };
    callbacks.onRememberPeer = [state] {
        std::lock_guard lock(state->mutex);
        return !state->cancelled && state->remember;
    };

    try {
        viewer_ = std::make_unique<SessionViewer>(*identity_, *trust_, std::move(callbacks));
        viewer_->setClipboard(clipboard_.get());
    } catch (const std::exception& error) {
        stopViewer(connectionReason(error.what(), true));
        return;
    }

    ViewerOptions options;
    options.pin = pin.toStdString();
    options.device_name = local_name_.toStdString();
    options.peer_name = name.toStdString();
    options.os = localOs;
    options.expected_fingerprint = target.expectedFingerprint;
    if (target.allowWan && wanConfigured) {
        options.reconnect_connector = [this, state, target, wanCfg](std::stop_token stop) {
            auto dialCtx = std::make_shared<WanDialContext>(*identity_, wanCfg);
            ConnectionArbiter arbiter(*identity_, dialCtx->connector());
            auto selected = arbiter.connect(target, stop);
            std::shared_ptr<WanDialContext> previous;
            {
                std::lock_guard lock(state->mutex);
                if (state->cancelled) {
                    selected.channels.cancel();
                    throw std::runtime_error("WAN attempt cancelled");
                }
                previous = std::exchange(state->active_wan_dial, std::move(dialCtx));
            }
            previous.reset();
            return selected.channels;
        };
    }

    auto dialer = makeDialer();
    connect_worker_ = std::jthread([this, state, target = std::move(target), options = std::move(options),
                                    dialer = std::move(dialer)](std::stop_token stop) mutable {
        try {
            ConnectionArbiter arbiter(*identity_, std::move(dialer));
            auto selected = arbiter.connect(target, stop);
            if (stop.stop_requested()) {
                selected.channels.cancel();
                return;
            }
            if (selected.channels.control->transportKind() == TransportKind::LanTls) {
                options.host = selected.lan.host;
                options.port = selected.lan.port;
            } else if (options.host.empty()) {
                options.host = selected.channels.control->remoteEndpoint();
            }
            options.expected_fingerprint = target.expectedFingerprint;
            QMetaObject::invokeMethod(this, [this, state, options = std::move(options),
                                             channels = std::move(selected.channels)]() mutable {
                if (viewer_state_ != state || !viewer_) {
                    channels.cancel();
                    return;
                }
                try {
                    viewer_->connect(std::move(options), std::move(channels));
                } catch (const std::exception& error) {
                    stopViewer(connectionReason(error.what(), true));
                }
            }, Qt::QueuedConnection);
        } catch (const std::exception& error) {
            if (!stop.stop_requested()) {
                std::string message = error.what();
                QMetaObject::invokeMethod(this, [this, state, message = std::move(message)] {
                    if (viewer_state_ == state) {
                        stopViewer(connectionReason(message, true));
                    }
                }, Qt::QueuedConnection);
            }
        }
    });
}

void MainWindow::promptFingerprint(const std::shared_ptr<ViewerUiState>& state, QString fingerprint,
                                   QString name) {
    if (viewer_state_ != state || closing_) {
        return;
    }
    auto* box = new QMessageBox(QMessageBox::Question, tr("确认设备指纹"),
        tr("请与 %1 屏幕上显示的证书指纹核对。").arg(name),
        QMessageBox::Yes | QMessageBox::No, this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    box->setInformativeText(groupFingerprint(fingerprint));
    box->button(QMessageBox::Yes)->setText(tr("指纹一致，连接"));
    box->button(QMessageBox::No)->setText(tr("取消"));
    box->setDefaultButton(QMessageBox::No);
    auto* remember = new QCheckBox(tr("记住此设备免密重连"), box);
    box->setCheckBox(remember);
    trust_dialog_ = box;
    connect(box, &QMessageBox::finished, this, [this, state, box, remember](int result) {
        {
            std::lock_guard lock(state->mutex);
            state->accepted = result == QMessageBox::Yes;
            state->remember = *state->accepted && remember->isChecked();
        }
        state->decided.notify_all();
        if (trust_dialog_ == box) {
            trust_dialog_.clear();
        }
    });
    box->QDialog::open();
}

void MainWindow::stopViewer(QString reason) {
    auto state = std::exchange(viewer_state_, {});
    if (state) {
        {
            std::lock_guard lock(state->mutex);
            state->cancelled = true;
            state->latest_frame.reset();
            state->pending_progress.clear();
        }
        state->decided.notify_all();
    }
    if (connect_worker_.joinable()) {
        connect_worker_.request_stop();
        connect_worker_.join();
    }
    if (trust_dialog_) {
        trust_dialog_->reject();
    }
    if (viewer_window_) {
        viewer_window_->onClose = {};
        viewer_window_->close();
        viewer_window_.clear();
    }
    if (viewer_) {
        viewer_->disconnect();
        viewer_.reset();
    }
    if (state) {
        std::shared_ptr<WanDialContext> dial;
        {
            std::lock_guard lock(state->mutex);
            dial = std::exchange(state->active_wan_dial, {});
        }
        dial.reset();
    }
    cancel_connection_->hide();
    connect_selected_->setEnabled(identity_ && trust_ && devices_->currentRow() >= 0 && !closing_);
    connect_manual_->setEnabled(identity_ && trust_ && !closing_);
    if (!reason.isEmpty()) {
        statusBar()->showMessage(std::move(reason));
    }
}

} // namespace lanremote
