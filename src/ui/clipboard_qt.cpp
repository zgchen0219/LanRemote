#include "ui/clipboard_qt.hpp"

#include "core/protocol.hpp"
#ifdef Q_OS_LINUX
#include "core/wayland_support.hpp"
#endif
#include "ui/file_urls.hpp"
#ifdef LANREMOTE_HAS_WAYLAND
#include "platform/factory.hpp"
#include "platform/linux/wayland_portal.hpp"
#endif

#include <QBuffer>
#include <QClipboard>
#include <QGuiApplication>
#include <QImage>
#include <QImageReader>
#include <QMimeData>
#include <QPixmap>
#include <QPointer>
#include <QScopedValueRollback>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QWindow>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace lanremote {
#ifdef Q_OS_MACOS
std::int64_t macosPasteboardChangeCount();
bool macosWritePasteboardText(std::string_view utf8);
bool macosWritePasteboardPng(std::span<const std::uint8_t> png);
bool macosWritePasteboardFileUrls(const std::vector<std::filesystem::path>& paths);
void* macosBeginNoAppNapActivity(const char* reason);
void macosEndNoAppNapActivity(void* token);
#endif
namespace {

constexpr qsizetype maxClipboardBytes = 16 * 1024 * 1024;
constexpr qint64 maxImagePixels = 64 * 1024 * 1024;
const auto pngMime = QStringLiteral("image/png");
const auto utf8Mime = QStringLiteral("text/plain;charset=utf-8");
const auto stagedUrlsMime = QStringLiteral("application/x-lanremote-local-staged-files");

std::string contentDigest(const ClipboardContent& content) {
    return content.mime_type + sha256Hex(content.data);
}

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

std::optional<ClipboardContent> readEncodedImage(QByteArray data, const QByteArray& format) {
    if (data.isEmpty() || data.size() > maxClipboardBytes) return {};
    QBuffer buffer(&data);
    if (!buffer.open(QIODevice::ReadOnly)) return {};
    QImageReader reader(&buffer, format);
    if (!supportedImageSize(reader.size())) return {};
    const auto image = reader.read();
    if (image.isNull()) return {};
    if (format == "png") return asContent("image/png", data);
    QByteArray png;
    QBuffer output(&png);
    if (!output.open(QIODevice::WriteOnly) || !image.save(&output, "PNG")) return {};
    return asContent("image/png", png);
}

std::optional<ClipboardContent> readClipboard(const QClipboard& clipboard, bool allowImplicitImage) {
    const auto* mime = clipboard.mimeData();
    if (!mime) {
        return std::nullopt;
    }
    if (mime->hasFormat(pngMime)) {
        if (auto content = readEncodedImage(mime->data(pngMime), "png")) return content;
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
                if (auto content = asContent("image/png", data)) return content;
            }
        }
    }
    for (const auto& format : {QStringLiteral("UTF8_STRING"), utf8Mime}) {
        if (mime->hasFormat(format)) {
            if (auto content = asContent(std::string(clipboardTextMime), mime->data(format))) return content;
        }
    }
    if (mime->hasText()) {
        return asContent("text/plain;charset=utf-8", mime->text().toUtf8());
    }
    return std::nullopt;
}

} // namespace

QtClipboard::QtClipboard(QObject* parent) : QObject(parent), clipboard_(QGuiApplication::clipboard()) {
#ifdef Q_OS_MACOS
    lastChangeCount_ = macosPasteboardChangeCount();
    pollTimer_ = new QTimer(this);
    connect(pollTimer_, &QTimer::timeout, this, &QtClipboard::refresh);
    pollTimer_->setInterval(80);
#endif
#ifdef Q_OS_LINUX
    isWayland_ = QGuiApplication::platformName().startsWith(QStringLiteral("wayland"), Qt::CaseInsensitive);
    if (qGuiApp) {
        connect(qGuiApp, &QGuiApplication::focusWindowChanged, this, [this](QWindow* window) {
            if (window) handleFocusGained();
        });
        connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
            if (state == Qt::ApplicationActive && QGuiApplication::focusWindow()) handleFocusGained();
        });
    }
    pollTimer_ = new QTimer(this);
    connect(pollTimer_, &QTimer::timeout, this, [this] {
        if (!QGuiApplication::focusWindow()) return;
#ifdef LANREMOTE_HAS_WAYLAND
        if (portalClipboardAvailable()) {
            bool empty{};
            {
                std::lock_guard lock(mutex_);
                empty = !snapshot_ && files_.paths.empty() && !pending_ && !deferredRemoteWrite_;
            }
            if (empty) updateSnapshot(false);
            return;
        }
#endif
        updateSnapshot(false);
    });
    pollTimer_->setInterval(250);
