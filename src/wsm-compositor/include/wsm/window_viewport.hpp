#pragma once
#include "wsm/platform/keys.hpp"

#include <algorithm>
#include <cmath>

namespace wsm::compositor {
struct WindowViewport { float x = 0, y = 0, width = 0, height = 0; };
inline WindowViewport window_viewport(int client_w, int client_h, int source_w, int source_h, bool fullscreen) {
    if (client_w <= 0 || client_h <= 0 || source_w <= 0 || source_h <= 0) return {};
    if (!fullscreen) return {0, 0, static_cast<float>(client_w), static_cast<float>(client_h)};
    const float scale = std::min(static_cast<float>(client_w) / source_w, static_cast<float>(client_h) / source_h);
    const float w = source_w * scale, h = source_h * scale;
    return {(client_w - w) / 2, (client_h - h) / 2, w, h};
}
inline bool viewport_point(WindowViewport view, int source_w, int source_h, int& x, int& y) {
    if (view.width <= 0 || view.height <= 0 || source_w <= 0 || source_h <= 0) return false;
    const bool inside = x >= view.x && y >= view.y && x < view.x + view.width && y < view.y + view.height;
    x = std::clamp(static_cast<int>(std::floor((x - view.x) * source_w / view.width)), 0, source_w - 1);
    y = std::clamp(static_cast<int>(std::floor((y - view.y) * source_h / view.height)), 0, source_h - 1);
    return inside;
}

// What decides where a window's frame is drawn and what a pointer position means in it. Shared
// by the hosts, so a frame and a click land in the same place on both.
struct FrameLayout {
    int bounds_w = 0, bounds_h = 0;      // the window in runtime points
    int surface_w = 0, surface_h = 0;    // the frame in pixels; 0 before the first one
    bool fullscreen = false;
    bool scaled = false;                 // desktop mode: the whole runtime screen, fitted
    bool anchor_right = false, anchor_bottom = false;
    float ui_scale = 1.0f;               // runtime points -> host pixels
    float density = 1.0f;                // frame pixels per runtime point
};

inline WindowViewport frame_viewport(const FrameLayout& f, int client_w, int client_h) {
    const int sw = f.surface_w ? f.surface_w : f.bounds_w;
    const int sh = f.surface_h ? f.surface_h : f.bounds_h;
    // Desktop mode: the runtime's whole screen, scaled to fit the window and centred.
    if (f.scaled) return window_viewport(client_w, client_h, sw, sh, true);
    if (f.fullscreen || f.bounds_w <= 0 || f.bounds_h <= 0)
        return window_viewport(client_w, client_h, sw, sh, f.fullscreen);
    const float k = f.ui_scale;
    const float d = std::max(0.25f, f.density);
    // The frame at its true size (pixels / density x UI scale), top-left aligned; parts of
    // the window outside the runtime's screen stay empty instead of stretching the rest.
    WindowViewport v{0, 0, f.bounds_w * k, f.bounds_h * k};
    if (f.surface_w && f.surface_h) {
        v.width = std::min(v.width, f.surface_w / d * k);
        v.height = std::min(v.height, f.surface_h / d * k);
    }
    if (f.anchor_right) v.x = std::max(0.0f, client_w - v.width);
    if (f.anchor_bottom) v.y = std::max(0.0f, client_h - v.height);
    return v;
}

// Client-area pixels -> window-local runtime points; false outside the drawn frame.
inline bool frame_point(const FrameLayout& f, int client_w, int client_h, int& x, int& y) {
    const auto view = frame_viewport(f, client_w, client_h);
    // Window-local runtime points: the view covers the drawn part of the window.
    int src_w = f.bounds_w, src_h = f.bounds_h;
    if (!f.fullscreen && !f.scaled) {
        src_w = std::max(1, static_cast<int>(std::lround(view.width / f.ui_scale)));
        src_h = std::max(1, static_cast<int>(std::lround(view.height / f.ui_scale)));
    }
    if (f.scaled && f.surface_w && f.surface_h) {
        // Desktop mode: the frame is the whole runtime screen; points = pixels / density.
        const float d = std::max(0.25f, f.density);
        src_w = std::max(1, static_cast<int>(std::lround(f.surface_w / d)));
        src_h = std::max(1, static_cast<int>(std::lround(f.surface_h / d)));
    }
    return viewport_point(view, src_w, src_h, x, y);
}

// The resize band of a window that draws its own frame: a wsm::hit edge code, or 0.
inline int resize_band_hit(int x, int y, int client_w, int client_h, float scale) {
    const int band = std::max(5, static_cast<int>(std::lround(4 * scale)));
    const int corner = std::max(12, static_cast<int>(std::lround(12 * scale)));
    const int dx_l = x, dx_r = client_w - 1 - x;
    const int dy_t = y, dy_b = client_h - 1 - y;
    const bool tl = dx_l < corner && dy_t < corner && (dx_l + dy_t) < corner + band;
    const bool tr = dx_r < corner && dy_t < corner && (dx_r + dy_t) < corner + band;
    const bool bl = dx_l < corner && dy_b < corner && (dx_l + dy_b) < corner + band;
    const bool br = dx_r < corner && dy_b < corner && (dx_r + dy_b) < corner + band;
    if (tl) return hit::TopLeft;
    if (tr) return hit::TopRight;
    if (bl) return hit::BottomLeft;
    if (br) return hit::BottomRight;
    if (dy_t < band) return hit::Top;
    if (dy_b < band) return hit::Bottom;
    if (dx_l < band) return hit::Left;
    if (dx_r < band) return hit::Right;
    return 0;
}
}
