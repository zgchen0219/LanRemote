#pragma once

#include "platform/factory.hpp"

#include <X11/Xlib.h>

namespace lanremote::x11 {

struct DisplayCloser {
    void operator()(Display* value) const { XCloseDisplay(value); }
};
using DisplayHandle = std::unique_ptr<Display, DisplayCloser>;

struct DisplayTarget {
    DisplayInfo info;
    int x{};
    int y{};
};

void initialize();
DisplayHandle openDisplay();
bool hasXTest(Display* display);
std::vector<DisplayTarget> displayTargets(Display* display);

} // namespace lanremote::x11
