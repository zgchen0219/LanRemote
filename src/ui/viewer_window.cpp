#include "ui/viewer_window.hpp"

#include "core/keycode_map.hpp"
#include "core/session_viewer.hpp"
#include "ui/file_transfer_ui.hpp"
#include "ui/remote_files_dialog.hpp"
#include "ui/video_widget.hpp"
#include "ui/outbound_drag_bridge.hpp"
#include <QPointer>

#include <QAction>
#include <QCloseEvent>
#include <QComboBox>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMimeData>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStatusBar>
#include <QToolBar>
#include <QToolButton>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace lanremote {
namespace {

constexpr auto localOS =
#ifdef Q_OS_MACOS
    OsType::MacOS;
#elif defined(Q_OS_LINUX)
    OsType::Linux;
#else
    OsType::Unknown;
#endif

QStringList droppedFiles(const QMimeData* mime) {
    QStringList paths;
    if (mime) {
        for (const auto& url : mime->urls()) {
            const auto path = url.toLocalFile();
            if (!path.isEmpty() && QFileInfo(path).isFile()) {
                paths.push_back(path);
            }
        }
    }
    return paths;
}

QString pathLabel(TransportKind kind) {
    switch (kind) {
    case TransportKind::LanTls: return QStringLiteral("LAN-TLS");
    case TransportKind::WanQuicIpv6: return QStringLiteral("WAN-IPv6");
    case TransportKind::WanQuicIpv4: return QStringLiteral("WAN-IPv4");
    case TransportKind::WanQuicRelay: return QStringLiteral("WAN-中继");
    }
    return QStringLiteral("LAN-TLS");
}

} // namespace


