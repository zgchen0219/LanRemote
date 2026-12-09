#pragma once

#include "core/drag_drop_controller.hpp"

#include <QString>

class QWidget;

namespace lanremote {

struct OutboundDragHooks {
    std::function<bool(ReversePullCallback)> pull;
    std::function<ReversePullResult(bool save)> finish;
    std::function<void()> cancel;
    std::function<void(const QString&)> status;
    std::function<void()> ended;
};

void startOutboundDrag(QWidget& window, const DragReverseOffer& offer, OutboundDragHooks hooks);
void startStagedOutboundDrag(QWidget& window, OutboundDragHooks hooks, bool enableNativeDrag);

} // namespace lanremote
