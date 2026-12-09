#include "ui/remote_files_dialog.hpp"

#include "core/session_viewer.hpp"

#include <QAbstractItemView>
#include <QDateTime>
#include <QFile>
#include <QFileDialog>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPushButton>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <cstddef>
#include <exception>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace lanremote {

RemoteFilesDialog::RemoteFilesDialog(SessionViewer& session, QWidget* parent)
    : QDialog(parent), session_(session) {
    setWindowTitle(tr("获取远程文件"));
    setAttribute(Qt::WA_DeleteOnClose);
    resize(780, 460);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(16, 14, 16, 14);
    layout->setSpacing(10);
    auto* toolbar = new QHBoxLayout;
    toolbar->setSpacing(6);
    auto* home = new QPushButton(tr("主目录"), this);
    auto* desktop = new QPushButton(tr("桌面"), this);
    auto* downloads = new QPushButton(tr("下载"), this);
    up_ = new QPushButton(tr("上一级"), this);
    up_->setEnabled(false);
    auto* refresh = new QPushButton(tr("刷新"), this);
    for (auto* button : {home, desktop, downloads, up_, refresh}) {
        button->setProperty("buttonRole", QStringLiteral("ghost"));
        button->setCursor(Qt::PointingHandCursor);
        toolbar->addWidget(button);
    }
    toolbar->addStretch(1);
    layout->addLayout(toolbar);
    connect(home, &QPushButton::clicked, this, [this] { request({}); });
    connect(desktop, &QPushButton::clicked, this, [this] { request("~/Desktop"); });
    connect(downloads, &QPushButton::clicked, this, [this] { request("~/Downloads"); });
    connect(up_, &QPushButton::clicked, this, [this] { if (!parent_.empty()) request(parent_); });
    connect(refresh, &QPushButton::clicked, this, [this] { request(current_); });

    auto* controls = new QHBoxLayout;
    path_ = new QLineEdit(this);
    path_->setAccessibleName(tr("远程路径"));
    path_->setPlaceholderText(tr("输入远程路径并按回车"));
    filter_ = new QLineEdit(this);
    filter_->setAccessibleName(tr("按名称筛选"));
    filter_->setPlaceholderText(tr("按名称筛选"));
    controls->addWidget(path_, 2);
    controls->addWidget(filter_, 1);
    layout->addLayout(controls);

    table_ = new QTableWidget(0, 3, this);
    table_->setHorizontalHeaderLabels({tr("名称"), tr("大小"), tr("修改时间")});
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    table_->verticalHeader()->hide();
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout->addWidget(table_, 1);

    status_ = new QLabel(this);
    status_->setTextFormat(Qt::PlainText);
    status_->setWordWrap(true);
    layout->addWidget(status_);
    auto* actions = new QHBoxLayout;
    actions->setSpacing(8);
    auto* downloadDefault = new QPushButton(tr("下载到默认下载目录"), this);
    downloadDefault->setProperty("buttonRole", QStringLiteral("primary"));
    downloadDefault->setCursor(Qt::PointingHandCursor);
    auto* downloadCustom = new QPushButton(tr("下载到指定目录…"), this);
    downloadCustom->setProperty("buttonRole", QStringLiteral("soft"));
    downloadCustom->setCursor(Qt::PointingHandCursor);
    auto* close = new QPushButton(tr("关闭"), this);
    close->setCursor(Qt::PointingHandCursor);
    actions->addWidget(downloadDefault);
    actions->addWidget(downloadCustom);
    actions->addStretch();
    actions->addWidget(close);
    layout->addLayout(actions);

    requestTimer_ = new QTimer(this);
    requestTimer_->setSingleShot(true);
    connect(requestTimer_, &QTimer::timeout, this, [this] {
        pending_.clear();
        table_->setEnabled(true);
        status_->setText(tr("读取远程目录超时，请刷新重试"));
    });
    connect(path_, &QLineEdit::returnPressed, this, [this] { request(path_->text().toStdString()); });
    connect(filter_, &QLineEdit::textChanged, this, &RemoteFilesDialog::applyFilter);
    connect(table_, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
        const auto& entry = entries_.at(static_cast<std::size_t>(row));
        if (entry.is_dir) request(entry.path);
    });
    connect(downloadDefault, &QPushButton::clicked, this, [this] { download(false); });
    connect(downloadCustom, &QPushButton::clicked, this, [this] { download(true); });
    connect(close, &QPushButton::clicked, this, &QDialog::close);
    request({});
}

