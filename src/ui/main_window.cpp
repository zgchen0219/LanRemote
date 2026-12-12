#include "ui/main_window.hpp"

#include "core/file_transfer.hpp"
#include "core/protocol.hpp"
#include "core/session_host.hpp"
#include "core/session_viewer.hpp"
#include "core/ssh_config_writer.hpp"
#include "net/discovery.hpp"
#include "net/network_utils.hpp"
#include "net/tls_context.hpp"
#include "net/trust_store.hpp"
#include "net/wan_runtime.hpp"
#include "platform/factory.hpp"
#include "platform/interfaces.hpp"
#include "ui/clipboard_qt.hpp"
#ifdef LANREMOTE_HAS_WAYLAND
#include "platform/linux/wayland_portal.hpp"
#endif
#include "ui/device_card.hpp"
#include "ui/file_transfer_ui.hpp"
#include "ui/file_urls.hpp"
#include "ui/ui_theme.hpp"
#include "ui/viewer_window.hpp"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPixmap>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStatusBar>
#include <QStandardPaths>
#include <QStringList>
#include <QStyle>
#include <QSysInfo>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <asio/ip/address.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <spdlog/spdlog.h>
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

#ifndef LANREMOTE_VERSION
#define LANREMOTE_VERSION "0.5.4"
#endif