#endif
#ifdef LANREMOTE_HAS_WAYLAND
    portal_ = waylandClipboardPortal();
    if (portal_) {
        portal_->setClipboardFilesWrittenObserver([this](std::size_t count) {
            QMetaObject::invokeMethod(this, [this, count] {
                if (onFilesSynced) onFilesSynced(count);
            }, Qt::QueuedConnection);
        });
        portal_->setClipboardObserver([this](std::string mime, std::vector<std::uint8_t> bytes) {
            std::uint64_t observed;
            {
                std::lock_guard lock(mutex_);
                observed = writeGeneration_;
            }
            QMetaObject::invokeMethod(this, [this, observed, mime = std::move(mime), bytes = std::move(bytes)]() mutable {
                {
                    std::lock_guard lock(mutex_);
                    if (observed != writeGeneration_) return;
                }
                if (portalClipboardAvailable()) {
                    updatePortalSnapshot(std::move(mime), std::move(bytes));
                }
            }, Qt::QueuedConnection);
        });
    }
#endif
    updateSnapshot(false);
    connect(clipboard_, &QClipboard::dataChanged, this, [this] { refresh(); });
}

void QtClipboard::setActiveSession(bool active) {
    if (!pollTimer_ || active == pollTimer_->isActive()) return;
    if (active) {
#ifdef Q_OS_MACOS
        noAppNapActivity_ = macosBeginNoAppNapActivity("LanRemote active session clipboard sync");
        lastChangeCount_ = -1;
#endif
        pollTimer_->start();
        refresh();
    } else {
        pollTimer_->stop();
#ifdef Q_OS_MACOS
        macosEndNoAppNapActivity(noAppNapActivity_);
        noAppNapActivity_ = nullptr;
#endif
    }
}

QtClipboard::~QtClipboard() {
#ifdef Q_OS_MACOS
    macosEndNoAppNapActivity(noAppNapActivity_);
    noAppNapActivity_ = nullptr;
#endif
#ifdef LANREMOTE_HAS_WAYLAND
    if (portal_) {
        portal_->setClipboardObserver({});
        portal_->setClipboardFilesWrittenObserver({});
    }
#endif
}

#ifdef LANREMOTE_HAS_WAYLAND
bool QtClipboard::portalClipboardAvailable() const {
    return portal_ && portal_->clipboardAvailable();
}
#endif

