#include "ui/clipboard_qt.hpp"

#include "core/protocol.hpp"
#include "ui/file_urls.hpp"

#include <QBuffer>
#include <QClipboard>
#include <QGuiApplication>
#include <QImage>
#include <QImageReader>
#include <QMimeData>
#include <QPixmap>
#include <QScopedValueRollback>
#include <QThread>
#include <QUrl>

#include <chrono>
#include <future>
#include <memory>
#include <utility>

namespace lanremote {
namespace {

constexpr qsizetype maxClipboardBytes = 16 * 1024 * 1024;
constexpr qint64 maxImagePixels = 64 * 1024 * 1024;
const auto pngMime = QStringLiteral("image/png");
const auto utf8Mime = QStringLiteral("text/plain;charset=utf-8");
const auto stagedUrlsMime = QStringLiteral("application/x-lanremote-local-staged-files");

bool supportedImageSize(QSize size) {
    return size.isValid() && size.width() > 0 && size.height() > 0 &&
           static_cast<qint64>(size.width()) * size.height() <= maxImagePixels;
}

std::optional<ClipboardContent> asContent(std::string mime, const QByteArray& data) {
    if (data.isEmpty() || data.size() > maxClipboardBytes) {
        return std::nullopt;
    }
    return ClipboardContent{std::move(mime), {data.begin(), data.end()}};
}

std::optional<ClipboardContent> readClipboard(const QClipboard& clipboard, bool allowImplicitImage) {
    const auto* mime = clipboard.mimeData();
    if (!mime) {
        return std::nullopt;
    }
    if (mime->hasFormat(pngMime)) {
        return asContent("image/png", mime->data(pngMime));
    }
    if (allowImplicitImage && mime->hasImage()) {
        const auto value = mime->imageData();
        auto image = qvariant_cast<QImage>(value);
        if (image.isNull()) {
            image = qvariant_cast<QPixmap>(value).toImage();
        }
        if (supportedImageSize(image.size())) {
            QByteArray data;
            QBuffer buffer(&data);
            if (buffer.open(QIODevice::WriteOnly) && image.save(&buffer, "PNG")) {
                return asContent("image/png", data);
            }
        }
    }
    if (mime->hasFormat(utf8Mime)) {
        return asContent("text/plain;charset=utf-8", mime->data(utf8Mime));
    }
    if (mime->hasText()) {
        return asContent("text/plain;charset=utf-8", mime->text().toUtf8());
    }
    return std::nullopt;
}

} // namespace

QtClipboard::QtClipboard(QObject* parent) : QObject(parent), clipboard_(QGuiApplication::clipboard()) {
    updateSnapshot();
    connect(clipboard_, &QClipboard::dataChanged, this, [this] { updateSnapshot(); });
}

std::optional<ClipboardContent> QtClipboard::read() const {
    std::lock_guard lock(mutex_);
    return snapshot_;
}

void QtClipboard::write(const ClipboardContent& content) {
    if (content.data.empty() || content.data.size() > static_cast<std::size_t>(maxClipboardBytes) ||
        (content.mime_type != "image/png" && content.mime_type != "text/plain;charset=utf-8")) {
        return;
    }
    queueWrite(content);
}

ClipboardFiles QtClipboard::readFiles() const {
    std::lock_guard lock(mutex_);
    return files_;
}

std::uint64_t QtClipboard::revision() const {
    std::lock_guard lock(mutex_);
    return files_.revision;
}

void QtClipboard::writeFiles(const ClipboardFiles& files) {
    if (!files.paths.empty() && files.paths.size() <= dragFileLimit) {
        queueWrite(files);
    }
}

bool QtClipboard::writeFilesForDrop(const ClipboardFiles& files, std::stop_token stop) {
    if (stop.stop_requested()) return false;
    if (QThread::currentThread() == thread()) return applyFileUrls(files);

    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    auto done = std::make_shared<std::promise<bool>>();
    auto result = done->get_future();
    if (!QMetaObject::invokeMethod(this, [this, files, stop, done, deadline] {
        done->set_value(!stop.stop_requested() && std::chrono::steady_clock::now() < deadline && applyFileUrls(files));
    }, Qt::QueuedConnection)) return false;

    while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
        if (result.wait_for(10ms) == std::future_status::ready) return result.get();
    }
    return false;
}

