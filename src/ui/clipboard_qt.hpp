#pragma once

#include "platform/interfaces.hpp"

#include <QObject>
#include <QString>

#include <functional>
#include <mutex>
#include <variant>

class QClipboard;

namespace lanremote {

class QtClipboard final : public QObject, public IClipboard {
public:
    explicit QtClipboard(QObject* parent = nullptr);
    std::optional<ClipboardContent> read() const override;
    void write(const ClipboardContent& content) override;
    bool supportsFileClipboard() const override { return true; }
    ClipboardFiles readFiles() const override;
    std::uint64_t revision() const override;
    void writeFiles(const ClipboardFiles& files) override;
    bool writeFilesForDrop(const ClipboardFiles& files, std::stop_token stop) override;

    // Copy UI data that is local to this device, such as the Host PIN.
    void copyLocalText(const QString& text);
    std::function<void()> onChange;

private:
    void updateSnapshot();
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
    bool applyScheduled_{};
    bool applyingRemote_{};
};

} // namespace lanremote