ViewerWindow::ViewerWindow(SessionViewer& session, QString peer_name, std::vector<DisplayInfo> displays,
                           QWidget* parent)
    : QMainWindow(parent, Qt::Window), session_(session) {
    setAttribute(Qt::WA_DeleteOnClose);
    setAcceptDrops(true);
    setWindowTitle(tr("%1 · 远程桌面").arg(peer_name));
    resize(1016, 648);

    auto* container = new QWidget(this);
    auto* containerLayout = new QVBoxLayout(container);
    containerLayout->setContentsMargins(0, 0, 0, 0);
    containerLayout->setSpacing(0);

    auto* reconnFrame = new QFrame(container);
    reconnFrame->setObjectName(QStringLiteral("bannerWarn"));
    reconnecting_bar_ = reconnFrame;
    auto* bannerLayout = new QHBoxLayout(reconnecting_bar_);
    bannerLayout->setContentsMargins(14, 7, 14, 7);
    reconnecting_label_ = new QLabel(tr("网络波动，正在重连…"), reconnecting_bar_);
    reconnecting_label_->setTextFormat(Qt::PlainText);
    auto* cancelReconnect = new QPushButton(tr("断开连接"), reconnecting_bar_);
    cancelReconnect->setProperty("buttonRole", QStringLiteral("danger"));
    cancelReconnect->setCursor(Qt::PointingHandCursor);
    connect(cancelReconnect, &QPushButton::clicked, this, &QWidget::close);
    bannerLayout->addWidget(reconnecting_label_, 1);
    bannerLayout->addWidget(cancelReconnect);
    reconnecting_bar_->hide();
    containerLayout->addWidget(reconnecting_bar_);

    video_ = new VideoWidget(container);
    containerLayout->addWidget(video_, 1);
    setCentralWidget(container);
    video_->onMouse = [this](const MouseEvent& event) { session_.sendMouseEvent(event); };
    video_->onKey = [this](const KeyEvent& event) { session_.sendKeyEvent(event); };
    video_->canDropToTarget = [this] { return pending_target_drop_.empty() && session_.peerSupportsDragDrop(); };
    video_->dropBackend = [this] { return session_.peerDragBackend(); };
    video_->canReverseDrag = [this] { return reverse_drag_.empty() && session_.peerSupportsReverseDrag(); };
    video_->onReverseProbe = [this](const DragReverseProbe& probe) { return session_.probeReverseDrag(probe); };
    video_->onReverseCancel = [this](std::string_view drag) { session_.cancelReverseDrag(drag); };
    video_->onDrag = [this](const DragMessage& message) {
        if (const auto* enter = std::get_if<DragEnter>(&message)) return session_.sendDragEnter(*enter);
        if (const auto* move = std::get_if<DragMove>(&message)) return session_.sendDragMove(*move);
        if (const auto* leave = std::get_if<DragLeave>(&message)) return session_.sendDragLeave(*leave);
        return false;
    };
    video_->onFileDrop = [this](const auto& paths, const auto& target) { sendDrop(paths, target); };

    auto* toolbar = addToolBar(tr("会话控制"));
    toolbar->setObjectName(QStringLiteral("sessionToolbar"));
    toolbar->setMovable(false);
    toolbar->setFloatable(false);

    displays_ = new QComboBox(toolbar);
    displays_->setAccessibleName(tr("显示器"));
    int primary = 0;
    for (const auto& display : displays) {
        const auto name = display.name.empty() ? tr("显示器 %1").arg(display.id)
                                                : QString::fromStdString(display.name);
        displays_->addItem(tr("%1  %2×%3").arg(name).arg(display.width).arg(display.height), display.id);
        if (display.is_primary) {
            primary = displays_->count() - 1;
        }
    }
    if (displays_->count() > 0) {
        displays_->setCurrentIndex(primary);
        video_->setDisplay(displays_->currentData().toUInt());
    } else {
        displays_->setEnabled(false);
    }
    toolbar->addWidget(displays_);

    bitrate_ = new QComboBox(toolbar);
    bitrate_->setAccessibleName(tr("编码码率"));
    bitrate_->addItem(tr("8 Mbps"), 8000);
    bitrate_->addItem(tr("15 Mbps"), 15000);
    bitrate_->addItem(tr("25 Mbps"), 25000);
    bitrate_->addItem(tr("30 Mbps"), 30000);
    bitrate_->setCurrentIndex(1);
    toolbar->addWidget(bitrate_);
    quality_ = new QComboBox(toolbar);
    quality_->setAccessibleName(tr("画质模式"));
    quality_->addItem(tr("清晰办公（推荐）"), QStringLiteral("clarity"));
    quality_->addItem(tr("流畅优先"), QStringLiteral("smooth"));
    toolbar->addWidget(quality_);
    resolution_ = new QComboBox(toolbar);
    resolution_->setAccessibleName(tr("流分辨率"));
    resolution_->addItem(tr("办公 2K（推荐）"), QSize(2560, 1440));
    resolution_->addItem(tr("流畅 1080p"), QSize(1920, 1080));
    resolution_->addItem(tr("原画物理"), QSize(0, 0));
    toolbar->addWidget(resolution_);
    toolbar->addSeparator();
    connect(resolution_, &QComboBox::currentIndexChanged, this, [this] { selectDisplay(); });
    connect(displays_, &QComboBox::currentIndexChanged, this, [this] { selectDisplay(); });
    connect(bitrate_, &QComboBox::currentIndexChanged, this, [this] { selectDisplay(); });
    connect(quality_, &QComboBox::currentIndexChanged, this, [this] { selectDisplay(); });

    const auto remoteOs = session_.remoteOs();
    auto* shortcuts = toolbar->addAction(tr("快捷键互通（Cmd↔Ctrl）"));
    shortcuts->setCheckable(true);
    const bool crossPlatform = localOS != remoteOs;
    shortcuts->setChecked(crossPlatform);
    video_->setShortcutMapping(localOS, remoteOs, crossPlatform);
    connect(shortcuts, &QAction::toggled, this, [this, remoteOs](bool enabled) {
        video_->setShortcutMapping(localOS, remoteOs, enabled);
    });

    cursor_action_ = toolbar->addAction(tr("隐藏本地光标"));
    cursor_action_->setCheckable(true);
    cursor_action_->setChecked(true);
    connect(cursor_action_, &QAction::toggled, video_, &VideoWidget::setHideLocalCursor);

    auto* reverse = toolbar->addAction(tr("反转滚轮"));
    reverse->setCheckable(true);
    connect(reverse, &QAction::toggled, video_, &VideoWidget::setReverseScroll);

    auto* systemKeys = new QToolButton(toolbar);
    systemKeys->setText(tr("发送组合键"));
    systemKeys->setPopupMode(QToolButton::InstantPopup);
    auto* keyMenu = new QMenu(systemKeys);
    auto* switchApps = keyMenu->addAction(tr("Alt+Tab"));
    auto* system = keyMenu->addAction(tr("Super/Cmd"));
    connect(switchApps, &QAction::triggered, this, [this] {
        video_->releaseInput();
        session_.sendKeyEvent({hid::LeftAlt, true, ModLeftAlt});
        session_.sendKeyEvent({hid::Tab, true, ModLeftAlt});
        session_.sendKeyEvent({hid::Tab, false, ModLeftAlt});
        session_.sendKeyEvent({hid::LeftAlt, false, 0});
    });
    connect(system, &QAction::triggered, this, [this] {
        video_->releaseInput();
        session_.sendKeyEvent({hid::LeftMeta, true, ModLeftMeta});
        session_.sendKeyEvent({hid::LeftMeta, false, 0});
    });
    systemKeys->setMenu(keyMenu);
    toolbar->addWidget(systemKeys);
    toolbar->addSeparator();

    privacy_button_ = new QToolButton(toolbar);
    privacy_button_->setText(tr("防窥黑屏"));
    privacy_button_->setCheckable(true);
    privacy_button_->setPopupMode(QToolButton::MenuButtonPopup);
    privacy_button_->setStyleSheet(QStringLiteral("QToolButton:checked { background: #245463; color: white; }"));
    auto* privacyMenu = new QMenu(privacy_button_);
    privacyMenu->setToolTipsVisible(true);
    privacy_audio_ = privacyMenu->addAction(tr("防窥时自动静音"));
    privacy_input_ = privacyMenu->addAction(tr("同时锁定本地键鼠"));
    privacy_auto_ = privacyMenu->addAction(tr("连接此设备时自动开启防窥"));
    for (auto* option : {privacy_audio_, privacy_input_, privacy_auto_}) {
        option->setCheckable(true);
        connect(option, &QAction::toggled, this, [this, option] {
            if (privacy_preferences_ready_ && onPrivacyPreferences) {
                onPrivacyPreferences(privacy_auto_->isChecked(), privacy_input_->isChecked(), privacy_audio_->isChecked());
            }
            if (option != privacy_auto_ && session_.privacyState().active) {
                statusBar()->showMessage(tr("已保存防窥选项，将在下次开启防窥时生效"), 3000);
            }
        });
    }
    privacy_audio_->setChecked(true);
    privacy_input_->setChecked(true);
    privacy_button_->setMenu(privacyMenu);
    connect(privacy_button_, &QToolButton::clicked, this, [this] {
        const auto state = session_.privacyState();
        privacy_button_->setChecked(state.active);
        requestPrivacy(!state.active);
    });
    toolbar->addWidget(privacy_button_);

    auto* clipboard = toolbar->addAction(tr("剪贴板同步"));
    clipboard->setCheckable(true);
    clipboard->setChecked(true);
    connect(clipboard, &QAction::toggled, this, [this](bool enabled) {
        session_.setClipboardEnabled(enabled);
        if (enabled && onClipboardEnabled) onClipboardEnabled();
    });

    auto* seamless = toolbar->addAction(tr("无缝拖放"));
    seamless->setCheckable(true);
    seamless->setChecked(true);
    seamless->setToolTip(tr("支持拖入远程界面和从支持的被控端拖出文件"));
    connect(seamless, &QAction::toggled, video_, &VideoWidget::setSeamlessDropsEnabled);

    auto* files = toolbar->addAction(tr("发送文件"));
    auto* getFiles = toolbar->addAction(tr("获取远程文件"));
    connect(getFiles, &QAction::triggered, this, [this] {
        if (!session_.peerSupportsRemoteFilePull()) {
            statusBar()->showMessage(tr("当前连接不支持获取远程文件，请升级被控端或使用跨机复制粘贴"), 8000);
            return;
        }
        if (!remote_files_dialog_) remote_files_dialog_ = new RemoteFilesDialog(session_, this);
        remote_files_dialog_->open();
        remote_files_dialog_->raise();
    });
    connect(files, &QAction::triggered, this, [this] {
        sendFiles(QFileDialog::getOpenFileNames(this, tr("发送文件")));
    });
    transfers_ = new FileTransferPanel(this);
    statusBar()->addWidget(transfers_, 1);
    transfers_->onCancel = [this](const std::string& id) { session_.cancelFile(id); };
    transfers_->onOpenDropDirectory = [this](const std::string& drag) {
        if (!session_.openDropDirectory(drag)) statusBar()->showMessage(tr("无法请求被控端打开目录"), 5000);
    };

    auto* refresh = toolbar->addAction(tr("刷新画面"));
    toolbar->addSeparator();
    connect(refresh, &QAction::triggered, this, [this] { session_.requestIdr(); });
    auto* fullscreen = toolbar->addAction(tr("全屏"));
    fullscreen->setCheckable(true);
    connect(fullscreen, &QAction::triggered, this, [this, fullscreen] {
        if (isFullScreen()) {
            showNormal();
            fullscreen->setText(tr("全屏"));
            fullscreen->setChecked(false);
        } else {
            showFullScreen();
            fullscreen->setText(tr("退出全屏"));
            fullscreen->setChecked(true);
        }
    });
    auto* disconnect = toolbar->addAction(tr("断开"));
    connect(disconnect, &QAction::triggered, this, &QWidget::close);

    privacy_status_ = new QLabel(statusBar());
    privacy_status_->setStyleSheet(QStringLiteral("QLabel { background: #245463; color: white; padding: 2px 6px; }"));
    privacy_status_->hide();
    statusBar()->addPermanentWidget(privacy_status_);
    refreshPrivacyCapabilities();

    stats_ = new QLabel(tr("LAN-TLS | RTT — ms | 丢包 0.0% | — fps | — Mbps | —"), statusBar());
    stats_->setTextFormat(Qt::PlainText);
    stats_->setProperty("textRole", QStringLiteral("monoValue"));
    stats_->setContentsMargins(10, 0, 10, 0);
    statusBar()->addPermanentWidget(stats_);

    selectDisplay();
}

