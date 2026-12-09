#pragma once

#include <QFile>
#include <QMimeData>
#include <QUrl>

#include <filesystem>
#include <vector>

namespace lanremote {

struct LocalFileUrls {
    std::vector<std::filesystem::path> files;
    bool has_directories{};
};

inline LocalFileUrls localFileUrls(const QMimeData* mime) {
    LocalFileUrls result;
    if (!mime || !mime->hasUrls()) return result;
    for (const auto& url : mime->urls()) {
        if (!url.isLocalFile() || !url.host().isEmpty()) continue;
        const auto name = QFile::encodeName(url.toLocalFile());
        if (name.contains('\0')) continue;
        const std::filesystem::path path(name.constData());
        if (!path.is_absolute()) continue;
        std::error_code error;
        const auto status = std::filesystem::symlink_status(path, error);
        if (std::filesystem::is_regular_file(status)) result.files.push_back(path);
        else if (std::filesystem::is_directory(status)) result.has_directories = true;
    }
    return result;
}

} // namespace lanremote
