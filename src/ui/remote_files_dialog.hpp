#pragma once

#include "core/protocol.hpp"

#include <QDialog>
#include <QString>

#include <string>
#include <vector>

class QLabel;
class QLineEdit;
class QPushButton;
class QTableWidget;
class QTimer;

namespace lanremote {

class SessionViewer;

class RemoteFilesDialog final : public QDialog {
public:
    explicit RemoteFilesDialog(SessionViewer& session, QWidget* parent = nullptr);
    bool setFileList(const FileListResponse& response);
    void showDownloadError(const QString& message);

private:
    void request(const std::string& path);
    void applyFilter(const QString& filter);
    void download(bool chooseDirectory);

    SessionViewer& session_;
    QLineEdit* path_{};
    QLineEdit* filter_{};
    QLabel* status_{};
    QPushButton* up_{};
    QTableWidget* table_{};
    QTimer* requestTimer_{};
    std::string current_;
    std::string parent_;
    std::string pending_;
    std::vector<RemoteFileEntry> entries_;
};

} // namespace lanremote