void ViewerWindow::setFrame(RawVideoFrame frame) { video_->setFrame(std::move(frame)); }

void ViewerWindow::refreshPrivacyCapabilities() {
    const auto caps = session_.peerPrivacyCapabilities();
    privacy_button_->setEnabled((caps.allowed || session_.privacyState().active) &&
                                !privacy_reconnecting_ && !privacy_cooldown_ && !privacy_request_pending_);
    privacy_audio_->setEnabled(caps.supports_audio_mute);
    privacy_audio_->setToolTip(caps.supports_audio_mute ? QString{} : tr("当前被控端音频输出不支持自动静音"));
    privacy_input_->setEnabled(caps.supports_input_lock);
    privacy_input_->setToolTip(caps.supports_input_lock ? QString{} : tr("当前被控端系统仅支持视觉防窥与自动静音"));
    auto detail = tr("开启或关闭被控端防窥黑屏");
    if (privacy_reconnecting_) detail = tr("连接正在恢复");
    else if (privacy_cooldown_) detail = tr("被控端本地已退出防窥模式（10 秒内不可重新开启）");
    else if (caps.detail == "legacy_peer") detail = tr("对端版本不支持防窥");
    else if (!caps.supported) {
        detail = caps.detail.empty()
            ? tr("当前被控端桌面环境不支持物理黑屏防窥")
            : tr("当前被控端桌面环境不支持物理黑屏防窥（%1）").arg(QString::fromStdString(caps.detail));
    }
    else if (caps.detail == "trust_required") detail = tr("仅已信任设备可开启，首次配对请断开重连");
    else if (!caps.allowed) detail = tr("被控端已关闭防窥权限");
    privacy_button_->setToolTip(detail);
}

