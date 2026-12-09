#pragma once

#include "platform/interfaces.hpp"

#include <QObject>
#include <QString>

#include <functional>
#include <mutex>
#include <memory>
#include <variant>

class QClipboard;

namespace lanremote {

#ifdef LANREMOTE_HAS_WAYLAND
namespace wayland { class WaylandPortal; }
#endif

class QtClipboard final : public QObject, public IClipboard {
public:
    explicit QtClipboard(QObject* parent = nullptr);
    ~QtClipboard() override;
    void refresh();
    std::optional<ClipboardContent> read() const override;
    void write(const ClipboardContent& content) override;
    bool supportsFileClipboard() const override { return true; }
    ClipboardFiles readFiles() const override;
    std::uint64_t revision() const override;
    void writeFiles(const ClipboardFiles& files) override;
    bool canConfirmFilePaste() const override;
    std::uint64_t filePasteConsumptionCounter() const override;
    bool waitForFilePasteConsumed(std::uint64_t after, std::chrono::milliseconds timeout, std::stop_token stop) override;
    bool writeFilesForDrop(const ClipboardFiles& files, std::stop_token stop) override;

    // Copy UI data that is local to this device, such as the Host PIN.
    void copyLocalText(const QString& text);
    std::function<void()> onChange;

private:
    void updateSnapshot();
    void storeLocalSnapshot(std::optional<ClipboardContent> snapshot, std::vector<std::filesystem::path> paths);
#ifdef LANREMOTE_HAS_WAYLAND
    void updatePortalSnapshot(std::string mime, std::vector<std::uint8_t> data);
    std::shared_ptr<wayland::WaylandPortal> portal_;
    std::uint64_t writeGeneration_{};
    std::string portalLocalOnlyDigest_;
#endif
#ifdef Q_OS_MACOS
    std::int64_t lastChangeCount_{};
#endif
    using Pending = std::variant<ClipboardContent, ClipboardFiles>;
    void queueWrite(Pending pending);
    void applyPending();
    bool applyFileUrls(const ClipboardFiles& files);

    QClipboard* clipboard_;
    mutable std::mutex mutex_;
    std::optional<ClipboardContent> snapshot_;
    ClipboardFiles files_;
    std::optional<Pending> pending_;
    QString localOnlyText_;
    std::string lastRemoteDigest_;
    bool applyScheduled_{};
    bool applyingRemote_{};
};

} // namespace lanremote