bool QtClipboard::applyFileUrls(const ClipboardFiles& files) {
    if (files.paths.empty() || files.paths.size() > dragFileLimit || files.revision != revision()) return false;
    QList<QUrl> urls;
    for (const auto& path : files.paths) {
        std::error_code error;
        if (!path.is_absolute() ||
            !std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error))) return false;
        urls.push_back(QUrl::fromLocalFile(QFile::decodeName(path.c_str())));
    }
    auto mime = std::make_unique<QMimeData>();
    const QScopedValueRollback applying(applyingRemote_, true);
    mime->setUrls(urls);
    // Suppress both file-list and Qt text echoes of staged URLs.
    mime->setData(stagedUrlsMime, QByteArrayLiteral("1"));
    clipboard_->setMimeData(mime.release());
    updateSnapshot();
    const auto* current = clipboard_->mimeData();
    return current && current->urls() == urls;
}

void QtClipboard::queueWrite(Pending pending) {
    {
        std::lock_guard lock(mutex_);
        if (const auto* files = std::get_if<ClipboardFiles>(&pending);
            files && files->revision != files_.revision) {
            return;
        }
        pending_ = std::move(pending);
        if (applyScheduled_) return;
        applyScheduled_ = true;
    }
    QMetaObject::invokeMethod(this, [this] { applyPending(); }, Qt::QueuedConnection);
}

void QtClipboard::copyLocalText(const QString& text) {
    localOnlyText_ = text;
    clipboard_->setText(text);
    updateSnapshot();
}

void QtClipboard::updateSnapshot() {
    const auto* mime = clipboard_->mimeData();
    const bool remoteFiles = mime && mime->hasFormat(stagedUrlsMime);
    auto paths = !remoteFiles && !applyingRemote_ && mime && !mime->hasFormat(pngMime)
        ? localFileUrls(mime).files : std::vector<std::filesystem::path>{};
    if (paths.size() > dragFileLimit) paths.resize(dragFileLimit);
    // Finder can supply a TIFF icon alongside its file URL. Only explicit PNG
    // data takes priority over a valid file URL.
    auto snapshot = remoteFiles ? std::nullopt : readClipboard(*clipboard_, paths.empty());
    if (!localOnlyText_.isEmpty()) {
        if (clipboard_->text() == localOnlyText_) {
            snapshot.reset();
            paths.clear();
        } else {
            localOnlyText_.clear();
        }
    }
    bool notify{};
    {
        std::lock_guard lock(mutex_);
        notify = !paths.empty() || !files_.paths.empty() ||
                 (snapshot && (!snapshot_ || snapshot->mime_type != snapshot_->mime_type ||
                               snapshot->data != snapshot_->data));
        files_.paths = std::move(paths);
        ++files_.revision;
        snapshot_ = std::move(snapshot);
    }
    if (notify && !applyingRemote_ && onChange) {
        onChange();
    }
}

void QtClipboard::applyPending() {
    std::optional<Pending> pending;
    {
        std::lock_guard lock(mutex_);
        pending.swap(pending_);
        applyScheduled_ = false;
    }
    if (!pending) return;
    auto mime = std::make_unique<QMimeData>();
    if (const auto* files = std::get_if<ClipboardFiles>(&*pending)) {
        static_cast<void>(applyFileUrls(*files));
        return;
    }
    const auto* content = std::get_if<ClipboardContent>(&*pending);
    const QByteArray data(reinterpret_cast<const char*>(content->data.data()),
                          static_cast<qsizetype>(content->data.size()));
    if (content->mime_type == "image/png") {
        QByteArray encoded = data;
        QBuffer buffer(&encoded);
        if (!buffer.open(QIODevice::ReadOnly)) {
            return;
        }
        QImageReader reader(&buffer, "png");
        if (!supportedImageSize(reader.size())) {
            return;
        }
        const auto image = reader.read();
        if (image.isNull()) {
            return;
        }
        mime->setImageData(image);
        mime->setData(pngMime, data);
    } else {
        mime->setText(QString::fromUtf8(data));
        mime->setData(utf8Mime, data);
    }
    // A Qt notification from an inbound write must stay local even if the
    // session has already seen a newer remote hash.
    const QScopedValueRollback applying(applyingRemote_, true);
    clipboard_->setMimeData(mime.release());
    updateSnapshot();
}

} // namespace lanremote