void ViewerWindow::setPrivacyPreferences(bool automatic, bool lock, bool mute) {
    {
        const QSignalBlocker audioBlock(privacy_audio_);
        const QSignalBlocker inputBlock(privacy_input_);
        const QSignalBlocker autoBlock(privacy_auto_);
        privacy_audio_->setChecked(mute);
        privacy_input_->setChecked(lock);
        privacy_auto_->setChecked(automatic);
    }
    privacy_preferences_ready_ = true;
    if (automatic && session_.peerPrivacyCapabilities().allowed) requestPrivacy(true);
}

void ViewerWindow::requestPrivacy(bool active) {
    if (session_.setPrivacyMode({active, privacy_input_->isEnabled() && privacy_input_->isChecked(),
                                privacy_audio_->isEnabled() && privacy_audio_->isChecked(), true})) {
        privacy_request_pending_ = true;
        refreshPrivacyCapabilities();
    }
}

void ViewerWindow::setPrivacyState(const PrivacyModeState& state) {
    privacy_request_pending_ = false;
    privacy_button_->setChecked(state.active);
    privacy_status_->setText(state.audio_muted ? tr("防窥中 · 已静音") : tr("防窥中"));
    privacy_status_->setVisible(state.active);
    if (state.reason == "local_escape" || state.reason == "local_escape_cooldown") {
        const auto message = tr("被控端本地已退出防窥模式（10 秒内不可重新开启）");
        statusBar()->showMessage(message, 10000);
        if (!privacy_cooldown_) {
            privacy_cooldown_ = true;
            QTimer::singleShot(10000, this, [this] {
                privacy_cooldown_ = false;
                refreshPrivacyCapabilities();
            });
        }
    } else if (state.reason == "policy_denied") {
        statusBar()->showMessage(tr("被控端拒绝防窥请求"), 6000);
    } else if (state.reason == "error" || state.reason == "unsupported") {
        statusBar()->showMessage(tr("无法开启防窥 · %1").arg(QString::fromStdString(state.message)), 6000);
    }
    refreshPrivacyCapabilities();
}