void RemoteFilesDialog::request(const std::string& path) {
    try {
        auto request = session_.requestRemoteFileList(path);
        if (!request.empty()) {
            pending_ = std::move(request);
            table_->setEnabled(false);
            status_->setText(tr("正在读取远程目录…"));
            requestTimer_->start(8000);
            return;
        }
    } catch (const std::exception&) {
        status_->setText(tr("远程路径不合法或过长"));
        return;
    }
    status_->setText(tr("远程文件通道未就绪，请稍后重试"));
}

bool RemoteFilesDialog::setFileList(const FileListResponse& response) {
    if (pending_.empty() || response.req_id != pending_) return false;
    pending_.clear();
    requestTimer_->stop();
    table_->setEnabled(true);
    if (!response.ok) {
        status_->setText(tr("无法读取远程目录 · %1").arg(QString::fromStdString(response.error)));
        return true;
    }
    current_ = response.current_path;
    parent_ = response.parent_path;
    up_->setEnabled(!parent_.empty());
    path_->setText(QString::fromStdString(current_));
    entries_ = response.entries;
    table_->clearContents();
    table_->clearSelection();
    table_->setRowCount(static_cast<int>(entries_.size()));
    for (int row = 0; row < table_->rowCount(); ++row) {
        const auto& entry = entries_[static_cast<std::size_t>(row)];
        auto name = QString::fromStdString(entry.name);
        if (entry.is_dir) name = tr("📁 %1").arg(name);
        table_->setItem(row, 0, new QTableWidgetItem(name));
        table_->setItem(row, 1, new QTableWidgetItem(entry.is_dir ? QString{} :
            QLocale().formattedDataSize(static_cast<qint64>(entry.size))));
        table_->setItem(row, 2, new QTableWidgetItem(
            QLocale().toString(QDateTime::fromSecsSinceEpoch(entry.mtime_sec), QLocale::ShortFormat)));
    }
    applyFilter(filter_->text());
    status_->setText(response.truncated ? tr("目录较大，仅显示前 %1 项").arg(entries_.size()) : QString{});
    return true;
}

void RemoteFilesDialog::showDownloadError(const QString& message) {
    if (pending_.empty()) status_->setText(message);
}

void RemoteFilesDialog::applyFilter(const QString& filter) {
    for (int row = 0; row < table_->rowCount(); ++row) {
        const auto name = QString::fromStdString(entries_[static_cast<std::size_t>(row)].name);
        table_->setRowHidden(row, !name.contains(filter, Qt::CaseInsensitive));
    }
}

void RemoteFilesDialog::download(bool chooseDirectory) {
    if (!pending_.empty()) return;
    std::vector<std::string> paths;
    for (const auto& index : table_->selectionModel()->selectedRows()) {
        if (table_->isRowHidden(index.row())) continue;
        const auto& entry = entries_[static_cast<std::size_t>(index.row())];
        if (entry.is_dir) {
            status_->setText(tr("暂不支持直接下载整个文件夹，请双击进入后选择文件，或先压缩文件夹"));
            return;
        }
        paths.push_back(entry.path);
    }
    if (paths.empty() || paths.size() > dragFileLimit) {
        status_->setText(tr("请选择 1 至 %1 个文件").arg(dragFileLimit));
        return;
    }
    std::filesystem::path target;
    if (chooseDirectory) {
        const auto directory = QFileDialog::getExistingDirectory(this, tr("选择本机保存目录"));
        if (directory.isEmpty()) return;
        target = QFile::encodeName(directory).constData();
    }
    try {
        if (session_.requestRemoteDownload(paths, std::move(target))) {
            status_->setText(tr("已请求下载 %1 个文件，请查看传输面板").arg(paths.size()));
            return;
        }
    } catch (const std::exception&) {
        status_->setText(tr("所选路径过长，请减少本批文件数量"));
        return;
    }
    status_->setText(tr("无法请求下载，请检查连接后重试"));
}

} // namespace lanremote
