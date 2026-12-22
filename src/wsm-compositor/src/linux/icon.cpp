#include "icon.hpp"

#include <png.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace wsm::compositor::host {

namespace {

constexpr int kMaxIconSide = 1024;
constexpr size_t kMaxIconFile = 16u << 20;

bool decode_png(const uint8_t* data, size_t size, IconImage& out) {
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, data, size)) return false;
    if (image.width == 0 || image.height == 0 || image.width > kMaxIconSide || image.height > kMaxIconSide) {
        png_image_free(&image);
        return false;
    }
    image.format = PNG_FORMAT_BGRA;   // 0xAARRGGBB on a little-endian machine
    const int w = static_cast<int>(image.width), h = static_cast<int>(image.height);
    std::vector<uint32_t> pixels(static_cast<size_t>(w) * h);
    if (!png_image_finish_read(&image, nullptr, pixels.data(), 0, nullptr)) {
        png_image_free(&image);
        return false;
    }
    // Icons have to be square: centre one that isn't.
    out.size = std::max(w, h);
    out.argb.assign(static_cast<size_t>(out.size) * out.size, 0);
    const int left = (out.size - w) / 2, top = (out.size - h) / 2;
    for (int y = 0; y < h; ++y)
        std::copy_n(&pixels[static_cast<size_t>(y) * w], w, &out.argb[static_cast<size_t>(y + top) * out.size + left]);
    return true;
}

uint32_t le(const std::vector<uint8_t>& d, size_t at, int bytes) {
    uint32_t v = 0;
    for (int i = 0; i < bytes; ++i) v |= static_cast<uint32_t>(d[at + i]) << (8 * i);
    return v;
}

} // namespace

std::vector<IconImage> load_icon(const std::string& path) {
    std::vector<IconImage> images;
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size < 8 || size > kMaxIconFile) return images;
    std::vector<uint8_t> data(size);
    std::ifstream f(path, std::ios::binary);
    if (!f.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()))) return images;
    IconImage image;
    if (png_sig_cmp(data.data(), 0, 8) == 0) {
        if (decode_png(data.data(), data.size(), image)) images.push_back(std::move(image));
        return images;
    }
    if (le(data, 0, 4) != 0x00010000) return images;   // ICONDIR: reserved 0, type 1
    const uint32_t count = le(data, 4, 2);
    for (uint32_t i = 0; i < count && i < 32; ++i) {
        const size_t entry = 6 + static_cast<size_t>(i) * 16;
        if (entry + 16 > data.size()) break;
        const size_t bytes = le(data, entry + 8, 4), offset = le(data, entry + 12, 4);
        if (offset > data.size() || bytes > data.size() - offset || bytes < 8) continue;
        if (png_sig_cmp(&data[offset], 0, 8) != 0) continue;
        if (decode_png(&data[offset], bytes, image)) images.push_back(std::move(image));
    }
    return images;
}

} // namespace wsm::compositor::host