void ViewerWindow::setReconnecting(bool active, const QString& message) {
    privacy_reconnecting_ = active;
    if (active) setPrivacyState({});
    else refreshPrivacyCapabilities();
    if (active) {
        pending_target_drop_.clear();
        if (remote_files_dialog_) remote_files_dialog_->close();
        video_->hideDropOverlay();
        reverse_drag_.clear();
        reconnecting_label_->setText(message.isEmpty() ? tr("网络波动，正在重连…") : message);
        reconnecting_bar_->show();
        statusBar()->showMessage(reconnecting_label_->text());
    } else {
        reconnecting_bar_->hide();
        if (!message.isEmpty()) {
            statusBar()->showMessage(message, 4000);
        }
    }
}

void ViewerWindow::setCursorOffload(bool enabled, bool embedded) {
    cursor_offload_ = enabled;
    cursor_embedded_ = embedded;
    cursor_action_->setText(enabled ? tr("分离硬件光标") : tr("隐藏本地光标"));
    cursor_action_->setEnabled(enabled || embedded);
    video_->setCursorOffload(enabled, embedded);
}

void ViewerWindow::setCursorShape(const CursorShape& shape) { video_->setCursorShape(shape); }

void ViewerWindow::setStats(const ViewerStats& stats) {
    QStringList backends;
    for (const auto* name : {&stats.backend, &stats.decoder_backend, &stats.input_backend}) {
        if (!name->empty()) {
            backends.append(QString::fromStdString(*name));
        }
    }
    backends.append(cursor_offload_ ? QStringLiteral("hw-cursor") :
                    (cursor_embedded_ ? QStringLiteral("embedded-cursor") : QStringLiteral("local-cursor")));
    const auto dimensions = stats.video_width > 0 && stats.video_height > 0
        ? tr("%1×%2").arg(stats.video_width).arg(stats.video_height) : QStringLiteral("—");
    stats_->setText(tr("%1 | RTT %2 ms | 丢包 %3% | %4 fps | %5 Mbps | %6 | %7")
        .arg(pathLabel(stats.transport_kind))
        .arg(stats.rtt_ms, 0, 'f', 1)
        .arg(stats.loss_rate * 100.0, 0, 'f', 1)
        .arg(stats.fps, 0, 'f', 1)
        .arg(stats.bitrate_kbps / 1000.0, 0, 'f', 1)
        .arg(dimensions)
        .arg(backends.isEmpty() ? QStringLiteral("—") : backends.join(QStringLiteral(" · "))));
}

