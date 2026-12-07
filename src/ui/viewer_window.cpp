#include "ui/viewer_window.hpp"

#include "core/keycode_map.hpp"
#include "core/session_viewer.hpp"
#include "ui/file_transfer_ui.hpp"
#include "ui/video_widget.hpp"

#include <QAction>
#include <QCloseEvent>
#include <QComboBox>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMimeData>
#include <QPushButton>
#include <QStatusBar>
#include <QToolBar>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

#include <exception>
#include <filesystem>
#include <utility>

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

    reconnecting_bar_ = new QWidget(container);
    reconnecting_bar_->setStyleSheet(QStringLiteral(
        "background-color: #FFF4CC; color: #5C4300; border-bottom: 1px solid #E5C158;"));
    auto* bannerLayout = new QHBoxLayout(reconnecting_bar_);
    bannerLayout->setContentsMargins(12, 6, 12, 6);
    reconnecting_label_ = new QLabel(tr("网络波动，正在重连…"), reconnecting_bar_);
    reconnecting_label_->setTextFormat(Qt::PlainText);
    auto* cancelReconnect = new QPushButton(tr("取消"), reconnecting_bar_);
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
    bitrate_->addItem(tr("30 Mbps"), 30000);
    bitrate_->setCurrentIndex(1);
    toolbar->addWidget(bitrate_);
    resolution_ = new QComboBox(toolbar);
    resolution_->setAccessibleName(tr("流分辨率"));
    resolution_->addItem(tr("办公 2K（推荐）"), QSize(2560, 1440));
    resolution_->addItem(tr("流畅 1080p"), QSize(1920, 1080));
    resolution_->addItem(tr("原画物理"), QSize(0, 0));
    toolbar->addWidget(resolution_);
    connect(resolution_, &QComboBox::currentIndexChanged, this, [this] { selectDisplay(); });
    connect(displays_, &QComboBox::currentIndexChanged, this, [this] { selectDisplay(); });
    connect(bitrate_, &QComboBox::currentIndexChanged, this, [this] { selectDisplay(); });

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

    auto* clipboard = toolbar->addAction(tr("剪贴板同步"));
    clipboard->setCheckable(true);
    clipboard->setChecked(true);
    connect(clipboard, &QAction::toggled, this, [this](bool enabled) { session_.setClipboardEnabled(enabled); });

    auto* files = toolbar->addAction(tr("发送文件"));
    connect(files, &QAction::triggered, this, [this] {
        sendFiles(QFileDialog::getOpenFileNames(this, tr("发送文件")));
    });
    transfers_ = new FileTransferPanel(this);
    statusBar()->addPermanentWidget(transfers_, 1);
    transfers_->onCancel = [this](const std::string& id) { session_.cancelFile(id); };

    auto* refresh = toolbar->addAction(tr("刷新画面"));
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

    stats_ = new QLabel(tr("LAN-TLS | RTT — ms | 丢包 0.0% | — fps | — Mbps | —"), statusBar());
    stats_->setTextFormat(Qt::PlainText);
    stats_->setContentsMargins(8, 0, 8, 0);
    statusBar()->addPermanentWidget(stats_);

    selectDisplay();
}

void ViewerWindow::setFrame(RawVideoFrame frame) { video_->setFrame(std::move(frame)); }

void ViewerWindow::setReconnecting(bool active, const QString& message) {
    if (active) {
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
    stats_->setText(tr("%1 | RTT %2 ms | 丢包 %3% | %4 fps | %5 Mbps | %6")
        .arg(pathLabel(stats.transport_kind))
        .arg(stats.rtt_ms, 0, 'f', 1)
        .arg(stats.loss_rate * 100.0, 0, 'f', 1)
        .arg(stats.fps, 0, 'f', 1)
        .arg(stats.bitrate_kbps / 1000.0, 0, 'f', 1)
        .arg(backends.isEmpty() ? QStringLiteral("—") : backends.join(QStringLiteral(" · "))));
}

void ViewerWindow::setTransferProgress(const FileTransferProgress& progress) {
    transfers_->updateTransfer(progress);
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
        session_.selectDisplay(id, bitrate_->currentData().toInt(), 60, limit.width(), limit.height());
        video_->setFocus(Qt::OtherFocusReason);
    }
}

void ViewerWindow::closeEvent(QCloseEvent* event) {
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