void QtClipboard::refresh() {
#ifdef LANREMOTE_HAS_WAYLAND
    if (portalClipboardAvailable()) {
        bool empty{};
        {
            std::lock_guard lock(mutex_);
            empty = !snapshot_ && files_.paths.empty() && !pending_ && !deferredRemoteWrite_;
        }
        if (empty && QGuiApplication::focusWindow()) {
            updateSnapshot(false);
        }
        return;
    }
#endif
#ifdef Q_OS_MACOS
    const auto count = macosPasteboardChangeCount();
    if (count == lastChangeCount_) return;
    lastChangeCount_ = count;
    updateSnapshot(true);
#else
    updateSnapshot(false);
#endif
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

std::uint64_t QtClipboard::beginReverseClipboardCapture() {
#ifdef LANREMOTE_HAS_WAYLAND
    if (portal_) return portal_->beginReverseClipboardCapture();
#endif
    return 0;
}

void QtClipboard::endReverseClipboardCapture() {
#ifdef LANREMOTE_HAS_WAYLAND
    if (portal_) portal_->endReverseClipboardCapture();
#endif
}

std::vector<std::filesystem::path> QtClipboard::waitForCapturedFiles(std::uint64_t generation,
                                                                   std::chrono::milliseconds timeout) {
#ifdef LANREMOTE_HAS_WAYLAND
    if (portal_) return portal_->waitForCapturedFiles(generation, timeout);
#else
    static_cast<void>(generation);
    static_cast<void>(timeout);
#endif
    return {};
}

bool QtClipboard::canConfirmFilePaste() const {
#ifdef LANREMOTE_HAS_WAYLAND
    return portal_ && portal_->clipboardAvailable();
#else
    return false;
#endif
}

std::uint64_t QtClipboard::filePasteConsumptionCounter() const {
#ifdef LANREMOTE_HAS_WAYLAND
    if (portal_) return portal_->fileSelectionTransferCount();
#endif
    return 0;
}

bool QtClipboard::waitForFilePasteConsumed(std::uint64_t after, std::chrono::milliseconds timeout,
                                           std::stop_token stop) {
#ifdef LANREMOTE_HAS_WAYLAND
    return portal_ && portal_->waitForFileSelectionConsumed(after, timeout, stop);
#else
    return IClipboard::waitForFilePasteConsumed(after, timeout, stop);
#endif
}

bool QtClipboard::writeFilesForDrop(const ClipboardFiles& files, std::stop_token stop) {
    if (stop.stop_requested()) return false;
#ifdef LANREMOTE_HAS_WAYLAND
    if (portal_ && portal_->clipboardAvailable()) {
        if (files.paths.empty() || files.paths.size() > dragFileLimit || files.revision != revision()) return false;
        if (!portal_->setClipboardFilesSync(files.paths, stop)) return false;
        std::lock_guard lock(mutex_);
        if (files.revision == files_.revision) {
            snapshot_.reset();
            files_.paths.clear();
            ++files_.revision;
            ++writeGeneration_;
        }
        return true;
    }
#endif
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
#ifdef LANREMOTE_HAS_WAYLAND
    if (portal_ && portal_->clipboardAvailable()) {
        portal_->setClipboardFiles(files.paths);
        const QScopedValueRollback applying(applyingRemote_, true);
        storeLocalSnapshot({}, {});
        return true;
    }
#endif
    for (const auto& path : files.paths) {
        std::error_code error;
        if (!path.is_absolute() || path.native().find('\0') != std::string::npos ||
            !std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error))) return false;
    }
    const QScopedValueRollback applying(applyingRemote_, true);
#ifdef Q_OS_MACOS
    const bool written = macosWritePasteboardFileUrls(files.paths);
    // The change count covers both synchronous notifications and the poller.
    lastChangeCount_ = macosPasteboardChangeCount();
    storeLocalSnapshot({}, {});
    return written;
#else
    QList<QUrl> urls;
    for (const auto& path : files.paths) urls.push_back(QUrl::fromLocalFile(QFile::decodeName(path.c_str())));
    auto mime = std::make_unique<QMimeData>();
    mime->setUrls(urls);
#ifdef Q_OS_LINUX
    mime->setData(QStringLiteral("x-special/gnome-copied-files"),
                  QByteArray::fromStdString(formatWaylandFileSelection("x-special/gnome-copied-files", files.paths)));
#endif
    // Suppress both file-list and Qt text echoes of staged URLs.
    mime->setData(stagedUrlsMime, QByteArrayLiteral("1"));
    clipboard_->setMimeData(mime.release());
    storeLocalSnapshot({}, {});
    const auto* current = clipboard_->mimeData();
    return current && current->urls() == urls;
#endif
}