void ViewerWindow::setTransferProgress(const FileTransferProgress& progress) {
    transfers_->updateTransfer(progress);
}

void ViewerWindow::handleReverseOffer(const DragReverseOffer& offer) {
    if (!video_->takeReverseOffer(offer.drag_id)) {
        if (offer.ok) session_.cancelReverseDrag(offer.drag_id);
        return;
    }
    if (!offer.ok) return; // Ordinary window movement and text selection stay in the remote session.
    reverse_drag_ = offer.drag_id;
    video_->acknowledgeReverseHandoff();
    const QPointer<ViewerWindow> window(this);
    const auto id = offer.drag_id;
    startOutboundDrag(*this, offer, {
        .pull = [window, id](ReversePullCallback callback) {
            return window && window->reverse_drag_ == id && window->session_.pullReverseDrag(id, std::move(callback));
        },
        .finish = [window, id](bool save) {
            return window && window->reverse_drag_ == id ? window->session_.finishReverseDrag(id, save)
                : ReversePullResult{{}, false, "Remote window is unavailable"};
        },
        .cancel = [window, id] {
            if (window && window->reverse_drag_ == id) window->session_.cancelReverseDrag(id);
        },
        .status = [window, id](const QString& status) {
            if (window && (window->reverse_drag_.empty() || window->reverse_drag_ == id)) {
                window->statusBar()->showMessage(status, 8000);
            }
        },
        .ended = [window, id] {
            if (window && window->reverse_drag_ == id) {
                window->reverse_drag_.clear();
                window->video_->releaseInput();
            }
        }
    });
}

void ViewerWindow::setRemoteFileList(const FileListResponse& response) {
    if (remote_files_dialog_ && remote_files_dialog_->setFileList(response)) return;
    if (!response.ok) {
        const auto message = tr("远程文件下载失败 · %1").arg(QString::fromStdString(response.error));
        if (remote_files_dialog_) remote_files_dialog_->showDownloadError(message);
        statusBar()->showMessage(message, 10000);
    }
}

void ViewerWindow::showClipboardFilesSynced(std::size_t count) {
#ifdef Q_OS_MACOS
    const auto shortcut = QStringLiteral("Cmd+V");
#else
    const auto shortcut = QStringLiteral("Ctrl+V");
#endif
    statusBar()->showMessage(tr("已同步远程复制的 %1 个文件，按 %2 即可粘贴到本机文件夹").arg(count).arg(shortcut), 12000);
}

void ViewerWindow::showClipboardFilesTooLarge() {
    statusBar()->showMessage(tr("对端复制的文件超过 200 MiB 剪贴板自动同步上限，请点击「获取远程文件」下载"), 12000);
}

void ViewerWindow::setDragTargetHint(const DragTargetHint& hint) {
    video_->setDragTargetHint(hint);
}

void ViewerWindow::setDragFeedback(const DragFeedback& feedback) {
    QString message;
    switch (feedback.result) {
    case DragResult::Pending: message = tr("正在传输并投递到目标位置…"); break;
    case DragResult::Delivered: message = tr("✓ 已投递到目标界面"); break;
    case DragResult::FallbackPaste: message = tr("✓ 目标窗口已接收粘贴"); break;
    case DragResult::FallbackDefault:
        if (feedback.saved_paths.empty()) {
            message = tr("投递已取消或没有完整文件到达");
        } else {
            const auto path = QString::fromStdString(feedback.saved_paths.front());
            const auto summary = feedback.saved_paths.size() == 1 ? path
                : tr("%1（%2 个文件）").arg(QFileInfo(path).path()).arg(feedback.saved_paths.size());
            message = tr("目标界面未接收拖放，文件已保存至：%1").arg(summary);
        }
        break;
    case DragResult::Failed: message = tr("投递失败，请查看文件传输结果"); break;
    }
    if (feedback.drag_id == pending_target_drop_) {
        if (video_->displayId() == pending_drop_position_.display_id) {
            const auto label = feedback.result == DragResult::FallbackDefault && !feedback.saved_paths.empty()
                ? tr("已保存至默认下载目录") : message;
            video_->showDropResultOverlay({pending_drop_position_.norm_x, pending_drop_position_.norm_y},
                                           pending_drop_bounds_, feedback.result, label);
        }
        if (feedback.result != DragResult::Pending) pending_target_drop_.clear();
    }
    statusBar()->showMessage(message, 8000);
    transfers_->showDropFeedback(message, feedback);
}

