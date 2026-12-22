#pragma once
// App icons for the desktop's task switcher and window lists.
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::compositor::host {

struct IconImage {
    int size = 0;                  // square
    std::vector<uint32_t> argb;    // 0xAARRGGBB, not premultiplied
};
// A .png, or a .ico whose images are PNGs (what WSM writes); empty when it can't be read.
std::vector<IconImage> load_icon(const std::string& path);

} // namespace wsm::compositor::host
