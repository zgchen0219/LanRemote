#pragma once

#include "core/types.hpp"
#include <QRectF>
#include <QPointF>
#include <QString>
#include <cstdint>
#include <optional>
#include <functional>
#include <memory>

class QWidget;

namespace lanremote {

enum class MetalDrawResult { Submitted, Skipped, Failed };

struct MetalDropOverlay {
    QString label;
    std::optional<QPointF> normPoint;
    std::optional<QRectF> normBounds;
    std::uint32_t argb{0xFF4BB0FFu};
    double opacity{1.0};
    bool operator==(const MetalDropOverlay&) const = default;
};

class MetalVideoSurface {
public:
    MetalVideoSurface(QWidget& host, std::function<void()> onFailure);
    ~MetalVideoSurface();
    bool isValid() const noexcept;
    bool usesHardwareVSync() const noexcept;
    MetalDrawResult submit(const RawVideoFrame& frame, const QRectF& videoRect);
    void updateDisplayScreen();
    void hide();
    void setDropOverlay(const MetalDropOverlay& overlay, const QRectF& videoRect);
    void clearDropOverlay();
    void raiseOverlay(QWidget& overlay);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace lanremote
