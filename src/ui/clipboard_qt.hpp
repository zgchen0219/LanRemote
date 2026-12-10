#pragma once

#include "platform/interfaces.hpp"

#include <QObject>
#include <QString>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>

class QClipboard;
class QTimer;

namespace lanremote {

#ifdef LANREMOTE_HAS_WAYLAND
namespace wayland { class WaylandPortal; }
#endif

class QtClipboard final : public QObject, public IClipboard {
public:
    explicit QtClipboard(QObject* parent = nullptr);
    ~QtClipboard() override;
    void refresh();
    void setActiveSession(bool active);
    std::optional<ClipboardContent> read() const override;
    void write(const ClipboardContent& content) override;
    bool supportsFileClipboard() const override { return true; }
    ClipboardFiles readFiles() const override;
    std::uint64_t revision() const override;
    void writeFiles(const ClipboardFiles& files) override;
    bool canConfirmFilePaste() const override;
    std::uint64_t beginReverseClipboardCapture() override;
    void endReverseClipboardCapture() override;
    std::vector<std::filesystem::path> waitForCapturedFiles(std::uint64_t generation, std::chrono::milliseconds timeout) override;
    std::uint64_t filePasteConsumptionCounter() const override;
    bool waitForFilePasteConsumed(std::uint64_t after, std::chrono::milliseconds timeout, std::stop_token stop) override;
    bool writeFilesForDrop(const ClipboardFiles& files, std::stop_token stop) override;

    // Copy UI data that is local to this device, such as the Host PIN.
    void copyLocalText(const QString& text);
    std::function<void()> onChange;
    std::function<void(std::size_t)> onFilesSynced;

private:
    using Pending = std::variant<ClipboardContent, ClipboardFiles>;
    void updateSnapshot(bool forceNotify = false);
    void storeLocalSnapshot(std::optional<ClipboardContent> snapshot, std::vector<std::filesystem::path> paths,
                            bool forceNotify = false);
    void applyWriteNow(Pending pending);
#ifdef Q_OS_LINUX
    void handleFocusGained();
    void flushDeferredRemoteWrite();
#endif
#ifdef LANREMOTE_HAS_WAYLAND
    bool portalClipboardAvailable() const;
    void updatePortalSnapshot(std::string mime, std::vector<std::uint8_t> data);
    std::shared_ptr<wayland::WaylandPortal> portal_;
    std::uint64_t writeGeneration_{};
    std::string portalLocalOnlyDigest_;
#endif
#ifdef Q_OS_MACOS
    std::int64_t lastChangeCount_{};
    void* noAppNapActivity_{};
#endif
#ifdef Q_OS_LINUX
    bool isWayland_{};
    bool deferredFlushScheduled_{};
#endif
    void queueWrite(Pending pending);
    void applyPending();
    bool applyFileUrls(const ClipboardFiles& files);

    QTimer* pollTimer_{};
    QClipboard* clipboard_;
    mutable std::mutex mutex_;
    std::optional<ClipboardContent> snapshot_;
    ClipboardFiles files_;
    std::optional<Pending> pending_;
    std::optional<Pending> deferredRemoteWrite_;
    QString localOnlyText_;
    std::string lastRemoteDigest_;
    std::string lastObservedLocalDigest_;
    bool applyScheduled_{};
    bool applyingRemote_{};
};

} // namespace lanremote