void QtClipboard::queueWrite(Pending pending) {
    {
        std::lock_guard lock(mutex_);
        if (const auto* files = std::get_if<ClipboardFiles>(&pending);
            files && files->revision != files_.revision) {
            return;
        }
        deferredRemoteWrite_.reset();
        if (const auto* content = std::get_if<ClipboardContent>(&pending)) {
            snapshot_ = *content;
            localOnlyText_.clear();
            files_.paths.clear();
            ++files_.revision;
            lastRemoteDigest_ = contentDigest(*content);
        }
#ifdef LANREMOTE_HAS_WAYLAND
        ++writeGeneration_;
#endif
        pending_ = std::move(pending);
        if (applyScheduled_) return;
        applyScheduled_ = true;
    }
    QMetaObject::invokeMethod(this, [this] { applyPending(); }, Qt::QueuedConnection);
}

void QtClipboard::copyLocalText(const QString& text) {
    {
        std::lock_guard lock(mutex_);
#ifdef LANREMOTE_HAS_WAYLAND
        ++writeGeneration_;
        const auto bytes = text.toUtf8();
        if (portal_) portalLocalOnlyDigest_ = sha256Hex({reinterpret_cast<const std::uint8_t*>(bytes.constData()),
                                                       static_cast<std::size_t>(bytes.size())});
#endif
        localOnlyText_ = text;
        snapshot_.reset();
        files_.paths.clear();
        ++files_.revision;
        pending_.reset();
        deferredRemoteWrite_.reset();
        lastRemoteDigest_.clear();
    }
#ifdef Q_OS_MACOS
    const auto utf8 = text.toUtf8();
    if (!macosWritePasteboardText({utf8.constData(), static_cast<std::size_t>(utf8.size())})) {
        clipboard_->setText(text);
    }
    lastChangeCount_ = macosPasteboardChangeCount();
#else
    clipboard_->setText(text);
#endif
}

void QtClipboard::updateSnapshot(bool forceNotify) {
    if (applyingRemote_) return;
    {
        std::lock_guard lock(mutex_);
        if (deferredRemoteWrite_) return;
    }
    const auto* mime = clipboard_->mimeData();
    const bool remoteFiles = mime && mime->hasFormat(stagedUrlsMime);
    auto paths = !remoteFiles && !applyingRemote_ && mime && !mime->hasFormat(pngMime)
        ? localFileUrls(mime).files : std::vector<std::filesystem::path>{};
    if (paths.size() > dragFileLimit) paths.resize(dragFileLimit);
    // Finder can supply a TIFF icon alongside its file URL. Only explicit PNG
    // data takes priority over a valid file URL.
    auto snapshot = remoteFiles ? std::nullopt : readClipboard(*clipboard_, paths.empty());
    storeLocalSnapshot(std::move(snapshot), std::move(paths), forceNotify);
}

#ifdef Q_OS_LINUX
void QtClipboard::handleFocusGained() {
#ifdef LANREMOTE_HAS_WAYLAND
    if (portalClipboardAvailable()) {
        refresh();
        return;
    }
#endif
    bool hasDeferred{};
    {
        std::lock_guard lock(mutex_);
        hasDeferred = deferredRemoteWrite_.has_value();
    }
    if (hasDeferred && isWayland_) {
        if (!deferredFlushScheduled_) {
            deferredFlushScheduled_ = true;
            QPointer<QtClipboard> self(this);
            QTimer::singleShot(45, this, [self] {
                if (self) {
                    self->deferredFlushScheduled_ = false;
                    self->flushDeferredRemoteWrite();
                }
            });
        }
        return;
    }
    updateSnapshot(false);
    // On Wayland, wl_data_device.selection can arrive shortly after focus gain.
    QPointer<QtClipboard> self(this);
    for (const int delayMs : {45, 150}) {
        QTimer::singleShot(delayMs, this, [self] {
            if (self && QGuiApplication::focusWindow()) {
                self->refresh();
            }
        });
    }
}

