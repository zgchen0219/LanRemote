#include "ui/device_card.hpp"
#include "ui/ui_theme.hpp"

#include <QAction>
#include <QContextMenuEvent>
#include <QDateTime>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPushButton>
#include <QStringList>
#include <QVBoxLayout>

namespace lanremote {
namespace {

QLabel* makeBadge(const QString& text, const char* kind, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    label->setTextFormat(Qt::PlainText);
    label->setProperty("badge", QString::fromLatin1(kind));
    return label;
}

QString formatRelativeTime(std::int64_t epochSeconds) {
    if (epochSeconds <= 0) {
        return {};
    }
    const auto now = QDateTime::currentSecsSinceEpoch();
    const auto delta = now - epochSeconds;
    if (delta < 60) {
        return QObject::tr("刚刚连接");
    }
    if (delta < 3600) {
        return QObject::tr("%1 分钟前").arg(delta / 60);
    }
    if (delta < 86400) {
        return QObject::tr("%1 小时前").arg(delta / 3600);
    }
    if (delta < 86400 * 7) {
        return QObject::tr("%1 天前").arg(delta / 86400);
    }
    const auto dt = QDateTime::fromSecsSinceEpoch(epochSeconds);
    return dt.toString(QStringLiteral("MM-dd HH:mm"));
}

QString osShortName(OsType os) {
    switch (os) {
    case OsType::MacOS: return QStringLiteral("macOS");
    case OsType::Linux: return QStringLiteral("Linux");
    case OsType::Unknown: return {};
    }
    return {};
}

} // namespace

DeviceCard::DeviceCard(const DeviceCardData& data, QWidget* parent)
    : QFrame(parent), data_(data) {
    setObjectName(QStringLiteral("deviceCard"));
    setFrameShape(QFrame::NoFrame);
    setCursor(Qt::PointingHandCursor);

    const bool hasLan = !data_.lan_host.isEmpty() || !data_.live_lan_host.isEmpty();
    const bool hasWan = !data_.short_id.isEmpty() || !data_.fingerprint.isEmpty();
    const bool wanOnlyVisual = !hasLan && hasWan;

    auto* root = new QHBoxLayout(this);
    root->setContentsMargins(14, 12, 14, 12);
    root->setSpacing(12);

    auto* avatar = new DeviceAvatar(data_.os, data_.online_lan, wanOnlyVisual, this);
    root->addWidget(avatar, 0, Qt::AlignVCenter);

    auto* info = new QVBoxLayout;
    info->setContentsMargins(0, 0, 0, 0);
    info->setSpacing(5);

    auto* topRow = new QHBoxLayout;
    topRow->setContentsMargins(0, 0, 0, 0);
    topRow->setSpacing(6);

    if (data_.is_saved && data_.pinned) {
        auto* star = new QLabel(QStringLiteral("★"), this);
        star->setProperty("badge", QStringLiteral("pinned"));
        star->setToolTip(tr("已置顶"));
        topRow->addWidget(star);
    }

    auto* title = new QLabel(data_.title, this);
    title->setTextFormat(Qt::PlainText);
    title->setProperty("textRole", QStringLiteral("cardTitle"));
    topRow->addWidget(title);

    if (data_.online_lan) {
        topRow->addWidget(makeBadge(tr("局域网在线"), "online", this));
    }

    if (data_.is_saved) {
        if (data_.mode == SavedConnectionMode::LanOnly) {
            topRow->addWidget(makeBadge(tr("仅局域网"), "lan", this));
        } else if (data_.mode == SavedConnectionMode::WanOnly) {
            topRow->addWidget(makeBadge(tr("仅公网"), "wan", this));
        } else if (hasLan && hasWan) {
            topRow->addWidget(makeBadge(tr("局域网 + 公网"), "dual", this));
        } else if (hasWan) {
            topRow->addWidget(makeBadge(tr("公网"), "wan", this));
        } else if (hasLan) {
            topRow->addWidget(makeBadge(tr("局域网"), "lan", this));
        }
    }

    if (data_.trusted) {
        auto* trustedBadge = makeBadge(tr("免密"), "trusted", this);
        trustedBadge->setToolTip(tr("已信任此设备证书，点击即可一键免密连接"));
        topRow->addWidget(trustedBadge);
    }
    topRow->addStretch(1);
    info->addLayout(topRow);

    QStringList meta;
    const auto osText = osShortName(data_.os);
    if (!osText.isEmpty()) {
        meta.append(osText);
    }
    const auto effectiveLanHost = !data_.live_lan_host.isEmpty() ? data_.live_lan_host : data_.lan_host;
    const auto effectiveLanPort = !data_.live_lan_host.isEmpty() ? data_.live_lan_port : data_.lan_port;
    if (!effectiveLanHost.isEmpty()) {
        meta.append(QStringLiteral("%1:%2").arg(effectiveLanHost).arg(effectiveLanPort ? effectiveLanPort : 17890));
    }
    if (!data_.short_id.isEmpty()) {
        meta.append(data_.short_id);
    } else if (!data_.fingerprint_prefix.isEmpty() && !data_.is_saved) {
        meta.append(tr("指纹 %1").arg(data_.fingerprint_prefix));
    }
    if (data_.is_saved) {
        if (data_.last_transport == QStringLiteral("wan")) {
            meta.append(tr("上次公网"));
        } else if (data_.last_transport == QStringLiteral("lan")) {
            meta.append(tr("上次局域网"));
        }
        const auto rel = formatRelativeTime(data_.last_connected_at);
        if (!rel.isEmpty()) {
            meta.append(rel);
        }
    }

    auto* subtitle = new QLabel(meta.join(QStringLiteral("  ·  ")), this);
    subtitle->setTextFormat(Qt::PlainText);
    subtitle->setProperty("textRole", QStringLiteral("muted"));
    info->addWidget(subtitle);

    root->addLayout(info, 1);

    auto* actions = new QHBoxLayout;
    actions->setContentsMargins(0, 0, 0, 0);
    actions->setSpacing(6);

    connect_btn_ = new QPushButton(tr("连接"), this);
    connect_btn_->setProperty("buttonRole", data_.online_lan || data_.trusted ? QStringLiteral("primary")
                                                                             : QStringLiteral("soft"));
    connect_btn_->setCursor(Qt::PointingHandCursor);
    connect_btn_->setEnabled(!data_.busy);
    connect_btn_->setMinimumWidth(68);
    connect(connect_btn_, &QPushButton::clicked, this, [this] {
        if (onConnect) onConnect();
    });
    actions->addWidget(connect_btn_);

    menu_btn_ = new QPushButton(QStringLiteral("⋯"), this);
    menu_btn_->setProperty("buttonRole", QStringLiteral("ghost"));
    menu_btn_->setCursor(Qt::PointingHandCursor);
    menu_btn_->setFixedSize(32, 32);
    menu_btn_->setAccessibleName(tr("更多操作"));
    connect(menu_btn_, &QPushButton::clicked, this, [this] {
        showActionMenu(menu_btn_->mapToGlobal(QPoint(0, menu_btn_->height() + 4)));
    });
    actions->addWidget(menu_btn_);

    actions->setAlignment(Qt::AlignVCenter);
    root->addLayout(actions);
}

void DeviceCard::mouseDoubleClickEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && !data_.busy && onConnect) {
        onConnect();
        event->accept();
        return;
    }
    QFrame::mouseDoubleClickEvent(event);
}

