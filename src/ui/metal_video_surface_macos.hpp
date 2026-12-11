#pragma once

#include "core/types.hpp"
#include <QRectF>
#include <functional>
#include <memory>

class QWidget;

namespace lanremote {

enum class MetalDrawResult { Submitted, Skipped, Failed };

class MetalVideoSurface {
public:
    MetalVideoSurface(QWidget& host, std::function<void()> onFailure);
    ~MetalVideoSurface();
    bool isValid() const noexcept;
    bool usesHardwareVSync() const noexcept;
    MetalDrawResult submit(const RawVideoFrame& frame, const QRectF& videoRect);
    void updateDisplayScreen();
    void hide();
    void raiseOverlay(QWidget& overlay);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace lanremote