namespace lanremote {
namespace {

constexpr std::uint16_t defaultPort = 17890;

constexpr auto localOs =
#ifdef Q_OS_MACOS
    OsType::MacOS;
#elif defined(Q_OS_LINUX)
    OsType::Linux;
#else
    OsType::Unknown;
#endif

QString text(const std::string& content) { return QString::fromStdString(content); }

QString formatPinSpaced(const QString& pin) {
    if (pin.size() == 6) {
        return pin.left(3) + QLatin1Char(' ') + pin.mid(3);
    }
    return pin;
}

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
    if (lower.contains(QStringLiteral("a pin is required for an unknown certificate"))) {
        return MainWindow::tr("此设备尚未信任，请通过右键「输入 PIN 连接」或上方输入框输入六位 PIN。");
    }
    if (lower.contains(QStringLiteral("display")) || lower.contains(QStringLiteral("screen recording"))) {
        return MainWindow::tr("被控端没有可用画面，请检查屏幕录制权限。");
    }
    if (lower.contains(QStringLiteral("wanpunchtimeout")) ||
        lower.contains(QStringLiteral("wan punch timed out")) ||
        lower.contains(QStringLiteral("wan handshake timed out")) ||
        lower.contains(QStringLiteral("quic connection cancelled or timed out")) ||
        lower == QStringLiteral("timeout")) {
        return MainWindow::tr("公网连接超时，请确认双端「公网状态」均显示公网就绪，并排查 UDP 防火墙或代理干扰。详情：%1")
            .arg(detail);
    }
    if (lower.contains(QStringLiteral("timed out")) || lower.contains(QStringLiteral("timeout")) ||
        lower.contains(QStringLiteral("refused")) || lower.contains(QStringLiteral("unreachable")) ||
        lower.contains(QStringLiteral("permission denied")) ||
        (connecting && lower.contains(QStringLiteral("unexpected session message")))) {
        return MainWindow::tr("连接失败，请核对被控端局域网 IP、确认已开启主机模式，并检查防火墙是否放行端口。详情：%1")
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

QString primaryLocalIpv4() {
    QStringList addresses;
    for (const auto& iface : localLanInterfaces(false)) {
        addresses.append(QString::fromStdString(iface.address));
    }
    addresses.removeDuplicates();
    return addresses.isEmpty() ? QStringLiteral("—") : addresses.first();
}

QString allLocalIpv4() {
    QStringList addresses;
    for (const auto& iface : localLanInterfaces(false)) {
        addresses.append(QString::fromStdString(iface.address));
    }
    addresses.removeDuplicates();
    return addresses.isEmpty() ? QStringLiteral("—") : addresses.join(QStringLiteral(" · "));
}

QLabel* valueLabel(QString value, QWidget* parent, const char* role = nullptr) {
    auto* label = new QLabel(std::move(value), parent);
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    if (role) {
        label->setProperty("textRole", QString::fromLatin1(role));
    }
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

qint64 monotonicMilliseconds() {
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

void setButtonActive(QPushButton* button, bool active) {
    if (!button) return;
    button->setProperty("active", active);
    button->style()->unpolish(button);
    button->style()->polish(button);
    button->update();
}

void flashButtonCopied(QPushButton* button, const QString& originalText) {
    if (!button) return;
    button->setText(QObject::tr("已复制 ✓"));
    QPointer<QPushButton> safeBtn(button);
    QTimer::singleShot(1500, button, [safeBtn, originalText] {
        if (safeBtn) {
            safeBtn->setText(originalText);
        }
    });
}

QIcon renderAppIcon() {
    BrandLogoWidget logo(64);
    QPixmap pixmap(64, 64);
    pixmap.fill(Qt::transparent);
    logo.render(&pixmap);
    return QIcon(pixmap);
}

bool parseHostPortInput(const QString& raw, std::string& hostOut, std::uint16_t& portOut) {
    const auto trimmed = raw.trimmed();
    if (trimmed.isEmpty()) return false;
    const QUrl parsed(QStringLiteral("lanremote://") + trimmed, QUrl::StrictMode);
    const auto port = parsed.port(defaultPort);
    if (!parsed.isValid() || parsed.host().isEmpty() || !parsed.userInfo().isEmpty() ||
        !parsed.path().isEmpty() || parsed.hasQuery() || parsed.hasFragment() || port <= 0 || port > 65535) {
        return false;
    }
    hostOut = parsed.host().toStdString();
    portOut = static_cast<std::uint16_t>(port);
    return true;
}

} // namespace

struct MainWindow::ViewerUiState {
    std::mutex mutex;
    std::condition_variable decided;
    std::optional<bool> accepted;
    bool remember{};
    bool cancelled{};
    std::optional<RawVideoFrame> pending_frame;
    const bool diagnostics = std::getenv("LANREMOTE_VIDEO_DIAGNOSTICS") != nullptr;
    std::size_t ui_dropped{};
    std::optional<CursorShape> cursor;
    bool cursor_offload{};
    bool cursor_embedded{true};
    bool frame_posted{};
    std::map<std::string, FileTransferProgress> pending_progress;
    bool progress_posted{};
    std::shared_ptr<WanDialContext> active_wan_dial;
    std::string connected_lan_host;
    std::uint16_t connected_lan_port{0};
};

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent), capture_(createScreenCapturer()), privacy_curtain_(createPrivacyCurtain(capture_.get())), input_(createInputInjector()),
      permissions_(createPermissionChecker()), power_assertion_(createPowerAssertion()),
      clipboard_(std::make_unique<QtClipboard>()), drag_backend_(createDragDropBackend(input_.get())),
      discovery_(std::make_unique<Discovery>()),
      local_name_(QSysInfo::machineHostName()), pin_(text(generatePin6())) {
    if (local_name_.isEmpty()) {
        local_name_ = QStringLiteral("LanRemote");
    }
    setWindowTitle(QStringLiteral("LanRemote"));
    setWindowIcon(renderAppIcon());
    resize(1020, 690);
    setMinimumSize(840, 580);
    setAcceptDrops(true);

    buildUi();

    statusBar()->showMessage(tr("正在扫描局域网设备…"));
    refreshPermission();
    connect(qApp, &QApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
        if (state == Qt::ApplicationActive && !closing_) {
            refreshPermission();
        }
    });

    if (usesWaylandPortal()) {
#ifdef LANREMOTE_HAS_WAYLAND
        if (auto portal = waylandClipboardPortal()) {
            portal->setPermissionLostCallback([this] {
                QMetaObject::invokeMethod(this, [this] { if (!closing_) refreshPermission(); }, Qt::QueuedConnection);
            });
        }
#endif
        portal_status_ = new QTimer(this);
        portal_status_->setInterval(750);
        connect(portal_status_, &QTimer::timeout, this, [this] { refreshPermission(); });
        refreshPermission();
    }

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
        saved_store_ = std::make_unique<SavedDeviceStore>(directory);
        wan_config_ = wan_store_->load();
        saved_devices_ = saved_store_->load();
        if (SavedDeviceStore::importLegacyRecentPeers(saved_devices_, wan_config_.recent_wan_peers)) {
            saveDevicesToDisk();
        }

        const auto fullFp = identity_->getCertFingerprintSha256();
        fingerprint_prefix_ = text(fullFp).left(12);
        fingerprint_label_->setText(fingerprint_prefix_);
        signal::Fingerprint parsedFp{};
        if (signal::parseFingerprint(std::span(fullFp.data(), fullFp.size()), parsedFp)) {
            local_short_id_ = QString::fromLatin1(signal::formatId(signal::shortId(parsedFp)).data());
            wan_id_label_->setText(local_short_id_);
        }

        host_ = std::make_unique<SessionHost>(*capture_, *input_, *identity_, *trust_);
        host_->setPrivacyCurtain(privacy_curtain_.get());
        host_->setPrivacyModeAllowed(wan_config_.privacy_mode_enabled);
        {
            const QSignalBlocker blocker(privacy_allowed_);
            privacy_allowed_->setChecked(wan_config_.privacy_mode_enabled);
        }
        probePrivacyStatus();
        wan_host_ = std::make_unique<WanHostRuntime>(*identity_, *host_);
        {
            const QSignalBlocker blocker(ssh_enabled_);
            ssh_enabled_->setChecked(wan_config_.ssh_tunnel_enabled);
        }
        host_->setSshTunnelConfig({wan_config_.ssh_tunnel_enabled, wan_config_.ssh_port, 16});
        probeLocalSsh();

        const bool allowPin = wan_config_.access_policy == "trusted_or_pin";
        wan_allow_pin_mode_ = allowPin;
        setButtonActive(policy_trusted_btn_, !allowPin);
        setButtonActive(policy_pin_btn_, allowPin);
        host_->setWanAccessPolicy(allowPin ? WanAccessPolicy::TrustedOrPin : WanAccessPolicy::TrustedOnly);

        if (prevent_sleep_) {
            const QSignalBlocker blocker(prevent_sleep_);
            prevent_sleep_->setChecked(wan_config_.prevent_sleep_on_wan);
        }
        {
            const QSignalBlocker blocker(wan_enabled_);
            wan_enabled_->setChecked(wan_config_.enabled);
        }

        host_->setSessionStateCallback([this](bool active) {
            QMetaObject::invokeMethod(this, [this, active] {
                host_session_active_ = active && !closing_;
                updateHostSendButton();
                updateClipboardSessionState();
            }, Qt::QueuedConnection);
        }, [this] {
            QMetaObject::invokeMethod(this, [this] { updateHostSendButton(); }, Qt::QueuedConnection);
        });
        host_->setPinRotatedCallback([this](std::string) {
            QMetaObject::invokeMethod(this, [this] {
                if (!closing_) {
                    pin_ = text(host_->currentPin());
                    pin_label_->setText(formatPinSpaced(pin_));
                    statusBar()->showMessage(tr("安全提示：PIN 连续验证失败达到上限，已自动更换临时 PIN。"), 10000);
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

        if (usesWaylandPortal() && sidebar_extra_layout_) {
            auto* paste = new QCheckBox(tr("Wayland 拖放时自动粘贴"), this);
            paste->setChecked(true);
            sidebar_extra_layout_->addWidget(paste);
            connect(paste, &QCheckBox::toggled, this, [this](bool enabled) { host_->setWaylandPasteFallback(enabled); });

            auto* reverse = new QCheckBox(tr("Wayland 拖出时自动捕获文件"), this);
            reverse->setChecked(true);
            reverse->setToolTip(tr("新连接建立时协商 Wayland 反向拖出能力"));
            sidebar_extra_layout_->addWidget(reverse);
            connect(reverse, &QCheckBox::toggled, this, [this](bool enabled) { host_->setWaylandReverseCapture(enabled); });
        }

        auto* transfers = new FileTransferPanel(this);
        statusBar()->addPermanentWidget(transfers, 1);
        transfers->onCancel = [this](const std::string& id) { host_->cancelFile(id); };
        host_->setFileTransferProgress([transfers](FileTransferProgress progress) {
            transfers->postTransfer(std::move(progress));
        });

        rebuildDeviceList();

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
        ssh_enabled_->setEnabled(false);
        copy_card_->setEnabled(false);
        wan_settings_->setEnabled(false);
        show_fingerprint_->setEnabled(false);
        refresh_pin_->setEnabled(false);
        connect_manual_->setEnabled(false);
        host_dot_->setTone(StatusTone::Danger);
        host_state_->setText(tr("身份初始化失败 · %1").arg(text(error.what())));
    }

    clipboard_->onFilesSynced = [this](std::size_t count) {
        if (!closing_ && viewer_window_) viewer_window_->showClipboardFilesSynced(count);
    };
    clipboard_->onChange = [this] {
        if (!closing_) {
            try {
                if (host_) host_->clipboardChanged();
                if (viewer_) viewer_->clipboardChanged();
            } catch (const std::exception& error) {
                statusBar()->showMessage(tr("剪贴板同步失败 · %1").arg(text(error.what())), 5000);
            }
        }
    };
    setupTray();
}

MainWindow::~MainWindow() { shutdown(); }

void MainWindow::buildUi() {
    auto* root = new QWidget(this);
    setCentralWidget(root);
    auto* split = new QHBoxLayout(root);
    split->setContentsMargins(0, 0, 0, 0);
    split->setSpacing(0);

    // ==================== LEFT SIDEBAR: THIS DEVICE ====================
    auto* sidebar = new QFrame(root);
    sidebar->setObjectName(QStringLiteral("sidebarPanel"));
    sidebar->setFixedWidth(340);

    auto* sidebarOuter = new QVBoxLayout(sidebar);
    sidebarOuter->setContentsMargins(0, 0, 0, 0);
    sidebarOuter->setSpacing(0);

    auto* sidebarScroll = new QScrollArea(sidebar);
    sidebarScroll->setWidgetResizable(true);
    sidebarScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    sidebarScroll->viewport()->setAutoFillBackground(false);
    auto* sidebarBody = new QWidget(sidebarScroll);
    sidebarBody->setAutoFillBackground(false);
    auto* side = new QVBoxLayout(sidebarBody);
    side->setContentsMargins(18, 18, 18, 16);
    side->setSpacing(14);

    // Brand Header
    auto* brandRow = new QHBoxLayout;
    brandRow->setSpacing(10);
    brandRow->addWidget(new BrandLogoWidget(34, sidebarBody));
    auto* brandText = new QVBoxLayout;
    brandText->setContentsMargins(0, 0, 0, 0);
    brandText->setSpacing(1);
    auto* appTitle = new QLabel(QStringLiteral("LanRemote"), sidebarBody);
    appTitle->setProperty("textRole", QStringLiteral("title"));
    auto* appSub = new QLabel(tr("跨网低延迟远程桌面"), sidebarBody);
    appSub->setProperty("textRole", QStringLiteral("muted"));
    brandText->addWidget(appTitle);
    brandText->addWidget(appSub);
    brandRow->addLayout(brandText, 1);
    auto* verBadge = new QLabel(QStringLiteral("v%1").arg(QStringLiteral(LANREMOTE_VERSION)), sidebarBody);
    verBadge->setProperty("badge", QStringLiteral("version"));
    brandRow->addWidget(verBadge, 0, Qt::AlignTop);
    side->addLayout(brandRow);

    // Host Card
    auto* hostCard = new QFrame(sidebarBody);
    hostCard->setObjectName(QStringLiteral("sidebarCard"));
    auto* hostLayout = new QVBoxLayout(hostCard);
    hostLayout->setContentsMargins(14, 14, 14, 14);
    hostLayout->setSpacing(11);

    auto* hostHead = new QHBoxLayout;
    hostHead->setSpacing(8);
    host_dot_ = new StatusDot(StatusTone::Muted, hostCard);
    auto* hostTitleCol = new QVBoxLayout;
    hostTitleCol->setContentsMargins(0, 0, 0, 0);
    hostTitleCol->setSpacing(2);
    auto* hostTitleRow = new QHBoxLayout;
    hostTitleRow->setContentsMargins(0, 0, 0, 0);
    hostTitleRow->setSpacing(7);
    auto* hostTitle = new QLabel(tr("本机被控服务"), hostCard);
    hostTitle->setProperty("textRole", QStringLiteral("cardTitle"));
    hostTitleRow->addWidget(host_dot_, 0, Qt::AlignVCenter);
    hostTitleRow->addWidget(hostTitle, 1);
    host_state_ = valueLabel(tr("正在启动…"), hostCard, "muted");
    hostTitleCol->addLayout(hostTitleRow);
    hostTitleCol->addWidget(host_state_);
    host_enabled_ = new ToggleSwitch(hostCard);
    host_enabled_->setChecked(true);
    host_enabled_->setAccessibleName(tr("启用本机被控服务"));
    hostHead->addLayout(hostTitleCol, 1);
    hostHead->addWidget(host_enabled_, 0, Qt::AlignVCenter);
    hostLayout->addLayout(hostHead);

    // PIN Box
    auto* pinBox = new QFrame(hostCard);
    pinBox->setObjectName(QStringLiteral("pinDisplayBox"));
    auto* pinBoxLayout = new QVBoxLayout(pinBox);
    pinBoxLayout->setContentsMargins(12, 10, 10, 10);
    pinBoxLayout->setSpacing(4);
    auto* pinCaption = new QLabel(tr("临时连接 PIN"), pinBox);
    pinCaption->setProperty("textRole", QStringLiteral("section"));
    pinBoxLayout->addWidget(pinCaption);

    auto* pinRow = new QHBoxLayout;
    pinRow->setSpacing(6);
    pin_label_ = valueLabel(formatPinSpaced(pin_), pinBox, "pinDigits");
    copy_pin_btn_ = new QPushButton(tr("复制"), pinBox);
    copy_pin_btn_->setProperty("buttonRole", QStringLiteral("soft"));
    copy_pin_btn_->setCursor(Qt::PointingHandCursor);
    refresh_pin_ = new QPushButton(tr("刷新"), pinBox);
    refresh_pin_->setProperty("buttonRole", QStringLiteral("ghost"));
    refresh_pin_->setCursor(Qt::PointingHandCursor);
    pinRow->addWidget(pin_label_, 1);
    pinRow->addWidget(copy_pin_btn_);
    pinRow->addWidget(refresh_pin_);
    pinBoxLayout->addLayout(pinRow);
    hostLayout->addWidget(pinBox);

    // Compact Host Identity Rows
    const auto addInfoRow = [&](const QString& captionText, QLabel* valLabel, QPushButton* actionBtn) {
        auto* row = new QHBoxLayout;
        row->setContentsMargins(0, 0, 0, 0);
        row->setSpacing(6);
        auto* cap = new QLabel(captionText, hostCard);
        cap->setProperty("textRole", QStringLiteral("muted"));
        cap->setFixedWidth(56);
        row->addWidget(cap);
        row->addWidget(valLabel, 1);
        if (actionBtn) {
            actionBtn->setProperty("buttonRole", QStringLiteral("ghost"));
            actionBtn->setCursor(Qt::PointingHandCursor);
            row->addWidget(actionBtn);
        }
        hostLayout->addLayout(row);
    };

    auto* nameVal = valueLabel(local_name_, hostCard, "secondary");
    addInfoRow(tr("设备名"), nameVal, nullptr);

    lan_ipv4_label_ = valueLabel(allLocalIpv4(), hostCard, "monoValue");
    lan_ipv4_label_->setToolTip(tr("局域网 IPv4 地址"));
    copy_ip_btn_ = new QPushButton(tr("复制"), hostCard);
    addInfoRow(tr("局域网"), lan_ipv4_label_, copy_ip_btn_);

    fingerprint_label_ = valueLabel(QStringLiteral("—"), hostCard, "monoValue");
    show_fingerprint_ = new QPushButton(tr("完整"), hostCard);
    show_fingerprint_->setAccessibleName(tr("查看完整证书指纹"));
    addInfoRow(tr("指纹"), fingerprint_label_, show_fingerprint_);

    ssh_enabled_ = new QCheckBox(tr("允许已信任设备 SSH 直连"), hostCard);
    hostLayout->addWidget(ssh_enabled_);
    ssh_status_ = valueLabel({}, hostCard, "muted");
    ssh_status_->setWordWrap(true);
    ssh_status_->hide();
    hostLayout->addWidget(ssh_status_);
    connect(ssh_enabled_, &QCheckBox::toggled, this, [this](bool enabled) {
        if (!host_ || closing_) return;
        wan_config_.ssh_tunnel_enabled = enabled;
        host_->setSshTunnelConfig({enabled, wan_config_.ssh_port, 16});
        try {
            wan_store_->save(wan_config_);
        } catch (const std::exception& error) {
            statusBar()->showMessage(tr("无法保存 SSH 通道设置 · %1").arg(text(error.what())), 6000);
        }
        probeLocalSsh();
    });

    privacy_allowed_ = new QCheckBox(tr("允许已信任设备开启防窥模式"), hostCard);
    hostLayout->addWidget(privacy_allowed_);
    privacy_status_ = valueLabel({}, hostCard, "muted");
    privacy_status_->setWordWrap(true);
    privacy_status_->setTextFormat(Qt::PlainText);
    hostLayout->addWidget(privacy_status_);
    connect(privacy_allowed_, &QCheckBox::toggled, this, [this](bool enabled) {
        if (!host_ || closing_) return;
        wan_config_.privacy_mode_enabled = enabled;
        host_->setPrivacyModeAllowed(enabled);
        try {
            wan_store_->save(wan_config_);
        } catch (const std::exception& error) {
            statusBar()->showMessage(tr("无法保存防窥设置 · %1").arg(text(error.what())), 6000);
        }
    });

    side->addWidget(hostCard);

    // WAN P2P Card
    auto* wanCard = new QFrame(sidebarBody);
    wanCard->setObjectName(QStringLiteral("sidebarCard"));
    auto* wanLayout = new QVBoxLayout(wanCard);
    wanLayout->setContentsMargins(14, 14, 14, 14);
    wanLayout->setSpacing(10);

    auto* wanHead = new QHBoxLayout;
    wanHead->setSpacing(7);
    wan_dot_ = new StatusDot(StatusTone::Muted, wanCard);
    auto* wanTitle = new QLabel(tr("公网 P2P 待机"), wanCard);
    wanTitle->setProperty("textRole", QStringLiteral("cardTitle"));
    wan_settings_ = new QPushButton(tr("设置"), wanCard);
    wan_settings_->setProperty("buttonRole", QStringLiteral("ghost"));
    wan_settings_->setCursor(Qt::PointingHandCursor);
    wan_enabled_ = new ToggleSwitch(wanCard);
    wan_enabled_->setAccessibleName(tr("启用公网 P2P 待机"));
    wanHead->addWidget(wan_dot_);
    wanHead->addWidget(wanTitle, 1);
    wanHead->addWidget(wan_settings_);
    wanHead->addWidget(wan_enabled_);
    wanLayout->addLayout(wanHead);

    wan_status_label_ = valueLabel(tr("公网未启用"), wanCard, "muted");
    wan_status_label_->setWordWrap(true);
    wanLayout->addWidget(wan_status_label_);

    auto* wanIdRow = new QHBoxLayout;
    wanIdRow->setSpacing(6);
    auto* idCap = new QLabel(tr("短 ID"), wanCard);
    idCap->setProperty("textRole", QStringLiteral("muted"));
    wan_id_label_ = valueLabel(QStringLiteral("—"), wanCard, "monoValue");
    copy_card_ = new QPushButton(tr("复制名片"), wanCard);
    copy_card_->setProperty("buttonRole", QStringLiteral("soft"));
    copy_card_->setCursor(Qt::PointingHandCursor);
    copy_card_->setToolTip(tr("复制完整公网设备名片（含 SHA-256 指纹与设备名）"));
    wanIdRow->addWidget(idCap);
    wanIdRow->addWidget(wan_id_label_, 1);
    wanIdRow->addWidget(copy_card_);
    wanLayout->addLayout(wanIdRow);

    // Segmented WAN Access Policy
    auto* policyCap = new QLabel(tr("公网接入安全策略"), wanCard);
    policyCap->setProperty("textRole", QStringLiteral("section"));
    wanLayout->addWidget(policyCap);

    auto* segBox = new QFrame(wanCard);
    segBox->setObjectName(QStringLiteral("segmentedBox"));
    auto* segLayout = new QHBoxLayout(segBox);
    segLayout->setContentsMargins(3, 3, 3, 3);
    segLayout->setSpacing(3);
    policy_trusted_btn_ = new QPushButton(tr("仅已信任设备"), segBox);
    policy_trusted_btn_->setProperty("buttonRole", QStringLiteral("segment"));
    policy_trusted_btn_->setCursor(Qt::PointingHandCursor);
    policy_pin_btn_ = new QPushButton(tr("允许 PIN 接入"), segBox);
    policy_pin_btn_->setProperty("buttonRole", QStringLiteral("segment"));
    policy_pin_btn_->setCursor(Qt::PointingHandCursor);
    setButtonActive(policy_trusted_btn_, true);
    setButtonActive(policy_pin_btn_, false);
    segLayout->addWidget(policy_trusted_btn_, 1);
    segLayout->addWidget(policy_pin_btn_, 1);
    wanLayout->addWidget(segBox);

#ifdef Q_OS_MACOS
    auto* sleepRow = new QHBoxLayout;
    sleepRow->setSpacing(8);
    auto* sleepLbl = new QLabel(tr("待机防休眠（允许息屏）"), wanCard);
    sleepLbl->setProperty("textRole", QStringLiteral("secondary"));
    prevent_sleep_ = new ToggleSwitch(wanCard);
    sleepRow->addWidget(sleepLbl, 1);
    sleepRow->addWidget(prevent_sleep_);
    wanLayout->addLayout(sleepRow);
    connect(prevent_sleep_, &ToggleSwitch::toggled, this, [this](bool checked) {
        wan_config_.prevent_sleep_on_wan = checked;
        if (wan_store_) {
            try { wan_store_->save(wan_config_); } catch (...) {}
        }
        updatePowerAssertion();
    });
#endif

    side->addWidget(wanCard);

    // Contextual Host File Sending & Wayland options
    host_send_files_ = new QPushButton(tr("发送文件（等待控制端连入）"), sidebarBody);
    host_send_files_->setProperty("buttonRole", QStringLiteral("soft"));
    host_send_files_->setCursor(Qt::PointingHandCursor);
    host_send_files_->setEnabled(false);
    host_send_files_->setToolTip(tr("有控制端连入本机时，可点击发送文件或直接将文件拖入窗口"));
    side->addWidget(host_send_files_);

    sidebar_extra_layout_ = new QVBoxLayout;
    sidebar_extra_layout_->setContentsMargins(2, 0, 2, 0);
    sidebar_extra_layout_->setSpacing(6);
    side->addLayout(sidebar_extra_layout_);

    side->addStretch(1);

    // Compact Appearance Theme Switcher
    auto* themeRow = new QHBoxLayout;
    themeRow->setContentsMargins(2, 0, 2, 0);
    themeRow->setSpacing(8);
    auto* themeCap = new QLabel(tr("外观"), sidebarBody);
    themeCap->setProperty("textRole", QStringLiteral("section"));
    auto* themeSeg = new QFrame(sidebarBody);
    themeSeg->setObjectName(QStringLiteral("segmentedBox"));
    auto* themeSegLayout = new QHBoxLayout(themeSeg);
    themeSegLayout->setContentsMargins(3, 3, 3, 3);
    themeSegLayout->setSpacing(2);
    theme_system_btn_ = new QPushButton(tr("跟随系统"), themeSeg);
    theme_light_btn_ = new QPushButton(tr("浅色"), themeSeg);
    theme_dark_btn_ = new QPushButton(tr("深色"), themeSeg);
    for (auto* btn : {theme_system_btn_, theme_light_btn_, theme_dark_btn_}) {
        btn->setProperty("buttonRole", QStringLiteral("segment"));
        btn->setCursor(Qt::PointingHandCursor);
        themeSegLayout->addWidget(btn, 1);
    }
    themeRow->addWidget(themeCap);
    themeRow->addWidget(themeSeg, 1);
    side->addLayout(themeRow);
    refreshThemeButtons();

    sidebarScroll->setWidget(sidebarBody);
    sidebarOuter->addWidget(sidebarScroll);
    split->addWidget(sidebar);

    // ==================== RIGHT WORKSPACE: CONNECT & DEVICES ====================
    auto* workspace = new QWidget(root);
    auto* work = new QVBoxLayout(workspace);
    work->setContentsMargins(24, 20, 24, 16);
    work->setSpacing(16);

    // Permission Warning Banner
    permission_bar_ = new QFrame(workspace);
    permission_bar_->setObjectName(QStringLiteral("bannerWarn"));
    auto* permLayout = new QHBoxLayout(permission_bar_);
    permLayout->setContentsMargins(12, 9, 12, 9);
    permLayout->setSpacing(10);
    permission_text_ = valueLabel({}, permission_bar_);
    permission_text_->setWordWrap(true);
    auto* openSettingsBtn = new QPushButton(usesWaylandPortal()
        ? tr("授权屏幕与输入") : tr("打开权限设置"), permission_bar_);
    openSettingsBtn->setProperty("buttonRole", QStringLiteral("primary"));
    openSettingsBtn->setCursor(Qt::PointingHandCursor);
    auto* recheckBtn = new QPushButton(tr("重新检测"), permission_bar_);
    recheckBtn->setCursor(Qt::PointingHandCursor);
    permLayout->addWidget(permission_text_, 1);
    permLayout->addWidget(openSettingsBtn);
    permLayout->addWidget(recheckBtn);
    permission_bar_->hide();
    work->addWidget(permission_bar_);

    connect(recheckBtn, &QPushButton::clicked, this, [this] { refreshPermission(); });
    connect(openSettingsBtn, &QPushButton::clicked, this, [this] {
        if (!permissions_->canCaptureScreen()) {
            permissions_->requestScreenCapture();
        } else if (!permissions_->canInjectInput()) {
            permissions_->requestInputInjection();
        }
        refreshPermission();
    });

    // Proxy Warning Banner
    proxy_warning_bar_ = new QFrame(workspace);
    proxy_warning_bar_->setObjectName(QStringLiteral("bannerWarn"));
    auto* proxyLayout = new QHBoxLayout(proxy_warning_bar_);
    proxyLayout->setContentsMargins(12, 9, 12, 9);
    proxyLayout->setSpacing(10);
    proxy_warning_text_ = valueLabel(
        tr("检测到代理 TUN（如 Clash）可能干扰公网打洞，建议开启「直绑物理网卡」或在代理分流中放行信令服务器。"),
        proxy_warning_bar_);
    proxy_warning_text_->setWordWrap(true);
    auto* openWanCfgBtn = new QPushButton(tr("公网设置"), proxy_warning_bar_);
    openWanCfgBtn->setCursor(Qt::PointingHandCursor);
    proxyLayout->addWidget(proxy_warning_text_, 1);
    proxyLayout->addWidget(openWanCfgBtn);
    proxy_warning_bar_->hide();
    work->addWidget(proxy_warning_bar_);
    connect(openWanCfgBtn, &QPushButton::clicked, this, [this] { openWanSettingsDialog(); });

    // Quick Connect Hero Card
    auto* heroCard = new QFrame(workspace);
    heroCard->setObjectName(QStringLiteral("heroCard"));
    auto* heroLayout = new QVBoxLayout(heroCard);
    heroLayout->setContentsMargins(18, 16, 18, 15);
    heroLayout->setSpacing(10);

    auto* heroTop = new QHBoxLayout;
    auto* heroTitle = new QLabel(tr("快速连接远程设备"), heroCard);
    heroTitle->setProperty("textRole", QStringLiteral("cardTitle"));
    auto* heroHint = new QLabel(tr("支持局域网 IP、公网短 ID 或设备名片，连接后自动保存"), heroCard);
    heroHint->setProperty("textRole", QStringLiteral("muted"));
    heroTop->addWidget(heroTitle);
    heroTop->addStretch(1);
    heroTop->addWidget(heroHint);
    heroLayout->addLayout(heroTop);

    auto* connectRow = new QHBoxLayout;
    connectRow->setSpacing(8);
    address_ = new QLineEdit(heroCard);
    address_->setPlaceholderText(tr("输入 192.168.1.20:17890、短 ID（XXX-XXX-XXXX）或粘贴名片…"));
    address_->setAccessibleName(tr("远程地址或公网设备名片"));
    address_->setClearButtonEnabled(true);

    remote_pin_ = new QLineEdit(heroCard);
    configurePinField(*remote_pin_);
    remote_pin_->setPlaceholderText(tr("PIN（可选）"));
    remote_pin_->setAccessibleName(tr("远程 PIN"));
    remote_pin_->setToolTip(tr("首次连接输入被控端 6 位 PIN；已信任的设备可留空直接连"));
    remote_pin_->setFixedWidth(118);

    connect_manual_ = new QPushButton(tr("连接"), heroCard);
    connect_manual_->setProperty("buttonRole", QStringLiteral("primary"));
    connect_manual_->setCursor(Qt::PointingHandCursor);
    connect_manual_->setMinimumWidth(84);

    cancel_connection_ = new QPushButton(tr("取消连接"), heroCard);
    cancel_connection_->setProperty("buttonRole", QStringLiteral("danger"));
    cancel_connection_->setCursor(Qt::PointingHandCursor);
    cancel_connection_->hide();

    connectRow->addWidget(address_, 1);
    connectRow->addWidget(remote_pin_);
    connectRow->addWidget(connect_manual_);
    connectRow->addWidget(cancel_connection_);
    heroLayout->addLayout(connectRow);
    work->addWidget(heroCard);

    // Filter Tabs + Search + Add Device Toolbar
    auto* listBar = new QHBoxLayout;
    listBar->setSpacing(6);
    tab_all_ = new QPushButton(tr("全部"), workspace);
    tab_all_->setProperty("buttonRole", QStringLiteral("tab"));
    tab_all_->setCursor(Qt::PointingHandCursor);
    tab_saved_ = new QPushButton(tr("已保存"), workspace);
    tab_saved_->setProperty("buttonRole", QStringLiteral("tab"));
    tab_saved_->setCursor(Qt::PointingHandCursor);
    tab_lan_ = new QPushButton(tr("局域网在线"), workspace);
    tab_lan_->setProperty("buttonRole", QStringLiteral("tab"));
    tab_lan_->setCursor(Qt::PointingHandCursor);
    setButtonActive(tab_all_, true);

    search_input_ = new QLineEdit(workspace);
    search_input_->setPlaceholderText(tr("搜索名称、IP 或短 ID…"));
    search_input_->setClearButtonEnabled(true);
    search_input_->setMaximumWidth(220);

    add_device_btn_ = new QPushButton(tr("+ 添加设备"), workspace);
    add_device_btn_->setProperty("buttonRole", QStringLiteral("soft"));
    add_device_btn_->setCursor(Qt::PointingHandCursor);
    add_device_btn_->setToolTip(tr("手动保存一台局域网或公网常用设备"));

    listBar->addWidget(tab_all_);
    listBar->addWidget(tab_saved_);
    listBar->addWidget(tab_lan_);
    listBar->addStretch(1);
    listBar->addWidget(search_input_);
    listBar->addWidget(add_device_btn_);
    work->addLayout(listBar);

    // Device Cards Scroll Area
    auto* scroll = new QScrollArea(workspace);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->viewport()->setAutoFillBackground(false);
    device_list_container_ = new QWidget(scroll);
    device_list_container_->setAutoFillBackground(false);
    device_list_layout_ = new QVBoxLayout(device_list_container_);
    device_list_layout_->setContentsMargins(0, 2, 4, 8);
    device_list_layout_->setSpacing(10);
    scroll->setWidget(device_list_container_);
    work->addWidget(scroll, 1);

    statusBar()->setContentsMargins(4, 0, 4, 0);

    split->addWidget(workspace, 1);

    // ==================== WIRE SIGNALS ====================
    connect(host_enabled_, &ToggleSwitch::toggled, this, [this](bool enabled) { toggleHost(enabled); });
    connect(copy_pin_btn_, &QPushButton::clicked, this, [this] { copyPin(); });
    connect(refresh_pin_, &QPushButton::clicked, this, [this] { refreshPin(); });
    connect(copy_ip_btn_, &QPushButton::clicked, this, [this] { copyLanIp(); });
    connect(show_fingerprint_, &QPushButton::clicked, this, [this] {
        if (!identity_) return;
        try {
            QMessageBox box(QMessageBox::Information, tr("本机证书指纹"),
                groupFingerprint(text(identity_->getCertFingerprintSha256())), QMessageBox::Ok, this);
            box.setTextFormat(Qt::PlainText);
            box.setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
            box.exec();
        } catch (const std::exception& error) {
            statusBar()->showMessage(tr("读取指纹失败 · %1").arg(text(error.what())), 6000);
        }
    });
    connect(wan_enabled_, &ToggleSwitch::toggled, this, [this](bool enabled) { toggleWanStandby(enabled); });
    connect(copy_card_, &QPushButton::clicked, this, [this] { copyDeviceCard(); });
    connect(wan_settings_, &QPushButton::clicked, this, [this] { openWanSettingsDialog(); });
    connect(policy_trusted_btn_, &QPushButton::clicked, this, [this] { setWanAllowPinPolicy(false); });
    connect(policy_pin_btn_, &QPushButton::clicked, this, [this] { setWanAllowPinPolicy(true); });
    connect(theme_system_btn_, &QPushButton::clicked, this, [this] { selectThemeMode(static_cast<int>(ThemeMode::System)); });
    connect(theme_light_btn_, &QPushButton::clicked, this, [this] { selectThemeMode(static_cast<int>(ThemeMode::Light)); });
    connect(theme_dark_btn_, &QPushButton::clicked, this, [this] { selectThemeMode(static_cast<int>(ThemeMode::Dark)); });
    connect(host_send_files_, &QPushButton::clicked, this, [this] {
        if (!host_ || !host_->hasActiveSession()) return;
        std::vector<std::filesystem::path> paths;
        for (const auto& name : QFileDialog::getOpenFileNames(this, tr("发送文件给控制端"))) {
            paths.emplace_back(QFile::encodeName(name).constData());
        }
        sendFilesToViewer(paths);
    });

    connect(connect_manual_, &QPushButton::clicked, this, [this] { connectManual(); });
    connect(address_, &QLineEdit::returnPressed, this, [this] { connectManual(); });
    connect(remote_pin_, &QLineEdit::returnPressed, this, [this] { connectManual(); });
    connect(cancel_connection_, &QPushButton::clicked, this, [this] { stopViewer(tr("已取消连接")); });

    connect(tab_all_, &QPushButton::clicked, this, [this] { setDeviceFilter(DeviceFilter::All); });
    connect(tab_saved_, &QPushButton::clicked, this, [this] { setDeviceFilter(DeviceFilter::Saved); });
    connect(tab_lan_, &QPushButton::clicked, this, [this] { setDeviceFilter(DeviceFilter::Lan); });
    connect(search_input_, &QLineEdit::textChanged, this, [this] { rebuildDeviceList(); });
    connect(add_device_btn_, &QPushButton::clicked, this, [this] { openDeviceEditorDialog(); });
}

void MainWindow::selectThemeMode(int modeValue) {
    if (!qApp) return;
    const auto mode = static_cast<ThemeMode>(modeValue);
    applying_theme_ = true;
    setThemeMode(*qApp, mode);
    applying_theme_ = false;
    refreshThemeButtons();
}

void MainWindow::refreshThemeButtons() {
    const auto mode = currentThemeMode();
    setButtonActive(theme_system_btn_, mode == ThemeMode::System);
    setButtonActive(theme_light_btn_, mode == ThemeMode::Light);
    setButtonActive(theme_dark_btn_, mode == ThemeMode::Dark);
}

void MainWindow::changeEvent(QEvent* event) {
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::ApplicationPaletteChange && !applying_theme_ && qApp &&
        currentThemeMode() == ThemeMode::System) {
        applying_theme_ = true;
        applyAppTheme(*qApp);
        applying_theme_ = false;
        update();
    }
}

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
    if (closing_) return;
    closing_ = true;
    if (ssh_probe_.joinable()) ssh_probe_.join();
    if (privacy_probe_.joinable()) privacy_probe_.join();
#ifdef LANREMOTE_HAS_WAYLAND
    if (portal_status_) {
        if (auto portal = waylandClipboardPortal()) portal->setPermissionLostCallback({});
    }
#endif
    updateClipboardSessionState();
    if (tray_) tray_->hide();
    stopViewer();
    if (wan_host_) wan_host_->stop();
    if (power_assertion_) power_assertion_->setActive(false);
    discovery_->stop();
    if (host_) {
        host_->setSessionStateCallback({}, {});
        host_->stop();
    }
}

void MainWindow::setupTray() {
    if (!QSystemTrayIcon::isSystemTrayAvailable()) return;
    tray_ = new QSystemTrayIcon(windowIcon(), this);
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
        QMessageBox::information(this, tr("当前 PIN"), formatPinSpaced(pin_));
    });
    auto* copyPinAct = menu->addAction(tr("复制当前 PIN"));
    connect(copyPinAct, &QAction::triggered, this, [this] { clipboard_->copyLocalText(pin_); });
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

void MainWindow::updateHostSendButton() {
    const bool ready = host_session_active_ && !closing_ && host_ && host_->hasActiveSession();
    host_send_files_->setEnabled(ready);
    host_send_files_->setText(ready ? tr("发送文件给当前控制端…") : tr("发送文件（等待控制端连入）"));
}

void MainWindow::updateClipboardSessionState() {
    clipboard_->setActiveSession(!closing_ && (viewer_ || host_session_active_));
}

void MainWindow::refreshPermission() {
    const bool capture = permissions_->canCaptureScreen();
    const bool input = permissions_->canInjectInput();
    if (portal_status_) {
        if (capture && input) portal_status_->stop();
        else if (!portal_status_->isActive()) portal_status_->start();
    }
    permission_bar_->setVisible(!capture || !input);
    QStringList missing;
    if (!capture) missing.append(tr("屏幕录制"));
    if (!input) missing.append(tr("输入控制"));
    permission_text_->setText(tr("本机被控需要系统授权：%1").arg(missing.join(tr("、"))));
    probePrivacyStatus();
}

void MainWindow::probePrivacyStatus() {
    if (!privacy_curtain_ || !privacy_status_ || closing_ || privacy_probe_running_) return;
    privacy_probe_running_ = true;
    privacy_probe_ = std::jthread([this] {
        PrivacyCapabilities caps;
        try {
            caps = privacy_curtain_->capabilities();
        } catch (const std::exception& error) {
            caps.detail = error.what();
        }
        QMetaObject::invokeMethod(this, [this, caps = std::move(caps)] {
            privacy_probe_running_ = false;
            if (closing_ || !privacy_status_) return;
            if (caps.supported) {
                auto backend = tr("物理显示器");
                if (caps.backend == "macos-sck-curtain") backend = tr("macOS 纯黑幕布");
                if (caps.backend == "wayland-mutter-gamma") backend = tr("GNOME Wayland 硬件黑屏");
                if (caps.backend == "x11-xrandr-gamma") backend = tr("X11 硬件黑屏");
                if (caps.backend == "linux-logind-backlight") backend = tr("内置屏背光");
                if (caps.backend == "linux-ddc-ci") backend = tr("DDC/CI 外接屏");
                auto description = tr("防窥就绪：%1").arg(backend);
                if (caps.supports_input_lock) description += tr(" · 支持锁本地键鼠");
                if (caps.supports_audio_mute) description += tr(" · 支持自动静音");
                privacy_status_->setText(description);
            } else {
                privacy_status_->setText(tr("当前桌面环境不支持物理黑屏防窥（%1）").arg(text(caps.detail)));
            }
        }, Qt::QueuedConnection);
    });
}

void MainWindow::probeLocalSsh() {
    ssh_status_->setVisible(wan_config_.ssh_tunnel_enabled);
    if (!wan_config_.ssh_tunnel_enabled || ssh_probe_running_) return;
    ssh_status_->setText(tr("正在检测本机 SSH 服务…"));
    ssh_probe_running_ = true;
    ssh_probe_ = std::jthread([this, port = wan_config_.ssh_port] {
        bool reachable = false;
        try {
            reachable = SshTunnelManager::probeLocalSsh(port);
        } catch (const std::exception&) {
        }
        QMetaObject::invokeMethod(this, [this, port, reachable] {
            ssh_probe_running_ = false;
            if (closing_ || !wan_config_.ssh_tunnel_enabled) return;
            ssh_status_->setText(reachable
                ? tr("SSH 通道已就绪 · 127.0.0.1:%1（仅限已信任设备）").arg(port)
                : tr("未检测到本机 SSH 服务（Ubuntu 请安装 openssh-server；macOS 请在系统设置→通用→共享开启远程登录）"));
        }, Qt::QueuedConnection);
    });
}

void MainWindow::openVsCodeSsh(const QString& alias) {
    QString code = QStandardPaths::findExecutable(QStringLiteral("code"));
#ifdef __APPLE__
    if (code.isEmpty()) {
        for (const auto& candidate : {
                 QStringLiteral("/usr/local/bin/code"),
                 QStringLiteral("/opt/homebrew/bin/code"),
                 QStringLiteral("/Applications/Visual Studio Code.app/Contents/Resources/app/bin/code")}) {
            const QFileInfo info(candidate);
            if (info.exists() && info.isExecutable()) {
                code = candidate;
                break;
            }
        }
    }
#endif
    const auto authority = QStringLiteral("ssh-remote+") + alias;
    if ((!code.isEmpty() && QProcess::startDetached(code, {QStringLiteral("--remote"), authority})) ||
        QDesktopServices::openUrl(QUrl(QStringLiteral("vscode://vscode-remote/") + authority))) {
        return;
    }
    statusBar()->showMessage(tr("无法启动 VS Code · %1").arg(alias), 6000);
}

void MainWindow::configureSsh(const std::string& deviceId) {
    const auto saved = SavedDeviceStore::findById(saved_devices_, deviceId);
    if (!saved || !trust_ || saved->fingerprint.empty() || !trust_->contains(saved->fingerprint)) return;
    const auto shortId = SavedDeviceStore::deriveShortId(saved->fingerprint);
    QDialog dialog(this);
    dialog.setWindowTitle(tr("配置 VS Code / SSH · %1").arg(text(saved->name)));
    auto* layout = new QVBoxLayout(&dialog);
    auto* fields = new QFormLayout;
    auto* alias = new QLineEdit(text(saved->ssh_alias.empty() ? suggestSshAlias(saved->name, shortId) : saved->ssh_alias), &dialog);
    auto* user = new QLineEdit(text(saved->ssh_user), &dialog);
    auto* mode = new QComboBox(&dialog);
    mode->addItem(tr("跟随设备设置"), text(SavedDeviceStore::modeToString(saved->mode)));
    mode->addItem(tr("自动"), QStringLiteral("auto"));
    mode->addItem(tr("仅局域网"), QStringLiteral("lan"));
    mode->addItem(tr("仅公网"), QStringLiteral("wan"));
    fields->addRow(tr("SSH 别名"), alias);
    fields->addRow(tr("远程用户名"), user);
    fields->addRow(tr("连接方式"), mode);
    layout->addLayout(fields);
    auto* preview = new QPlainTextEdit(&dialog);
    preview->setReadOnly(true);
    preview->setAccessibleName(tr("SSH 配置预览"));
    layout->addWidget(preview);
    auto* actions = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto* write = actions->addButton(tr("写入 ~/.ssh/config"), QDialogButtonBox::ActionRole);
    auto* copy = actions->addButton(tr("复制配置片段"), QDialogButtonBox::ActionRole);
    auto* open = actions->addButton(tr("用 VS Code 打开"), QDialogButtonBox::ActionRole);
    layout->addWidget(actions);
    const auto entry = [&] {
        return SshConfigEntry{deviceId, alias->text().toStdString(), user->text().toStdString(), shortId,
                              QCoreApplication::applicationFilePath().toStdString(),
                              mode->currentData().toString().toStdString()};
    };
    const auto updatePreview = [&] {
        bool valid = true;
        try {
            preview->setPlainText(text(formatSshConfigBlock(entry())));
        } catch (const std::exception& error) {
            preview->setPlainText(text(error.what()));
            valid = false;
        }
        write->setEnabled(valid);
        copy->setEnabled(valid);
        open->setEnabled(valid);
    };
    std::string lastWritten;
    bool changed = false;
    const auto save = [&] {
        try {
            auto values = entry();
            auto block = formatSshConfigBlock(values);
            if (block == lastWritten) return true;
            auto devices = saved_devices_;
            const auto device = std::ranges::find_if(devices, [&](const auto& d) { return d.id == deviceId; });
            if (device == devices.end() || device->fingerprint != saved->fingerprint ||
                !trust_->contains(saved->fingerprint)) {
                throw std::runtime_error("SSH device is no longer trusted");
            }
            device->ssh_alias = values.alias;
            device->ssh_user = values.user;
            saved_store_->save(devices);
            try {
                upsertSshConfig(std::filesystem::path(QDir::homePath().toStdString()) / ".ssh" / "config", values);
            } catch (...) {
                saved_store_->save(saved_devices_);
                throw;
            }
            saved_devices_ = std::move(devices);
            lastWritten = std::move(block);
            changed = true;
            statusBar()->showMessage(tr("已写入 SSH 配置 · 可用 ssh-copy-id %1 配置公钥免密").arg(alias->text()), 7000);
            return true;
        } catch (const std::exception& error) {
            QMessageBox::warning(&dialog, tr("无法写入 SSH 配置"), text(error.what()));
            return false;
        }
    };
    connect(alias, &QLineEdit::textChanged, &dialog, updatePreview);
    connect(user, &QLineEdit::textChanged, &dialog, updatePreview);
    connect(mode, &QComboBox::currentIndexChanged, &dialog, updatePreview);
    connect(actions, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(write, &QPushButton::clicked, &dialog, [&] { save(); });
    connect(copy, &QPushButton::clicked, &dialog, [&] { clipboard_->copyLocalText(preview->toPlainText()); });
    connect(open, &QPushButton::clicked, &dialog, [&] {
        if (save()) {
            openVsCodeSsh(alias->text());
            dialog.accept();
        }
    });
    updatePreview();
    dialog.resize(610, 460);
    dialog.exec();
    if (changed) rebuildDeviceList();
}

void MainWindow::toggleHost(bool enabled) {
    if (!host_ || closing_) return;
    if (enabled) {
        try {
            host_->start(pin_.toStdString(), "0.0.0.0", defaultPort);
            host_dot_->setTone(StatusTone::Success);
            host_state_->setText(tr("正在监听 · 端口 %1").arg(host_->port()));
        } catch (const std::exception& error) {
            const QSignalBlocker blocker(host_enabled_);
            host_enabled_->setChecked(false);
            host_dot_->setTone(StatusTone::Danger);
            host_state_->setText(tr("监听失败 · %1").arg(text(error.what())));
        }
    } else {
        if (wan_host_) wan_host_->stop();
        host_->stop();
        host_dot_->setTone(StatusTone::Muted);
        host_state_->setText(tr("已停止"));
    }
    if (enabled && wan_enabled_->isChecked()) {
        toggleWanStandby(true);
    }
    updatePowerAssertion();
    refreshWanStatus();
    restartDiscovery();
}

void MainWindow::toggleWanStandby(bool enabled) {
    if (!wan_host_ || closing_) return;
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
        statusBar()->showMessage(tr("请先开启「本机被控服务」再启用公网 P2P 待机。"), 5000);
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
        if (wan_store_) wan_store_->save(wan_config_);
    } catch (const std::exception& error) {
        const QSignalBlocker blocker(wan_enabled_);
        wan_enabled_->setChecked(false);
        wan_config_.enabled = false;
        wan_dot_->setTone(StatusTone::Danger);
        wan_status_label_->setText(tr("启动失败 · %1").arg(text(error.what())));
        statusBar()->showMessage(tr("公网待机启动失败 · %1").arg(text(error.what())), 6000);
    }
    updatePowerAssertion();
    refreshWanStatus();
}

void MainWindow::setWanAllowPinPolicy(bool allowPin) {
    if (wan_allow_pin_mode_ == allowPin) return;
    wan_allow_pin_mode_ = allowPin;
    setButtonActive(policy_trusted_btn_, !allowPin);
    setButtonActive(policy_pin_btn_, allowPin);
    applyWanAccessPolicy();
}

void MainWindow::applyWanAccessPolicy() {
    wan_config_.access_policy = wan_allow_pin_mode_ ? "trusted_or_pin" : "trusted_only";
    if (host_) {
        host_->setWanAccessPolicy(wan_allow_pin_mode_ ? WanAccessPolicy::TrustedOrPin : WanAccessPolicy::TrustedOnly);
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
    if (!power_assertion_) return;
    const bool active = !closing_ && host_enabled_ && host_enabled_->isChecked() &&
        wan_enabled_ && wan_enabled_->isChecked() && wan_host_ && wan_host_->status().active &&
        wan_config_.prevent_sleep_on_wan;
    power_assertion_->setActive(active);
}

void MainWindow::refreshWanStatus() {
    if (!wan_status_label_ || !wan_dot_) return;
    if (!wan_host_ || !wan_enabled_ || !wan_enabled_->isChecked()) {
        wan_dot_->setTone(StatusTone::Muted);
        wan_status_label_->setText(tr("未启用公网待机"));
        proxy_warning_bar_->hide();
        return;
    }
    const auto st = wan_host_->status();
    if (!st.active) {
        wan_dot_->setTone(StatusTone::Danger);
        wan_status_label_->setText(st.error.empty() ? tr("公网未就绪") : tr("异常 · %1").arg(text(st.error)));
        proxy_warning_bar_->hide();
        return;
    }
    QStringList parts;
    if (st.signal.v4_online || st.signal.v6_online) {
        wan_dot_->setTone(StatusTone::Success);
        parts.append(tr("公网就绪"));
    } else if (st.signal.suspected_proxy_interference) {
        wan_dot_->setTone(StatusTone::Warning);
        parts.append(tr("信令受阻（疑似代理）"));
    } else {
        wan_dot_->setTone(StatusTone::Info);
        parts.append(tr("正在注册信令"));
    }
    parts.append(st.signal.v6_online ? tr("IPv6 ✓") : tr("IPv6 —"));
    parts.append(st.signal.v4_online ? tr("IPv4 ✓") : tr("IPv4 —"));
    parts.append(natTypeLabel(st.signal.nat_type));
    if (!st.bound_interface.empty()) {
        parts.append(tr("直绑 %1").arg(text(st.bound_interface)));
    }
    wan_status_label_->setText(parts.join(QStringLiteral(" · ")));

    const bool showProxyWarn = ((!wan_config_.bypass_tun_proxy || st.bound_interface.empty()) && st.proxy_tun_detected) ||
        st.signal.suspected_proxy_interference;
    proxy_warning_bar_->setVisible(showProxyWarn);
}

void MainWindow::copyPin() {
    if (!clipboard_ || pin_.isEmpty()) return;
    clipboard_->copyLocalText(pin_);
    flashButtonCopied(copy_pin_btn_, tr("复制"));
    statusBar()->showMessage(tr("已复制临时 PIN"), 3000);
}

void MainWindow::copyLanIp() {
    if (!clipboard_) return;
    const auto ip = primaryLocalIpv4();
    if (ip == QStringLiteral("—")) return;
    const auto endpoint = host_ && host_->port() ? QStringLiteral("%1:%2").arg(ip).arg(host_->port()) : ip;
    clipboard_->copyLocalText(endpoint);
    flashButtonCopied(copy_ip_btn_, tr("复制"));
    statusBar()->showMessage(tr("已复制局域网地址：%1").arg(endpoint), 3000);
}

void MainWindow::copyDeviceCard() {
    if (!identity_ || local_short_id_.isEmpty()) return;
    const auto card = WanConfigStore::formatDeviceCard(
        local_short_id_.toStdString(),
        identity_->getCertFingerprintSha256(),
        local_name_.toStdString());
    clipboard_->copyLocalText(text(card));
    flashButtonCopied(copy_card_, tr("复制名片"));
    statusBar()->showMessage(tr("已复制公网设备名片（短 ID：%1，含完整指纹）").arg(local_short_id_), 5000);
}

void MainWindow::openWanSettingsDialog() {
    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("公网信令设置"));
    dialog->setMinimumWidth(460);

    auto* outer = new QVBoxLayout(dialog);
    outer->setContentsMargins(20, 18, 20, 16);
    outer->setSpacing(14);

    auto* heading = new QLabel(tr("配置私有公网信令服务器"), dialog);
    heading->setProperty("textRole", QStringLiteral("cardTitle"));
    auto* desc = new QLabel(tr("用于公网 P2P 打洞与加密中继兜底，共享密钥仅保存在本机 0600 配置文件中。"), dialog);
    desc->setProperty("textRole", QStringLiteral("muted"));
    desc->setWordWrap(true);
    outer->addWidget(heading);
    outer->addWidget(desc);

    auto* form = new QFormLayout;
    form->setSpacing(10);
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);

    auto* serverHost = new QLineEdit(text(wan_config_.signal_host), dialog);
    serverHost->setPlaceholderText(tr("如 203.0.113.10 或 signal.example.com"));
    auto* serverPort = new QSpinBox(dialog);
    serverPort->setRange(1, 65535);
    serverPort->setValue(wan_config_.signal_port ? wan_config_.signal_port : signal::mainPort);
    auto* auxPort = new QSpinBox(dialog);
    auxPort->setRange(1, 65535);
    auxPort->setValue(wan_config_.signal_aux_port ? wan_config_.signal_aux_port : signal::auxiliaryPort);
    auto* serverV6 = new QLineEdit(text(wan_config_.signal_ipv6_host), dialog);
    serverV6->setPlaceholderText(tr("可选，原生 IPv6 地址"));

    auto* pskRow = new QHBoxLayout;
    pskRow->setSpacing(6);
    auto* pskField = new QLineEdit(text(wan_config_.psk_hex), dialog);
    pskField->setEchoMode(QLineEdit::Password);
    pskField->setPlaceholderText(tr("64 位十六进制 PSK"));
    auto* togglePsk = new QPushButton(tr("显示"), dialog);
    togglePsk->setProperty("buttonRole", QStringLiteral("ghost"));
    togglePsk->setCursor(Qt::PointingHandCursor);
    connect(togglePsk, &QPushButton::clicked, dialog, [pskField, togglePsk] {
        const bool hidden = pskField->echoMode() == QLineEdit::Password;
        pskField->setEchoMode(hidden ? QLineEdit::Normal : QLineEdit::Password);
        togglePsk->setText(hidden ? tr("隐藏") : tr("显示"));
    });
    pskRow->addWidget(pskField, 1);
    pskRow->addWidget(togglePsk);

    auto* bypassTun = new QCheckBox(tr("公网直绑物理网卡绕过代理 TUN（推荐）"), dialog);
    bypassTun->setChecked(wan_config_.bypass_tun_proxy);

    form->addRow(tr("信令服务器"), serverHost);
    form->addRow(tr("主端口 (UDP)"), serverPort);
    form->addRow(tr("辅端口 (UDP)"), auxPort);
    form->addRow(tr("IPv6 地址"), serverV6);
    form->addRow(tr("共享密钥 PSK"), pskRow);
    form->addRow(QString(), bypassTun);

#ifdef Q_OS_MACOS
    auto* preventSleep = new QCheckBox(tr("公网待机防系统休眠（允许息屏）"), dialog);
    preventSleep->setChecked(wan_config_.prevent_sleep_on_wan);
    form->addRow(QString(), preventSleep);
#endif

    outer->addLayout(form);

    auto* actions = new QHBoxLayout;
    actions->addStretch(1);
    auto* cancelBtn = new QPushButton(tr("取消"), dialog);
    auto* saveBtn = new QPushButton(tr("保存设置"), dialog);
    saveBtn->setProperty("buttonRole", QStringLiteral("primary"));
    saveBtn->setDefault(true);
    actions->addWidget(cancelBtn);
    actions->addWidget(saveBtn);
    outer->addLayout(actions);

    connect(cancelBtn, &QPushButton::clicked, dialog, &QDialog::reject);
    connect(saveBtn, &QPushButton::clicked, dialog, [=, this] {
        const auto pskText = pskField->text().trimmed().toStdString();
        if (!pskText.empty()) {
            signal::Key key{};
            if (!WanConfigStore::parsePskHex(pskText, key)) {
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

void MainWindow::openDeviceEditorDialog(const std::optional<SavedDevice>& existing) {
    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(existing ? tr("编辑设备信息") : tr("添加常用设备"));
    dialog->setMinimumWidth(450);

    auto* outer = new QVBoxLayout(dialog);
    outer->setContentsMargins(20, 18, 20, 16);
    outer->setSpacing(14);

    auto* heading = new QLabel(existing ? tr("修改设备备注与连接方式") : tr("保存一台局域网或公网设备"), dialog);
    heading->setProperty("textRole", QStringLiteral("cardTitle"));
    auto* sub = new QLabel(tr("可同时填写局域网地址与公网短 ID / 名片，便于在不同网络环境一键重连。"), dialog);
    sub->setProperty("textRole", QStringLiteral("muted"));
    sub->setWordWrap(true);
    outer->addWidget(heading);
    outer->addWidget(sub);

    auto* form = new QFormLayout;
    form->setSpacing(10);
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);

    auto* nameEdit = new QLineEdit(existing ? text(existing->name) : QString{}, dialog);
    nameEdit->setPlaceholderText(tr("如：公司电脑 / 家里 MacBook（可留空）"));

    QString initialLan;
    if (existing && !existing->lan_host.empty()) {
        initialLan = existing->lan_port && existing->lan_port != defaultPort
            ? QStringLiteral("%1:%2").arg(text(existing->lan_host)).arg(existing->lan_port)
            : text(existing->lan_host);
    }
    auto* lanEdit = new QLineEdit(initialLan, dialog);
    lanEdit->setPlaceholderText(tr("如 192.168.1.25 或 192.168.1.25:17890"));

    QString initialWan;
    if (existing) {
        if (!existing->fingerprint.empty() && !existing->short_id.empty()) {
            initialWan = text(WanConfigStore::formatDeviceCard(existing->short_id, existing->fingerprint));
        } else if (!existing->short_id.empty()) {
            initialWan = text(existing->short_id);
        } else if (!existing->fingerprint.empty()) {
            initialWan = text(existing->fingerprint);
        }
    }
    auto* wanEdit = new QLineEdit(initialWan, dialog);
    wanEdit->setPlaceholderText(tr("公网短 ID（XXX-XXX-XXXX）或完整设备名片"));

    auto* modeCombo = new QComboBox(dialog);
    modeCombo->addItem(tr("智能优选（优先局域网，自动切换公网）"), static_cast<int>(SavedConnectionMode::Auto));
    modeCombo->addItem(tr("仅局域网连接"), static_cast<int>(SavedConnectionMode::LanOnly));
    modeCombo->addItem(tr("仅公网连接"), static_cast<int>(SavedConnectionMode::WanOnly));
    if (existing) {
        const int idx = modeCombo->findData(static_cast<int>(existing->mode));
        if (idx >= 0) modeCombo->setCurrentIndex(idx);
    }

    auto* pinCheck = new QCheckBox(tr("置顶显示在设备列表顶部"), dialog);
    if (existing) pinCheck->setChecked(existing->pinned);

    form->addRow(tr("设备备注"), nameEdit);
    form->addRow(tr("局域网地址"), lanEdit);
    form->addRow(tr("公网标识"), wanEdit);
    form->addRow(tr("默认连接方式"), modeCombo);
    form->addRow(QString(), pinCheck);
    outer->addLayout(form);

    auto* actions = new QHBoxLayout;
    actions->addStretch(1);
    auto* cancelBtn = new QPushButton(tr("取消"), dialog);
    auto* saveBtn = new QPushButton(tr("保存"), dialog);
    saveBtn->setProperty("buttonRole", QStringLiteral("primary"));
    saveBtn->setDefault(true);
    actions->addWidget(cancelBtn);
    actions->addWidget(saveBtn);
    outer->addLayout(actions);

    connect(cancelBtn, &QPushButton::clicked, dialog, &QDialog::reject);
    connect(saveBtn, &QPushButton::clicked, dialog, [=, this] {
        SavedDevice device = existing.value_or(SavedDevice{});
        const auto nameText = nameEdit->text().trimmed();
        device.name = nameText.toStdString();
        device.custom_name = existing ? (existing->custom_name || (!nameText.isEmpty() && device.name != existing->name))
                                      : !nameText.isEmpty();

        const auto lanRaw = lanEdit->text().trimmed();
        if (!lanRaw.isEmpty()) {
            std::string h;
            std::uint16_t p = defaultPort;
            if (!parseHostPortInput(lanRaw, h, p)) {
                QMessageBox::warning(dialog, tr("局域网地址格式错误"),
                    tr("请输入有效的 IP 或 IP:端口（例如 192.168.1.25 或 192.168.1.25:17890）。"));
                return;
            }
            device.lan_host = std::move(h);
            device.lan_port = p;
        } else {
            device.lan_host.clear();
            device.lan_port = defaultPort;
        }

        const auto wanRaw = wanEdit->text().trimmed();
        if (!wanRaw.isEmpty()) {
            const auto card = WanConfigStore::parseDeviceCard(wanRaw.toStdString());
            if (!card) {
                QMessageBox::warning(dialog, tr("公网标识格式错误"),
                    tr("请输入有效的公网短 ID（XXX-XXX-XXXX）、完整指纹或 lanremote://wan/... 设备名片。"));
                return;
            }
            const std::string prevShortId = device.short_id;
            device.short_id = card->short_id;
            if (!card->fingerprint.empty()) {
                device.fingerprint = card->fingerprint;
            } else if (!prevShortId.empty() && card->short_id != prevShortId) {
                device.fingerprint.clear();
            }
            if (device.name.empty() && !card->name.empty()) {
                device.name = card->name;
                device.custom_name = false;
            }
        } else {
            device.short_id.clear();
            device.fingerprint.clear();
        }

        if (device.lan_host.empty() && device.short_id.empty() && device.fingerprint.empty()) {
            QMessageBox::warning(dialog, tr("缺少连接信息"),
                tr("请至少填写「局域网地址」或「公网标识」中的一项。"));
            return;
        }

        device.mode = static_cast<SavedConnectionMode>(modeCombo->currentData().toInt());
        device.pinned = pinCheck->isChecked();

        SavedDeviceStore::upsertManual(saved_devices_, std::move(device));
        saveDevicesToDisk();
        rebuildDeviceList();
        statusBar()->showMessage(existing ? tr("已更新设备信息") : tr("已添加到常用设备"), 4000);
        dialog->accept();
    });

    dialog->exec();
}

void MainWindow::promptPinAndConnect(const QString& title, const QString& subtitle,
                                     std::function<void(const QString& pin)> onSubmit) {
    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("连接远程设备"));
    dialog->setMinimumWidth(360);

    auto* outer = new QVBoxLayout(dialog);
    outer->setContentsMargins(20, 18, 20, 16);
    outer->setSpacing(12);

    auto* head = new QLabel(title, dialog);
    head->setProperty("textRole", QStringLiteral("cardTitle"));
    auto* sub = new QLabel(subtitle, dialog);
    sub->setProperty("textRole", QStringLiteral("muted"));
    sub->setWordWrap(true);
    outer->addWidget(head);
    outer->addWidget(sub);

    auto* pinEdit = new QLineEdit(dialog);
    configurePinField(*pinEdit);
    pinEdit->setPlaceholderText(tr("输入被控端 6 位 PIN（已信任设备可留空）"));
    outer->addWidget(pinEdit);

    auto* actions = new QHBoxLayout;
    actions->addStretch(1);
    auto* cancelBtn = new QPushButton(tr("取消"), dialog);
    auto* okBtn = new QPushButton(tr("连接"), dialog);
    okBtn->setProperty("buttonRole", QStringLiteral("primary"));
    okBtn->setDefault(true);
    actions->addWidget(cancelBtn);
    actions->addWidget(okBtn);
    outer->addLayout(actions);

    connect(pinEdit, &QLineEdit::textChanged, dialog, [pinEdit, okBtn] {
        okBtn->setEnabled(acceptablePin(*pinEdit));
    });
    connect(cancelBtn, &QPushButton::clicked, dialog, &QDialog::reject);
    connect(okBtn, &QPushButton::clicked, dialog, &QDialog::accept);
    connect(pinEdit, &QLineEdit::returnPressed, dialog, [okBtn, dialog] {
        if (okBtn->isEnabled()) dialog->accept();
    });
    connect(dialog, &QDialog::accepted, this, [pinEdit, submit = std::move(onSubmit)] {
        if (acceptablePin(*pinEdit) && submit) {
            submit(pinEdit->text());
        }
    });
    dialog->open();
    pinEdit->setFocus();
}

void MainWindow::refreshPin() {
    try {
        const auto new_pin = generatePin6();
        if (host_) host_->setPin(new_pin);
        pin_ = text(new_pin);
        pin_label_->setText(formatPinSpaced(pin_));
        statusBar()->showMessage(tr("已刷新本机临时 PIN"), 3000);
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
                if (!closing_) observeDevice(device);
            }, Qt::QueuedConnection);
        }, std::move(advertisement));
        statusBar()->showMessage(tr("正在扫描局域网设备…"), 4000);
    } catch (const std::exception& error) {
        statusBar()->showMessage(tr("局域网扫描不可用 · %1").arg(text(error.what())));
    }
}

void MainWindow::observeDevice(const DeviceInfo& device) {
    const auto host = text(device.host);
    const auto prefix = text(device.fingerprint_prefix);
    if (!prefix.isEmpty() && prefix == fingerprint_prefix_) {
        return;
    }
    const auto now = monotonicMilliseconds();
    bool changed = false;
    auto found = std::ranges::find_if(discovered_peers_, [&](const DiscoveredPeer& p) {
        return p.host == host && p.port == device.port;
    });
    if (found == discovered_peers_.end()) {
        discovered_peers_.push_back({text(device.device_name), host, device.port, device.os, prefix, now});
        changed = true;
    } else {
        const auto newName = text(device.device_name);
        if (found->name != newName || found->os != device.os || found->fingerprint_prefix != prefix) {
            found->name = newName;
            found->os = device.os;
            found->fingerprint_prefix = prefix;
            changed = true;
        }
        found->last_seen_ms = now;
    }
    if (changed) {
        rebuildDeviceList();
    }
}

void MainWindow::expireDevices() {
    const auto addresses = allLocalIpv4();
    if (lan_ipv4_label_->text() != addresses) {
        lan_ipv4_label_->setText(addresses);
    }
    const auto now = monotonicMilliseconds();
    const auto before = discovered_peers_.size();
    std::erase_if(discovered_peers_, [&](const DiscoveredPeer& peer) {
        const auto hostStr = peer.host.toStdString();
        asio::error_code error;
        const auto addr = asio::ip::make_address_v4(hostStr, error);
        const bool offSubnet = !error && signal::isPrivateV4(toSignalEndpoint({addr, 1})) && !isLocalLanPeer(hostStr);
        return (now - peer.last_seen_ms > 12'000) || offSubnet;
    });
    const bool expired = discovered_peers_.size() != before;
    const bool timeTick = !saved_devices_.empty() && (now - last_relative_refresh_ms_ > 60'000);
    if (expired || timeTick) {
        rebuildDeviceList();
    }
}

void MainWindow::setDeviceFilter(DeviceFilter filter) {
    if (filter_ == filter) return;
    filter_ = filter;
    setButtonActive(tab_all_, filter_ == DeviceFilter::All);
    setButtonActive(tab_saved_, filter_ == DeviceFilter::Saved);
    setButtonActive(tab_lan_, filter_ == DeviceFilter::Lan);
    rebuildDeviceList();
}

std::optional<MainWindow::DiscoveredPeer> MainWindow::findLiveLanMatch(const SavedDevice& saved) const {
    const auto fpPrefix = !saved.fingerprint.empty() ? text(saved.fingerprint).left(12) : QString{};
    if (!fpPrefix.isEmpty()) {
        for (const auto& peer : discovered_peers_) {
            if (!peer.fingerprint_prefix.isEmpty() && peer.fingerprint_prefix == fpPrefix) {
                return peer;
            }
        }
    }
    if (!saved.lan_host.empty()) {
        const auto savedHost = text(saved.lan_host);
        for (const auto& peer : discovered_peers_) {
            if (peer.host == savedHost && peer.port == saved.lan_port) {
                return peer;
            }
        }
    }
    return std::nullopt;
}

void MainWindow::rebuildDeviceList() {
    last_relative_refresh_ms_ = monotonicMilliseconds();

    // Update tab labels with live counts
    tab_saved_->setText(tr("已保存 (%1)").arg(saved_devices_.size()));
    tab_lan_->setText(tr("局域网在线 (%1)").arg(discovered_peers_.size()));

    // Clear existing cards
    while (auto* item = device_list_layout_->takeAt(0)) {
        if (auto* w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }

    const QString query = search_input_ ? search_input_->text().trimmed().toLower() : QString{};
    const bool busy = viewer_ || connect_worker_.joinable() || !identity_ || !trust_;

    const auto matchesQuery = [&](const QString& title, const QString& host, const QString& shortId, OsType os) {
        if (query.isEmpty()) return true;
        if (title.toLower().contains(query)) return true;
        if (host.toLower().contains(query)) return true;
        if (shortId.toLower().contains(query)) return true;
        if (os == OsType::MacOS && QStringLiteral("macos").contains(query)) return true;
        if (os == OsType::Linux && QStringLiteral("linux").contains(query)) return true;
        return false;
    };

    auto addSectionHeader = [&](const QString& label) {
        auto* header = new QLabel(label, device_list_container_);
        header->setProperty("textRole", QStringLiteral("section"));
        header->setContentsMargins(4, 4, 0, 0);
        device_list_layout_->addWidget(header);
    };

    int renderedCards = 0;

    // 1. Saved Devices Section (in All & Saved views)
    if (filter_ == DeviceFilter::All || filter_ == DeviceFilter::Saved) {
        std::vector<const SavedDevice*> visibleSaved;
        for (const auto& d : saved_devices_) {
            if (matchesQuery(text(d.name), text(d.lan_host), text(d.short_id), d.os)) {
                visibleSaved.push_back(&d);
            }
        }
        if (!visibleSaved.empty()) {
            if (filter_ == DeviceFilter::All) {
                addSectionHeader(tr("已保存的设备"));
            }
            for (const auto* d : visibleSaved) {
                DeviceCardData card;
                card.is_saved = true;
                card.saved_id = text(d->id);
                card.title = text(d->name);
                card.os = d->os;
                card.lan_host = text(d->lan_host);
                card.lan_port = d->lan_port;
                card.short_id = text(d->short_id);
                card.fingerprint = text(d->fingerprint);
                card.ssh_alias = text(d->ssh_alias);
                card.ssh_user = text(d->ssh_user);
                card.last_transport = text(d->last_transport);
                card.mode = d->mode;
                card.pinned = d->pinned;
                card.trusted = trust_ && !d->fingerprint.empty() && trust_->contains(d->fingerprint);
                card.last_connected_at = d->last_connected_at;
                card.busy = busy;
                if (const auto live = findLiveLanMatch(*d)) {
                    card.online_lan = true;
                    card.live_lan_host = live->host;
                    card.live_lan_port = live->port;
                    if (card.os == OsType::Unknown) card.os = live->os;
                }

                auto* widget = new DeviceCard(card, device_list_container_);
                const std::string id = d->id;
                const std::string fp = d->fingerprint;
                widget->onConnect = [this, id] { connectSavedDevice(id); };
                widget->onConnectWithPin = [this, id] { connectSavedDevice(id, std::nullopt, true); };
                widget->onConnectModeOverride = [this, id](SavedConnectionMode mode) {
                    connectSavedDevice(id, mode, false);
                };
                widget->onTogglePin = [this, id](bool pinned) {
                    if (SavedDeviceStore::setPinned(saved_devices_, id, pinned)) {
                        saveDevicesToDisk();
                        rebuildDeviceList();
                    }
                };
                widget->onConfigureSsh = [this, id] { configureSsh(id); };
                widget->onOpenVsCodeSsh = [this, id] {
                    if (const auto device = SavedDeviceStore::findById(saved_devices_, id);
                        device && trust_ && !device->fingerprint.empty() && trust_->contains(device->fingerprint)) {
                        openVsCodeSsh(text(device->ssh_alias));
                    }
                };
                widget->onEdit = [this, id] {
                    if (const auto existing = SavedDeviceStore::findById(saved_devices_, id)) {
                        openDeviceEditorDialog(existing);
                    }
                };
                widget->onCopyInfo = [this, id] {
                    const auto found = SavedDeviceStore::findById(saved_devices_, id);
                    if (!found || !clipboard_) return;
                    QString copied;
                    if (!found->fingerprint.empty() && !found->short_id.empty()) {
                        copied = text(WanConfigStore::formatDeviceCard(found->short_id, found->fingerprint, found->name));
                    } else if (!found->short_id.empty()) {
                        copied = text(found->short_id);
                    } else if (!found->lan_host.empty()) {
                        copied = QStringLiteral("%1:%2").arg(text(found->lan_host)).arg(found->lan_port);
                    }
                    if (!copied.isEmpty()) {
                        clipboard_->copyLocalText(copied);
                        statusBar()->showMessage(tr("已复制「%1」的连接信息").arg(text(found->name)), 4000);
                    }
                };
                widget->onForgetTrust = [this, fp, name = card.title] {
                    if (trust_ && !fp.empty()) {
                        trust_->forget(fp);
                        rebuildDeviceList();
                        statusBar()->showMessage(tr("已取消「%1」的免密信任").arg(name), 4000);
                    }
                };
                widget->onRemove = [this, id, name = card.title] {
                    if (SavedDeviceStore::removeById(saved_devices_, id)) {
                        saveDevicesToDisk();
                        rebuildDeviceList();
                        statusBar()->showMessage(tr("已移除设备「%1」").arg(name), 4000);
                    }
                };
                device_list_layout_->addWidget(widget);
                ++renderedCards;
            }
        }
    }

    // 2. Live LAN Discovery Section (in All & Lan views)
    if (filter_ == DeviceFilter::All || filter_ == DeviceFilter::Lan) {
        std::vector<const DiscoveredPeer*> visibleLan;
        for (const auto& peer : discovered_peers_) {
            if (!matchesQuery(peer.name, peer.host, peer.fingerprint_prefix, peer.os)) {
                continue;
            }
            // In "All" view, avoid duplicating devices already shown in Saved section.
            if (filter_ == DeviceFilter::All) {
                const bool alreadySaved = std::ranges::any_of(saved_devices_, [&](const SavedDevice& s) {
                    const bool fpMatch = !peer.fingerprint_prefix.isEmpty() && !s.fingerprint.empty() &&
                        text(s.fingerprint).startsWith(peer.fingerprint_prefix);
                    const bool ipMatch = !s.lan_host.empty() && text(s.lan_host) == peer.host && s.lan_port == peer.port;
                    return fpMatch || ipMatch;
                });
                if (alreadySaved) continue;
            }
            visibleLan.push_back(&peer);
        }

        if (!visibleLan.empty()) {
            if (filter_ == DeviceFilter::All) {
                addSectionHeader(tr("局域网发现"));
            }
            for (const auto* peer : visibleLan) {
                DeviceCardData card;
                card.is_saved = false;
                card.title = peer->name;
                card.os = peer->os;
                card.lan_host = peer->host;
                card.lan_port = peer->port;
                card.fingerprint_prefix = peer->fingerprint_prefix;
                card.online_lan = true;
                card.live_lan_host = peer->host;
                card.live_lan_port = peer->port;
                card.busy = busy;

                // Check if matched with a saved trusted device (in Lan tab)
                for (const auto& s : saved_devices_) {
                    const bool fpMatch = !peer->fingerprint_prefix.isEmpty() && !s.fingerprint.empty() &&
                        text(s.fingerprint).startsWith(peer->fingerprint_prefix);
                    const bool ipMatch = !s.lan_host.empty() && text(s.lan_host) == peer->host && s.lan_port == peer->port;
                    if (fpMatch || ipMatch) {
                        card.trusted = trust_ && !s.fingerprint.empty() && trust_->contains(s.fingerprint);
                        break;
                    }
                }

                auto* widget = new DeviceCard(card, device_list_container_);
                const DiscoveredPeer peerCopy = *peer;
                widget->onConnect = [this, peerCopy] { connectDiscoveredPeer(peerCopy, false); };
                widget->onConnectWithPin = [this, peerCopy] { connectDiscoveredPeer(peerCopy, true); };
                widget->onSaveDiscovered = [this, peerCopy] {
                    SavedDevice d;
                    d.name = peerCopy.name.toStdString();
                    d.os = peerCopy.os;
                    d.lan_host = peerCopy.host.toStdString();
                    d.lan_port = peerCopy.port;
                    d.mode = SavedConnectionMode::Auto;
                    SavedDeviceStore::upsertManual(saved_devices_, std::move(d));
                    saveDevicesToDisk();
                    rebuildDeviceList();
                    statusBar()->showMessage(tr("已保存「%1」到常用设备").arg(peerCopy.name), 4000);
                };
                widget->onCopyInfo = [this, peerCopy] {
                    if (!clipboard_) return;
                    const auto ep = QStringLiteral("%1:%2").arg(peerCopy.host).arg(peerCopy.port);
                    clipboard_->copyLocalText(ep);
                    statusBar()->showMessage(tr("已复制局域网地址：%1").arg(ep), 3000);
                };
                device_list_layout_->addWidget(widget);
                ++renderedCards;
            }
        }
    }

    // Empty State
    if (renderedCards == 0) {
        auto* empty = new QFrame(device_list_container_);
        empty->setObjectName(QStringLiteral("emptyStateCard"));
        auto* emptyLayout = new QVBoxLayout(empty);
        emptyLayout->setContentsMargins(24, 34, 24, 34);
        emptyLayout->setSpacing(6);
        emptyLayout->setAlignment(Qt::AlignCenter);

        QString titleText;
        QString descText;
        if (!query.isEmpty()) {
            titleText = tr("未找到匹配的设备");
            descText = tr("试试清空搜索关键字，或直接在上方输入框发起连接。");
        } else if (filter_ == DeviceFilter::Saved) {
            titleText = tr("还没有已保存的设备");
            descText = tr("无论通过局域网还是公网，成功连接过的设备都会自动保存在这里，下次一键直连。");
        } else if (filter_ == DeviceFilter::Lan) {
            titleText = tr("暂未发现局域网设备");
            descText = tr("请确保同一局域网内的被控端已运行 LanRemote 并开启主机服务。");
        } else {
            titleText = tr("暂无可连接的设备");
            descText = tr("在上方输入局域网 IP 或公网短 ID 即可连接，连接成功后会自动保存，方便下次一键直连。");
        }

        auto* titleLbl = new QLabel(titleText, empty);
        titleLbl->setProperty("textRole", QStringLiteral("cardTitle"));
        titleLbl->setAlignment(Qt::AlignCenter);
        auto* descLbl = new QLabel(descText, empty);
        descLbl->setProperty("textRole", QStringLiteral("muted"));
        descLbl->setWordWrap(true);
        descLbl->setAlignment(Qt::AlignCenter);
        emptyLayout->addWidget(titleLbl);
        emptyLayout->addWidget(descLbl);
        device_list_layout_->addWidget(empty);
    }

    device_list_layout_->addStretch(1);
}

void MainWindow::connectSavedDevice(const std::string& savedId,
                                    std::optional<SavedConnectionMode> modeOverride,
                                    bool forcePinPrompt) {
    if (viewer_ || connect_worker_.joinable() || !identity_ || !trust_) return;
    const auto found = SavedDeviceStore::findById(saved_devices_, savedId);
    if (!found) return;
    const SavedDevice device = *found;

    const auto effectiveMode = modeOverride.value_or(device.mode);
    const bool wanConfigured = !wan_config_.signal_host.empty() || !wan_config_.signal_ipv6_host.empty();
    const bool hasWanId = !device.fingerprint.empty() || !device.short_id.empty();
    const auto liveLan = findLiveLanMatch(device);

    ConnectionTarget target;
    target.expectedFingerprint = device.fingerprint;
    target.shortId = device.short_id;

    if (effectiveMode != SavedConnectionMode::WanOnly) {
        if (liveLan) {
            target.lan.push_back({liveLan->host.toStdString(), liveLan->port, true});
        }
        if (!device.lan_host.empty()) {
            const bool duplicate = liveLan && liveLan->host.toStdString() == device.lan_host &&
                                   liveLan->port == device.lan_port;
            if (!duplicate) {
                target.lan.push_back({device.lan_host, device.lan_port ? device.lan_port : defaultPort, false});
            }
        }
    }

    if (effectiveMode == SavedConnectionMode::LanOnly) {
        if (target.lan.empty()) {
            statusBar()->showMessage(tr("「%1」暂无局域网地址记录，请使用公网模式连接或编辑地址。").arg(text(device.name)), 6000);
            return;
        }
        target.mode = ConnectionMode::LanOnly;
        target.allowWan = false;
    } else if (effectiveMode == SavedConnectionMode::WanOnly) {
        if (!hasWanId) {
            statusBar()->showMessage(tr("「%1」缺少公网短 ID 或设备指纹，请先编辑补充。").arg(text(device.name)), 6000);
            return;
        }
        if (!wanConfigured) {
            statusBar()->showMessage(tr("尚未配置公网信令服务器，请先点击左侧公网「设置」。"), 6000);
            return;
        }
        target.mode = ConnectionMode::WanOnly;
        target.allowWan = true;
    } else {
        // Auto smart mode: prefer LAN when available, fall back to WAN when configured and WAN ID is known.
        if (hasWanId && wanConfigured) {
            target.mode = ConnectionMode::PreferLan;
            target.allowWan = true;
        } else if (!target.lan.empty()) {
            target.mode = ConnectionMode::LanOnly;
            target.allowWan = false;
        } else {
            statusBar()->showMessage(tr("「%1」仅保存了公网标识，请先在左侧配置公网信令服务器。").arg(text(device.name)), 6000);
            return;
        }
    }

    PendingConnectMeta meta;
    meta.saved_device_id = device.id;
    meta.suggested_name = text(device.name);
    meta.hinted_os = liveLan && device.os == OsType::Unknown ? liveLan->os : device.os;
    if (!target.lan.empty()) {
        meta.lan_host = target.lan.front().host;
        meta.lan_port = target.lan.front().port;
    }
    meta.short_id = device.short_id;
    meta.expected_fingerprint = device.fingerprint;

    const bool isTrusted = !device.fingerprint.empty() && trust_->contains(device.fingerprint);
    if (isTrusted && !forcePinPrompt) {
        connectTarget(std::move(target), std::move(meta), QString{});
        return;
    }

    QStringList subParts;
    if (!target.lan.empty()) {
        subParts.append(QStringLiteral("%1:%2").arg(text(target.lan.front().host)).arg(target.lan.front().port));
    }
    if (!device.short_id.empty()) {
        subParts.append(text(device.short_id));
    }
    promptPinAndConnect(text(device.name), subParts.join(QStringLiteral("  ·  ")),
        [this, target = std::move(target), meta = std::move(meta)](const QString& pin) mutable {
            connectTarget(std::move(target), std::move(meta), pin);
        });
}

void MainWindow::connectDiscoveredPeer(const DiscoveredPeer& peer, bool forcePinPrompt) {
    if (viewer_ || connect_worker_.joinable() || !identity_ || !trust_) return;

    // Check if this live LAN peer matches an existing saved & trusted device
    std::string matchedSavedId;
    std::string matchedFp;
    for (const auto& s : saved_devices_) {
        const bool fpMatch = !peer.fingerprint_prefix.isEmpty() && !s.fingerprint.empty() &&
            text(s.fingerprint).startsWith(peer.fingerprint_prefix);
        const bool ipMatch = !s.lan_host.empty() && text(s.lan_host) == peer.host && s.lan_port == peer.port;
        if (fpMatch || ipMatch) {
            matchedSavedId = s.id;
            matchedFp = s.fingerprint;
            break;
        }
    }

    ConnectionTarget target;
    target.lan.push_back({peer.host.toStdString(), peer.port, true});
    target.expectedFingerprint = matchedFp;
    target.mode = ConnectionMode::LanOnly;
    target.allowWan = false;

    PendingConnectMeta meta;
    meta.saved_device_id = matchedSavedId;
    meta.suggested_name = peer.name;
    meta.hinted_os = peer.os;
    meta.lan_host = peer.host.toStdString();
    meta.lan_port = peer.port;
    meta.expected_fingerprint = matchedFp;

    const bool trusted = !matchedFp.empty() && trust_->contains(matchedFp);
    if (trusted && !forcePinPrompt) {
        connectTarget(std::move(target), std::move(meta), QString{});
        return;
    }

    promptPinAndConnect(peer.name, QStringLiteral("%1:%2").arg(peer.host).arg(peer.port),
        [this, target = std::move(target), meta = std::move(meta)](const QString& pin) mutable {
            connectTarget(std::move(target), std::move(meta), pin);
        });
}

void MainWindow::connectManual() {
    if (viewer_ || connect_worker_.joinable() || !identity_ || !trust_) return;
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
    PendingConnectMeta meta;

    if (const auto card = WanConfigStore::parseDeviceCard(rawInput.toStdString())) {
        target.shortId = card->short_id;
        target.expectedFingerprint = card->fingerprint;
        target.mode = ConnectionMode::PreferLan;
        target.allowWan = true;
        meta.short_id = card->short_id;
        meta.expected_fingerprint = card->fingerprint;
        meta.suggested_name = !card->name.empty() ? text(card->name)
            : (!card->short_id.empty() ? text(card->short_id) : text(card->fingerprint).left(12));

        // Gather eligible LAN candidates from live mDNS discovery & saved devices.
        const auto fpPrefix = !card->fingerprint.empty() ? text(card->fingerprint).left(12) : QString{};
        for (const auto& peer : discovered_peers_) {
            const auto rowHost = peer.host.toStdString();
            if (!fpPrefix.isEmpty() && peer.fingerprint_prefix == fpPrefix && peer.port &&
                (rowHost == "127.0.0.1" || rowHost == "::1" || isLocalLanPeer(rowHost))) {
                target.lan.push_back({rowHost, peer.port, true});
            }
        }
        for (const auto& saved : saved_devices_) {
            const bool matchFp = !card->fingerprint.empty() && !saved.fingerprint.empty() &&
                saved.fingerprint == card->fingerprint;
            const bool matchShort = !card->short_id.empty() && !saved.short_id.empty() &&
                saved.short_id == card->short_id;
            if (matchFp || matchShort) {
                meta.saved_device_id = saved.id;
                if (target.expectedFingerprint.empty() && !saved.fingerprint.empty()) {
                    target.expectedFingerprint = saved.fingerprint;
                    meta.expected_fingerprint = saved.fingerprint;
                }
                if (!saved.lan_host.empty() && saved.lan_port) {
                    target.lan.push_back({saved.lan_host, saved.lan_port, false});
                }
            }
        }
    } else {
        std::string host;
        std::uint16_t port = defaultPort;
        if (!parseHostPortInput(rawInput, host, port)) {
            statusBar()->showMessage(tr("请输入有效的 IP:端口、公网短 ID（XXX-XXX-XXXX）或设备名片。"), 5000);
            address_->setFocus();
            return;
        }
        target.lan.push_back({host, port, false});
        target.mode = ConnectionMode::LanOnly;
        target.allowWan = false;
        meta.lan_host = host;
        meta.lan_port = port;
        meta.suggested_name = QStringLiteral("%1:%2").arg(text(host)).arg(port);

        // Enrich name if already spotted via mDNS
        for (const auto& peer : discovered_peers_) {
            if (peer.host.toStdString() == host && peer.port == port) {
                meta.suggested_name = peer.name;
                meta.hinted_os = peer.os;
                break;
            }
        }
    }

    const auto pinText = remote_pin_->text();
    remote_pin_->clear();
    connectTarget(std::move(target), std::move(meta), pinText);
}

void MainWindow::saveDevicesToDisk() {
    if (!saved_store_) return;
    try {
        saved_store_->save(saved_devices_);
    } catch (const std::exception& error) {
        statusBar()->showMessage(tr("保存设备列表失败 · %1").arg(text(error.what())), 5000);
    }
}

void MainWindow::recordConnectedDevice(const PendingConnectMeta& meta,
                                       const std::string& verifiedFingerprint,
                                       const std::string& remoteHostName,
                                       OsType remoteOs,
                                       TransportKind transportKind,
                                       const std::string& connectedLanHost,
                                       std::uint16_t connectedLanPort) {
    ConnectedPeerRecord rec;
    rec.device_id = meta.saved_device_id;
    rec.suggested_name = meta.suggested_name.toStdString();
    rec.remote_host_name = remoteHostName;
    rec.os = remoteOs != OsType::Unknown ? remoteOs : meta.hinted_os;
    rec.fingerprint = !verifiedFingerprint.empty() ? verifiedFingerprint : meta.expected_fingerprint;
    rec.short_id = meta.short_id;
    rec.via_wan = transportKind != TransportKind::LanTls;
    if (!connectedLanHost.empty()) {
        rec.lan_host = connectedLanHost;
        rec.lan_port = connectedLanPort ? connectedLanPort : defaultPort;
    } else if (!rec.via_wan && !meta.lan_host.empty()) {
        rec.lan_host = meta.lan_host;
        rec.lan_port = meta.lan_port ? meta.lan_port : defaultPort;
    }

    if (!SavedDeviceStore::upsertConnected(saved_devices_, rec).empty()) {
        saveDevicesToDisk();
        rebuildDeviceList();
    }
}

void MainWindow::rememberRecentPeer(const ConnectionTarget& target, const QString& name) {
    if (!wan_store_ || (target.shortId.empty() && target.expectedFingerprint.empty())) return;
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

void MainWindow::connectTarget(ConnectionTarget target, PendingConnectMeta meta, QString pin) {
    if (viewer_ || connect_worker_.joinable() || closing_) return;

    const QString displayName = meta.suggested_name.isEmpty() ? tr("远程设备") : meta.suggested_name;
    connect_manual_->setEnabled(false);
    cancel_connection_->show();
    rebuildDeviceList();
    statusBar()->showMessage(tr("正在连接 %1…").arg(displayName));

    auto state = std::make_shared<ViewerUiState>();
    viewer_state_ = state;
    const auto wanCfg = wan_config_;
    const bool wanConfigured = !wanCfg.signal_host.empty() || !wanCfg.signal_ipv6_host.empty();
    if (target.allowWan && !wanConfigured && target.lan.empty()) {
        stopViewer(tr("尚未配置公网信令服务器，请先点击左侧公网「设置」。"));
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
#ifdef Q_OS_MACOS
    callbacks.nativeVideoOutput = QGuiApplication::platformName() == QStringLiteral("cocoa") &&
        qgetenv("LANREMOTE_DISABLE_METAL") != "1" && qgetenv("LANREMOTE_DISABLE_MACOS_ZEROCOPY") != "1";
#endif
    callbacks.onPrivacyStateChanged = [this, state](PrivacyModeState privacy) {
        QMetaObject::invokeMethod(this, [this, state, privacy = std::move(privacy)] {
            if (viewer_state_ == state && viewer_window_) viewer_window_->setPrivacyState(privacy);
        }, Qt::QueuedConnection);
    };

    callbacks.onFrame = [this, state](RawVideoFrame frame) {
        {
            std::lock_guard lock(state->mutex);
            if (state->cancelled) return;
            if (state->diagnostics && state->pending_frame) ++state->ui_dropped;
            state->pending_frame = std::move(frame);
            if (state->frame_posted) return;
            state->frame_posted = true;
        }
        QMetaObject::invokeMethod(this, [this, state] {
            if (viewer_state_ != state || !viewer_window_) {
                std::lock_guard lock(state->mutex);
                state->frame_posted = false;
                return;
            }
            std::optional<RawVideoFrame> latest;
            {
                std::lock_guard lock(state->mutex);
                latest.swap(state->pending_frame);
                state->frame_posted = false;
            }
            if (latest) viewer_window_->setFrame(std::move(*latest));
        }, Qt::QueuedConnection);
    };

    callbacks.onConnected = [this, state, displayName, target, meta](std::vector<DisplayInfo> displays) {
        QMetaObject::invokeMethod(this, [this, state, displayName, target, meta, displays = std::move(displays)]() mutable {
            if (viewer_state_ != state || !viewer_) return;
            cancel_connection_->hide();

            const auto verifiedFp = viewer_->peerFingerprint();
            const auto remoteHostName = viewer_->remoteHostName();
            const auto remoteOs = viewer_->remoteOs();
            const auto transportKind = viewer_->transportKind();
            std::string lanHost;
            std::uint16_t lanPort = 0;
            {
                std::lock_guard lock(state->mutex);
                lanHost = state->connected_lan_host;
                lanPort = state->connected_lan_port;
            }

            recordConnectedDevice(meta, verifiedFp, remoteHostName, remoteOs, transportKind, lanHost, lanPort);
            if (!verifiedFp.empty()) {
                ConnectionTarget enriched = target;
                enriched.expectedFingerprint = verifiedFp;
                if (enriched.shortId.empty()) {
                    enriched.shortId = SavedDeviceStore::deriveShortId(verifiedFp);
                }
                rememberRecentPeer(enriched, displayName);
            } else {
                rememberRecentPeer(target, displayName);
            }

            const QString effectiveTitle = !remoteHostName.empty() && meta.saved_device_id.empty()
                ? text(remoteHostName) : displayName;
            statusBar()->showMessage(tr("已连接 %1（已自动保存到常用设备）").arg(effectiveTitle), 6000);

            if (!viewer_window_) {
                viewer_window_ = new ViewerWindow(*viewer_, effectiveTitle, std::move(displays), this);
                viewer_window_->onClose = [this] {
                    viewer_window_.clear();
                    stopViewer(tr("已断开连接"));
                };
                viewer_window_->onActivated = [this] { clipboard_->refresh(); };
                viewer_window_->onClipboardEnabled = [this] {
                    clipboard_->refresh();
                    if (viewer_) viewer_->clipboardChanged();
                };
                const auto device = std::ranges::find(saved_devices_, verifiedFp, &SavedDevice::fingerprint);
                if (device != saved_devices_.end()) {
                    const auto deviceId = device->id;
                    viewer_window_->onPrivacyPreferences = [this, deviceId](bool automatic, bool lock, bool mute) {
                        const auto entry = std::ranges::find(saved_devices_, deviceId, &SavedDevice::id);
                        if (entry == saved_devices_.end()) return;
                        entry->auto_privacy_mode = automatic;
                        entry->privacy_lock_input = lock;
                        entry->privacy_mute_audio = mute;
                        saveDevicesToDisk();
                    };
                    viewer_window_->setPrivacyPreferences(device->auto_privacy_mode, device->privacy_lock_input,
                                                          device->privacy_mute_audio);
                }
                viewer_window_->show();
            } else {
                viewer_window_->setReconnecting(false, tr("网络已恢复连接"));
                viewer_window_->refreshPrivacyCapabilities();
                viewer_window_->setPrivacyState(viewer_->privacyState());
            }
            updateClipboardSessionState();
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
                pending.swap(state->pending_frame);
                transfers.swap(state->pending_progress);
            }
            viewer_window_->setCursorOffload(cursorOffload, cursorEmbedded);
            if (cursor) viewer_window_->setCursorShape(*cursor);
            if (pending) viewer_window_->setFrame(std::move(*pending));
            for (const auto& [id, progress] : transfers) {
                viewer_window_->setTransferProgress(progress);
            }
        }, Qt::QueuedConnection);
    };

    callbacks.onReconnecting = [this, state](int attempt, std::string status) {
        QMetaObject::invokeMethod(this, [this, state, attempt, status = text(status)] {
            if (viewer_state_ != state || !viewer_window_) return;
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
            if (state->cancelled) return;
            state->cursor = shape;
        }
        QMetaObject::invokeMethod(this, [this, state, shape = std::move(shape)] {
            if (viewer_state_ == state && viewer_window_) viewer_window_->setCursorShape(shape);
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
        if (state->diagnostics) {
            std::size_t dropped;
            {
                std::lock_guard lock(state->mutex);
                dropped = std::exchange(state->ui_dropped, 0);
            }
            spdlog::info("Viewer ui_dropped={}", dropped);
        }
        QMetaObject::invokeMethod(this, [this, state, stats = std::move(stats)] {
            if (viewer_state_ == state && viewer_window_) viewer_window_->setStats(stats);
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
            if (state->cancelled) return;
            const auto id = progress.transfer_id;
            state->pending_progress.insert_or_assign(id, std::move(progress));
            if (state->progress_posted) return;
            state->progress_posted = true;
        }
        QMetaObject::invokeMethod(this, [this, state] {
            if (viewer_state_ != state) return;
            std::map<std::string, FileTransferProgress> updates;
            {
                std::lock_guard lock(state->mutex);
                state->progress_posted = false;
                if (!viewer_window_) return;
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
    options.peer_name = displayName.toStdString();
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
                std::lock_guard lock(state->mutex);
                state->connected_lan_host = selected.lan.host;
                state->connected_lan_port = selected.lan.port;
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
    if (viewer_state_ != state || closing_) return;
    auto* box = new QMessageBox(QMessageBox::Question, tr("确认设备指纹"),
        tr("首次连接「%1」，请核对被控端显示的证书指纹是否一致。").arg(name),
        QMessageBox::Yes | QMessageBox::No, this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    box->setInformativeText(groupFingerprint(fingerprint));
    box->button(QMessageBox::Yes)->setText(tr("指纹一致，继续连接"));
    box->button(QMessageBox::No)->setText(tr("取消"));
    box->setDefaultButton(QMessageBox::Yes);
    auto* remember = new QCheckBox(tr("记住此设备，下次连接免输 PIN"), box);
    remember->setChecked(true);
    box->setCheckBox(remember);
    trust_dialog_ = box;
    connect(box, &QMessageBox::finished, this, [this, state, box, remember](int result) {
        {
            std::lock_guard lock(state->mutex);
            state->accepted = result == QMessageBox::Yes;
            state->remember = *state->accepted && remember->isChecked();
        }
        state->decided.notify_all();
        if (trust_dialog_ == box) trust_dialog_.clear();
    });
    box->QDialog::open();
}

void MainWindow::stopViewer(QString reason) {
    auto state = std::exchange(viewer_state_, {});
    if (state) {
        {
            std::lock_guard lock(state->mutex);
            state->cancelled = true;
            state->pending_frame.reset();
            state->pending_progress.clear();
        }
        state->decided.notify_all();
    }
    if (connect_worker_.joinable()) {
        connect_worker_.request_stop();
        connect_worker_.join();
    }
    if (trust_dialog_) trust_dialog_->reject();
    if (viewer_window_) {
        viewer_window_->onClose = {};
        viewer_window_->close();
        viewer_window_.clear();
    }
    if (viewer_) {
        viewer_->disconnect();
        viewer_.reset();
        updateClipboardSessionState();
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
    connect_manual_->setEnabled(identity_ && trust_ && !closing_);
    if (!closing_) {
        rebuildDeviceList();
    }
    if (!reason.isEmpty()) {
        statusBar()->showMessage(std::move(reason));
    }
}

} // namespace lanremote
