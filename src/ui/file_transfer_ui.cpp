#include "ui/file_transfer_ui.hpp"

#include <QDesktopServices>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QUrl>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QTimer>
#include <QStringList>
#include <QVBoxLayout>

#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <utility>

namespace lanremote {

FileTransferPanel::FileTransferPanel(QWidget* parent) : QWidget(parent), scroll_(new QScrollArea(this)) {
    setAccessibleName(tr("文件传输"));
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    drop_feedback_ = new QWidget(this);
    auto* drop_layout = new QHBoxLayout(drop_feedback_);
    drop_layout->setContentsMargins(8, 0, 8, 0);
    drop_message_ = new QLabel(drop_feedback_);
    drop_message_->setTextFormat(Qt::PlainText);
    drop_message_->setWordWrap(true);
    drop_message_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    open_drop_directory_ = new QPushButton(tr("在被控端打开目录"), drop_feedback_);
    drop_layout->addWidget(drop_message_, 1);
    drop_layout->addWidget(open_drop_directory_);
    auto* close = new QPushButton(tr("×"), drop_feedback_);
    close->setProperty("buttonRole", QStringLiteral("ghost"));
    close->setAccessibleName(tr("关闭投递反馈"));
    close->setFixedWidth(28);
    drop_layout->addWidget(close);
    connect(close, &QPushButton::clicked, this, [this] {
        drop_feedback_->hide();
        resizeRows();
    });
    connect(open_drop_directory_, &QPushButton::clicked, this, [this] {
        if (onOpenDropDirectory) onOpenDropDirectory(feedback_drag_id_);
    });
    drop_feedback_->hide();
    outer->addWidget(drop_feedback_);
    outer->addWidget(scroll_);
    scroll_->setFrameShape(QFrame::NoFrame);
    scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll_->setWidgetResizable(true);
    auto* content = new QWidget;
    layout_ = new QVBoxLayout(content);
    scroll_->setWidget(content);
    layout_->setContentsMargins(8, 4, 8, 4);
    layout_->setSpacing(4);
    hide();
}

void FileTransferPanel::postTransfer(FileTransferProgress progress) {
    {
        std::lock_guard lock(pendingMutex_);
        const auto id = progress.transfer_id;
        pending_.insert_or_assign(id, std::move(progress));
        if (updatePosted_) {
            return;
        }
        updatePosted_ = true;
    }
    QMetaObject::invokeMethod(this, [this] {
        std::map<std::string, FileTransferProgress> updates;
        {
            std::lock_guard lock(pendingMutex_);
            updates.swap(pending_);
            updatePosted_ = false;
        }
        for (const auto& [id, progress] : updates) {
            updateTransfer(progress);
        }
    }, Qt::QueuedConnection);
}

void FileTransferPanel::updateTransfer(const FileTransferProgress& value) {
    auto item = rows_.find(value.transfer_id);
    if (item == rows_.end()) {
        auto* widget = new QWidget(scroll_->widget());
        auto* controls = new QHBoxLayout(widget);
        controls->setContentsMargins(0, 0, 0, 0);
        auto* name = new QLabel(widget);
        name->setTextFormat(Qt::PlainText);
        name->setMaximumWidth(260);
        auto* progress = new QProgressBar(widget);
        progress->setRange(0, 100);
        progress->setAccessibleName(tr("文件传输进度"));
        auto* status = new QLabel(widget);
        status->setTextFormat(Qt::PlainText);
        auto* cancel = new QPushButton(tr("取消"), widget);
        controls->addWidget(name);
        controls->addWidget(progress, 1);
        controls->addWidget(status);
        controls->addWidget(cancel);
        layout_->addWidget(widget);
        connect(cancel, &QPushButton::clicked, this, [this, id = value.transfer_id, cancel] {
            cancel->setEnabled(false);
            if (onCancel) {
                onCancel(id);
            }
        });
        item = rows_.emplace(value.transfer_id, Row{widget, name, status, progress, cancel}).first;
        resizeRows();
    }

    auto& row = item->second;
    if (row.finished) {
        return;
    }
    const auto filename = QString::fromStdString(value.filename);
    row.filename->setText(filename);
    row.filename->setToolTip(filename.toHtmlEscaped());
    const bool completed = value.state == FileTransferState::Completed;
    const bool downloaded = completed && value.incoming && value.purpose == TransferPurpose::Default &&
        !value.saved_path_or_error.empty();
    const auto fraction = value.total_bytes == 0 ? 0.0
        : static_cast<double>(value.bytes_transferred) / static_cast<double>(value.total_bytes);
    row.progress->setValue(completed ? 100 : static_cast<int>(std::clamp(fraction, 0.0, 1.0) * 100));
    switch (value.state) {
    case FileTransferState::Offered: row.status->setText(tr("等待接收")); break;
    case FileTransferState::Transferring: row.status->setText(tr("%1 MB/s").arg(value.speed_mbps, 0, 'f', 1)); break;
    case FileTransferState::Completed:
        row.status->setText(value.purpose == TransferPurpose::DndStaging ? tr("已传输，正在投递…") : tr("传输完成"));
        break;
    case FileTransferState::Cancelled: row.status->setText(tr("传输已取消")); break;
    case FileTransferState::Failed: row.status->setText(tr("传输失败")); break;
    }

    if (completed || value.state == FileTransferState::Cancelled || value.state == FileTransferState::Failed) {
        row.finished = true;
        row.cancel->hide();
        if (downloaded) {
            const auto path = QString::fromStdString(value.saved_path_or_error);
            row.status->setWordWrap(true);
            row.status->setTextInteractionFlags(Qt::TextSelectableByMouse);
            row.status->setText(tr("已下载至：%1").arg(path));
            row.progress->hide();
            auto* open = new QPushButton(tr("打开所在目录"), row.widget);
            row.widget->layout()->addWidget(open);
            connect(open, &QPushButton::clicked, this, [path] {
                QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
            });
            resizeRows();
        }
        row.status->setToolTip(QString::fromStdString(value.saved_path_or_error).toHtmlEscaped());
        QTimer::singleShot(downloaded ? 30000 : 8000, this, [this, id = value.transfer_id] {
            if (const auto finished = rows_.find(id); finished != rows_.end()) {
                layout_->removeWidget(finished->second.widget);
                finished->second.widget->deleteLater();
                rows_.erase(finished);
            }
            resizeRows();
        });
    }
}

void FileTransferPanel::showDropFeedback(const QString& message, const DragFeedback& feedback) {
    drop_message_->setText(message);
    QStringList paths;
    for (const auto& path : feedback.saved_paths) paths << QString::fromStdString(path).toHtmlEscaped();
    drop_message_->setToolTip(paths.join(QChar('\n')));
    feedback_drag_id_ = feedback.drag_id;
    open_drop_directory_->setVisible(feedback.result == DragResult::FallbackDefault && !paths.isEmpty());
    drop_feedback_->show();
    resizeRows();
}

void FileTransferPanel::resizeRows() {
    if (!rows_.empty()) {
        scroll_->setFixedHeight(std::min(150, layout_->sizeHint().height()));
    }
    scroll_->setVisible(!rows_.empty());
    setVisible(!rows_.empty() || !drop_feedback_->isHidden());
}

} // namespace lanremote