void QtClipboard::flushDeferredRemoteWrite() {
    if (applyingRemote_ || !QGuiApplication::focusWindow()) return;
#ifdef LANREMOTE_HAS_WAYLAND
    if (portalClipboardAvailable()) {
        std::optional<Pending> deferred;
        {
            std::lock_guard lock(mutex_);
            deferred.swap(deferredRemoteWrite_);
        }
        if (deferred) applyWriteNow(std::move(*deferred));
        return;
    }
#endif
    const auto* mime = clipboard_->mimeData();
    const bool remoteFiles = mime && mime->hasFormat(stagedUrlsMime);
    auto paths = !remoteFiles && mime && !mime->hasFormat(pngMime)
        ? localFileUrls(mime).files : std::vector<std::filesystem::path>{};
    if (paths.size() > dragFileLimit) paths.resize(dragFileLimit);
    auto snapshot = remoteFiles ? std::nullopt : readClipboard(*clipboard_, paths.empty());
    const std::string currentDigest = snapshot ? contentDigest(*snapshot) : std::string{};

    std::optional<Pending> deferred;
    bool localChanged{};
    {
        std::lock_guard lock(mutex_);
        if (!deferredRemoteWrite_) return;
        const bool newLocalTextOrImg = !currentDigest.empty() && currentDigest != lastObservedLocalDigest_ &&
            currentDigest != lastRemoteDigest_;
        const bool newLocalFiles = !paths.empty();
        localChanged = newLocalTextOrImg || newLocalFiles;
        if (localChanged) {
            deferredRemoteWrite_.reset();
        } else {
            deferred.swap(deferredRemoteWrite_);
        }
    }
    if (localChanged) {
        storeLocalSnapshot(std::move(snapshot), std::move(paths), true);
    } else if (deferred) {
        applyWriteNow(std::move(*deferred));
    }
}
#endif

#ifdef LANREMOTE_HAS_WAYLAND
void QtClipboard::updatePortalSnapshot(std::string mime, std::vector<std::uint8_t> data) {
    if (data.empty() || data.size() > static_cast<std::size_t>(maxClipboardBytes)) return;
    const auto* bytes = reinterpret_cast<const char*>(data.data());
    if (mime == "text/uri-list" || mime == "x-special/gnome-copied-files") {
        auto parsedFiles = parseWaylandFileSelection(mime, {bytes, data.size()});
        if (!parsedFiles.empty()) {
            storeLocalSnapshot({}, std::move(parsedFiles), true);
            return;
        }
        if (mime == "text/uri-list") {
            if (auto fallbackText = waylandUriListTextFallback({bytes, data.size()})) {
                std::vector<std::uint8_t> textBytes(fallbackText->begin(), fallbackText->end());
                {
                    std::lock_guard lock(mutex_);
                    if (!portalLocalOnlyDigest_.empty() && sha256Hex(textBytes) == portalLocalOnlyDigest_) return;
                }
                storeLocalSnapshot(ClipboardContent{std::string(clipboardTextMime), std::move(textBytes)}, {}, true);
                return;
            }
        }
        storeLocalSnapshot({}, {}, false);
    } else if (mime.starts_with("image/")) {
        storeLocalSnapshot(readEncodedImage(QByteArray::fromRawData(bytes, static_cast<qsizetype>(data.size())),
                                            QByteArray::fromStdString(mime.substr(6))), {}, true);
    } else {
        if (mime == "STRING") {
            const auto text = QString::fromLatin1(bytes, static_cast<qsizetype>(data.size())).toUtf8();
            if (text.size() > maxClipboardBytes) return;
            data.assign(text.begin(), text.end());
        }
        {
            std::lock_guard lock(mutex_);
            if (!portalLocalOnlyDigest_.empty() && sha256Hex(data) == portalLocalOnlyDigest_) return;
        }
        storeLocalSnapshot(ClipboardContent{std::string(clipboardTextMime), std::move(data)}, {}, true);
    }
}
#endif

