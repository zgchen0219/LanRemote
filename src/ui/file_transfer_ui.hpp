#pragma once

#include "core/file_transfer.hpp"

#include <QWidget>

#include <functional>
#include <map>
#include <mutex>
#include <string>

class QLabel;
class QProgressBar;
class QPushButton;
class QScrollArea;
class QVBoxLayout;

namespace lanremote {

class FileTransferPanel final : public QWidget {
public:
    explicit FileTransferPanel(QWidget* parent = nullptr);
    void updateTransfer(const FileTransferProgress& progress);
    void postTransfer(FileTransferProgress progress);
    std::function<void(const std::string&)> onCancel;

private:
    struct Row {
        QWidget* widget;
        QLabel* filename;
        QLabel* status;
        QProgressBar* progress;
        QPushButton* cancel;
        bool finished{};
    };

    void resizeRows();

    QScrollArea* scroll_;
    QVBoxLayout* layout_;
    std::map<std::string, Row> rows_;
    std::mutex pendingMutex_;
    std::map<std::string, FileTransferProgress> pending_;
    bool updatePosted_{};
};

} // namespace lanremote
