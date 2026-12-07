#pragma once

#include "platform/interfaces.hpp"

#include <QObject>
#include <QString>

#include <functional>
#include <mutex>

class QClipboard;

namespace lanremote {

class QtClipboard final : public QObject, public IClipboard {
public:
    explicit QtClipboard(QObject* parent = nullptr);
    std::optional<ClipboardContent> read() const override;
    void write(const ClipboardContent& content) override;

    // Copy UI data that is local to this device, such as the Host PIN.
    void copyLocalText(const QString& text);
    std::function<void()> onChange;

private:
    void updateSnapshot();
    void applyPending();

    QClipboard* clipboard_;
    mutable std::mutex mutex_;
    std::optional<ClipboardContent> snapshot_;
    std::optional<ClipboardContent> pending_;
    QString localOnlyText_;
    bool applyScheduled_{};
    bool applyingRemote_{};
};

} // namespace lanremote