void QtClipboard::storeLocalSnapshot(std::optional<ClipboardContent> snapshot,
                                     std::vector<std::filesystem::path> paths,
                                     bool forceNotify) {
    {
        std::lock_guard lock(mutex_);
        if (pending_) return;
        if (!localOnlyText_.isEmpty() && snapshot && snapshot->mime_type == clipboardTextMime) {
            const auto& data = snapshot->data;
            if (QString::fromUtf8(reinterpret_cast<const char*>(data.data()),
                                  static_cast<qsizetype>(data.size())) == localOnlyText_) return;
            localOnlyText_.clear();
        }
        const std::string digest = snapshot ? contentDigest(*snapshot) : std::string{};
        if (!digest.empty() && !lastRemoteDigest_.empty() && lastRemoteDigest_ == digest) return;
        if (!digest.empty()) {
            lastObservedLocalDigest_ = digest;
        }
        if (!digest.empty() || !paths.empty()) {
            deferredRemoteWrite_.reset();
        }
        lastRemoteDigest_.clear();
        const bool same = (!snapshot && !snapshot_) ||
            (snapshot && snapshot_ && snapshot->mime_type == snapshot_->mime_type && snapshot->data == snapshot_->data);
        if (same && paths == files_.paths && !forceNotify) return;
        if (!same || paths != files_.paths) {
            files_.paths = std::move(paths);
            ++files_.revision;
            snapshot_ = std::move(snapshot);
        }
    }
    if (!applyingRemote_ && onChange) onChange();
}

void QtClipboard::applyPending() {
    std::optional<Pending> pending;
    {
        std::lock_guard lock(mutex_);
        pending.swap(pending_);
        applyScheduled_ = false;
    }
    if (!pending) return;
    applyWriteNow(std::move(*pending));
}

void QtClipboard::applyWriteNow(Pending pending) {
    if (const auto* files = std::get_if<ClipboardFiles>(&pending)) {
#ifdef Q_OS_LINUX
        bool deferWayland = isWayland_ && !QGuiApplication::focusWindow();
#ifdef LANREMOTE_HAS_WAYLAND
        if (portalClipboardAvailable()) deferWayland = false;
#endif
        if (deferWayland) {
            std::lock_guard lock(mutex_);
            deferredRemoteWrite_ = std::move(pending);
            return;
        }
#endif
        if (applyFileUrls(*files)) {
#ifdef LANREMOTE_HAS_WAYLAND
            if (portalClipboardAvailable()) return; // The portal reports completion asynchronously.
#endif
            if (onFilesSynced) onFilesSynced(files->paths.size());
        }
        return;
    }
    auto* content = std::get_if<ClipboardContent>(&pending);
#ifdef LANREMOTE_HAS_WAYLAND
    if (portalClipboardAvailable()) {
        {
            std::lock_guard lock(mutex_);
            lastRemoteDigest_ = contentDigest(*content);
        }
        portal_->setClipboardContent(std::move(content->mime_type), std::move(content->data));
        return;
    }
#endif
#ifdef Q_OS_LINUX
    if (isWayland_ && !QGuiApplication::focusWindow()) {
        std::lock_guard lock(mutex_);
        lastRemoteDigest_ = contentDigest(*content);
        deferredRemoteWrite_ = std::move(pending);
        return;
    }
#endif
    const QByteArray data(reinterpret_cast<const char*>(content->data.data()),
                          static_cast<qsizetype>(content->data.size()));
    const QScopedValueRollback applying(applyingRemote_, true);
    {
        std::lock_guard lock(mutex_);
        lastRemoteDigest_ = contentDigest(*content);
    }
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
#ifdef Q_OS_MACOS
        if (macosWritePasteboardPng(content->data)) {
            lastChangeCount_ = macosPasteboardChangeCount();
            return;
        }
#endif
        auto mime = std::make_unique<QMimeData>();
        mime->setImageData(image);
        mime->setData(pngMime, data);
        clipboard_->setMimeData(mime.release());
    } else {
#ifdef Q_OS_MACOS
        if (macosWritePasteboardText({reinterpret_cast<const char*>(content->data.data()), content->data.size()})) {
            lastChangeCount_ = macosPasteboardChangeCount();
            return;
        }
#endif
        auto mime = std::make_unique<QMimeData>();
        mime->setText(QString::fromUtf8(data));
        mime->setData(utf8Mime, data);
        clipboard_->setMimeData(mime.release());
    }
#ifdef Q_OS_MACOS
    lastChangeCount_ = macosPasteboardChangeCount();
#endif
}

} // namespace lanremote