void ViewerWindow::sendDrop(const std::vector<std::filesystem::path>& paths, const std::optional<DragEnter>& target) {
    QStringList ordinary;
    if (!target) {
        for (const auto& path : paths) ordinary << QFile::decodeName(path.c_str());
        sendFiles(ordinary);
        return;
    }

    DragDrop drop{target->drag_id, target->position, {}};
    drop.transfer_ids.reserve(paths.size());
    for (std::size_t i = 0; i < paths.size(); ++i) {
        const auto& file = target->files[i];
        try {
            const auto id = generateRandomHex(16);
            drop.transfer_ids.push_back(session_.sendFile(
                {paths[i], file.filename, TransferPurpose::DndStaging, target->drag_id, file.item_id, id}));
        } catch (const std::exception&) {
            ordinary << QFile::decodeName(paths[i].c_str());
        }
    }
    if (drop.transfer_ids.empty()) {
        session_.sendDragLeave({target->drag_id, "cancelled"});
    } else if (session_.sendDragDrop(drop)) {
        pending_target_drop_ = drop.drag_id;
        pending_drop_position_ = drop.position;
        pending_drop_bounds_ = video_->dragTargetBounds();
        setDragFeedback({drop.drag_id, "delivering", DragResult::Pending, {}, {}});
    } else {
        statusBar()->showMessage(tr("无法发送落点 · 已接收的文件将保存至默认目录"), 8000);
    }
    if (!ordinary.isEmpty()) sendFiles(ordinary);
}

void ViewerWindow::sendFiles(const QStringList& paths) {
    for (const auto& path : paths) {
        try {
            const auto id = session_.sendFile(std::filesystem::path(QFile::encodeName(path).constData()));
            if (id.empty()) {
                statusBar()->showMessage(tr("文件传输通道尚未就绪"), 5000);
                break;
            }
        } catch (const std::exception& error) {
            statusBar()->showMessage(tr("无法发送文件 · %1").arg(QString::fromUtf8(error.what())), 5000);
        }
    }
}

void ViewerWindow::dragEnterEvent(QDragEnterEvent* event) {
    if (!droppedFiles(event->mimeData()).isEmpty()) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
    }
}

void ViewerWindow::dropEvent(QDropEvent* event) {
    const auto paths = droppedFiles(event->mimeData());
    if (!paths.isEmpty()) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
        sendFiles(paths);
    }
}

void ViewerWindow::selectDisplay() {
    if (displays_->currentIndex() >= 0) {
        const auto id = displays_->currentData().toUInt();
        video_->setDisplay(id);
        const auto limit = resolution_->currentData().toSize();
        session_.selectDisplay(id, bitrate_->currentData().toInt(), 60, limit.width(), limit.height(),
                               quality_->currentData().toString().toStdString());
        video_->setFocus(Qt::OtherFocusReason);
    }
}

bool ViewerWindow::event(QEvent* event) {
    const auto handled = QMainWindow::event(event);
    if (event->type() == QEvent::WindowActivate && onActivated) onActivated();
    return handled;
}

void ViewerWindow::closeEvent(QCloseEvent* event) {
    if (!reverse_drag_.empty()) {
        session_.cancelReverseDrag(reverse_drag_);
        reverse_drag_.clear();
    }
    video_->setSeamlessDropsEnabled(false);
    video_->setHideLocalCursor(false);
    video_->releaseInput();
    video_->onMouse = {};
    video_->onKey = {};
    if (onClose) {
        auto callback = std::move(onClose);
        callback();
    }
    QMainWindow::closeEvent(event);
}

} // namespace lanremote
