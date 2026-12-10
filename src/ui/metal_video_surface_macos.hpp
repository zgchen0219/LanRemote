#pragma once

#include "core/types.hpp"
#include <QRectF>
#include <memory>

class QWidget;

namespace lanremote {

enum class MetalDrawResult { Presented, Skipped, Failed };

class MetalVideoSurface {
public:
    explicit MetalVideoSurface(QWidget& host);
    ~MetalVideoSurface();
    bool isValid() const noexcept;
    MetalDrawResult draw(const RawVideoFrame& frame, const QRectF& videoRect);
    void hide();
    void raiseOverlay(QWidget& overlay);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote
