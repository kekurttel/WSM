#pragma once
// The monitors of this desktop session, for the UI scale and the Mac screen size WSM suggests.
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::platform {

enum class DisplayServer { None, Wayland, X11 };
// WSM_DISPLAY_BACKEND=wayland|x11 chooses; otherwise Wayland where it is, else X11.
DisplayServer display_server();

struct Monitor {
    std::string name;
    int x = 0, y = 0;               // logical, in the desktop's layout
    int width = 0, height = 0;      // physical pixels
    double scale = 1.0;             // fractional scales included
    int refresh_mhz = 0;
    bool primary = false;
};
std::vector<Monitor> monitors();    // empty without a desktop session

} // namespace wsm::platform
