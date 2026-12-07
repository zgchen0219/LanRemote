#include "ui/clipboard_qt.hpp"

#include <QBuffer>
#include <QClipboard>
#include <QGuiApplication>
#include <QImage>
#include <QImageReader>
#include <QMimeData>
#include <QPixmap>
#include <QScopedValueRollback>

#include <memory>
#include <utility>

namespace lanremote {
namespace {

constexpr qsizetype maxClipboardBytes = 16 * 1024 * 1024;
constexpr qint64 maxImagePixels = 64 * 1024 * 1024;
const auto pngMime = QStringLiteral("image/png");
const auto utf8Mime = QStringLiteral("text/plain;charset=utf-8");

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

std::optional<ClipboardContent> readClipboard(const QClipboard& clipboard) {
    const auto* mime = clipboard.mimeData();
    if (!mime) {
        return std::nullopt;
    }
    if (mime->hasFormat(pngMime)) {
        return asContent("image/png", mime->data(pngMime));
    }
    if (mime->hasImage()) {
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
    {
        std::lock_guard lock(mutex_);
        pending_ = content;
        if (applyScheduled_) {
            return;
        }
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
    auto snapshot = readClipboard(*clipboard_);
    if (!localOnlyText_.isEmpty()) {
        if (clipboard_->text() == localOnlyText_) {
            snapshot.reset();
        } else {
            localOnlyText_.clear();
        }
    }
    bool notify{};
    {
        std::lock_guard lock(mutex_);
        notify = snapshot && (!snapshot_ || snapshot->mime_type != snapshot_->mime_type ||
                              snapshot->data != snapshot_->data);
        snapshot_ = std::move(snapshot);
    }
    if (notify && !applyingRemote_ && onChange) {
        onChange();
    }
}

void QtClipboard::applyPending() {
    std::optional<ClipboardContent> content;
    {
        std::lock_guard lock(mutex_);
        content.swap(pending_);
        applyScheduled_ = false;
    }
    if (!content) {
        return;
    }
    const QByteArray data(reinterpret_cast<const char*>(content->data.data()),
                          static_cast<qsizetype>(content->data.size()));
    auto mime = std::make_unique<QMimeData>();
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