void DeviceCard::contextMenuEvent(QContextMenuEvent* event) {
    showActionMenu(event->globalPos());
    event->accept();
}

void DeviceCard::showActionMenu(const QPoint& globalPos) {
    std::function<void()> chosen;
    {
        QMenu menu(this);
        const bool hasLan = !data_.lan_host.isEmpty() || !data_.live_lan_host.isEmpty();
        const bool hasWan = !data_.short_id.isEmpty() || !data_.fingerprint.isEmpty();

        if (data_.is_saved) {
            auto* connectDefault = menu.addAction(data_.trusted ? tr("一键连接") : tr("连接设备"));
            connectDefault->setEnabled(!data_.busy);
            connect(connectDefault, &QAction::triggered, this, [&chosen, cb = onConnect] { chosen = cb; });

            if (hasLan && hasWan) {
                auto* lanAct = menu.addAction(tr("仅通过局域网连接"));
                lanAct->setEnabled(!data_.busy);
                connect(lanAct, &QAction::triggered, this, [&chosen, cb = onConnectModeOverride] {
                    if (cb) chosen = [cb] { cb(SavedConnectionMode::LanOnly); };
                });
                auto* wanAct = menu.addAction(tr("仅通过公网连接"));
                wanAct->setEnabled(!data_.busy);
                connect(wanAct, &QAction::triggered, this, [&chosen, cb = onConnectModeOverride] {
                    if (cb) chosen = [cb] { cb(SavedConnectionMode::WanOnly); };
                });
            }

            auto* pinAct = menu.addAction(tr("输入 PIN 连接…"));
            pinAct->setEnabled(!data_.busy);
            connect(pinAct, &QAction::triggered, this, [&chosen, cb = onConnectWithPin] { chosen = cb; });

            menu.addSeparator();

            auto* togglePin = menu.addAction(data_.pinned ? tr("取消置顶") : tr("置顶到顶部"));
            connect(togglePin, &QAction::triggered, this, [&chosen, cb = onTogglePin, nextPinned = !data_.pinned] {
                if (cb) chosen = [cb, nextPinned] { cb(nextPinned); };
            });

            auto* edit = menu.addAction(tr("编辑设备信息…"));
            connect(edit, &QAction::triggered, this, [&chosen, cb = onEdit] { chosen = cb; });

            if (data_.trusted && !data_.fingerprint.isEmpty()) {
                auto* configure = menu.addAction(tr("配置 VS Code / SSH…"));
                connect(configure, &QAction::triggered, this, [&chosen, cb = onConfigureSsh] { chosen = cb; });
                if (!data_.ssh_alias.isEmpty()) {
                    auto* open = menu.addAction(tr("用 VS Code 打开 (%1)").arg(data_.ssh_alias));
                    connect(open, &QAction::triggered, this, [&chosen, cb = onOpenVsCodeSsh] { chosen = cb; });
                }
            }

            auto* copy = menu.addAction(tr("复制连接信息"));
            connect(copy, &QAction::triggered, this, [&chosen, cb = onCopyInfo] { chosen = cb; });

            menu.addSeparator();

            if (data_.trusted) {
                auto* forget = menu.addAction(tr("取消免密信任"));
                connect(forget, &QAction::triggered, this, [&chosen, cb = onForgetTrust] { chosen = cb; });
            }
            auto* remove = menu.addAction(tr("移除此设备"));
            connect(remove, &QAction::triggered, this, [&chosen, cb = onRemove] { chosen = cb; });
        } else {
            auto* conn = menu.addAction(tr("连接设备"));
            conn->setEnabled(!data_.busy);
            connect(conn, &QAction::triggered, this, [&chosen, cb = onConnect] { chosen = cb; });

            auto* save = menu.addAction(tr("保存到常用设备"));
            connect(save, &QAction::triggered, this, [&chosen, cb = onSaveDiscovered] { chosen = cb; });

            auto* copy = menu.addAction(tr("复制局域网地址"));
            connect(copy, &QAction::triggered, this, [&chosen, cb = onCopyInfo] { chosen = cb; });
        }

        menu.exec(globalPos);
    }
    if (chosen) {
        chosen();
    }
}

} // namespace lanremote
