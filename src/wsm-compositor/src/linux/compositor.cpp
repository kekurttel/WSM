// RootlessCompositor on Linux: every Mac app window is a window of its own on the Wayland (or X11)
// desktop. The work is in Engine; this file is the public API on top of it.
//
// Frames go through shared memory. They come from VNC into this process's memory, so a DMA-BUF
// would need the same single copy into a mapped GPU buffer that wl_shm and MIT-SHM need, plus a GPU
// allocator per vendor: no copy saved, so it isn't used.
#include "engine.hpp"

#include <unistd.h>

#include <algorithm>
#include <chrono>

namespace wsm::compositor {

struct RootlessCompositor::Impl {
    host::Engine engine;
};

RootlessCompositor::RootlessCompositor() : impl_(std::make_unique<Impl>()) {}
RootlessCompositor::~RootlessCompositor() { stop(); }

bool RootlessCompositor::start(InputCallbacks callbacks, std::string& err) {
    return impl_->engine.start(std::move(callbacks), err);
}

void RootlessCompositor::stop() { impl_->engine.stop(); }

bool RootlessCompositor::is_running() const noexcept { return impl_->engine.running(); }

std::string RootlessCompositor::gpu_adapter_name() const { return impl_->engine.adapter_name(); }

void RootlessCompositor::set_ui_scale(float scale) { impl_->engine.set_ui_scale(scale); }
float RootlessCompositor::ui_scale() const { return impl_->engine.ui_scale(); }

void RootlessCompositor::set_frame_density(float pixels_per_point) {
    if (pixels_per_point > 0.1f && pixels_per_point < 8.0f) impl_->engine.set_density(pixels_per_point);
}

bool RootlessCompositor::create_or_update_window(const proto::WindowDescriptor& desc, const std::string& title) {
    auto& engine = impl_->engine;
    return engine.post([&engine, desc, title] { engine.create_or_update(desc, title); });
}

bool RootlessCompositor::destroy_window(uint64_t window_id) {
    auto& engine = impl_->engine;
    return engine.post([&engine, window_id] { engine.remove(window_id); });
}

bool RootlessCompositor::present_bgra_frame(uint64_t window_id, uint32_t width, uint32_t height,
                                            uint32_t stride, const uint8_t* bgra_pixels,
                                            uint32_t dirty_x, uint32_t dirty_y,
                                            uint32_t dirty_w, uint32_t dirty_h) {
    if (!bgra_pixels || width == 0 || height == 0 || width > INT16_MAX || height > INT16_MAX) return false;
    const bool partial = dirty_w > 0 && dirty_h > 0 && dirty_x <= width && dirty_w <= width - dirty_x &&
                         dirty_y <= height && dirty_h <= height - dirty_y;
    const host::Rect dirty{static_cast<int>(dirty_x), static_cast<int>(dirty_y),
                           static_cast<int>(dirty_x + dirty_w), static_cast<int>(dirty_y + dirty_h)};
    return impl_->engine.present(window_id, static_cast<int>(width), static_cast<int>(height), stride, bgra_pixels,
                                 partial ? &dirty : nullptr);
}

std::vector<WindowSummary> RootlessCompositor::list_windows() const { return impl_->engine.list(); }

bool RootlessCompositor::set_window_identity(uint64_t window_id, const std::string& app_user_model_id,
                                             const std::string& icon_path, const std::string& /*relaunch_command*/,
                                             const std::string& /*display_name*/) {
    // What the taskbar shows for the window and starts from it is in the app's .desktop file, which
    // the app_id leads to: the relaunch properties have no place on the window itself.
    auto& engine = impl_->engine;
    if (!engine.exists(window_id)) return false;
    auto icons = icon_path.empty() ? std::vector<host::IconImage>{} : host::load_icon(icon_path);
    return engine.post([&engine, window_id, id = desktop_app_id(app_user_model_id), icons = std::move(icons)] {
        engine.set_identity(window_id, id, icons);
    });
}

bool RootlessCompositor::window_screen_rect(uint64_t window_id, int& left, int& top, int& right, int& bottom) const {
    host::PixelRect r;
    if (!impl_->engine.screen_rect(window_id, r)) return false;
    left = r.x; top = r.y; right = r.x + r.width; bottom = r.y + r.height;
    return true;
}

void RootlessCompositor::set_fullscreen(uint64_t window_id, bool on) {
    auto& engine = impl_->engine;
    engine.post([&engine, window_id, on] { engine.request_fullscreen(window_id, on); });
}

void RootlessCompositor::restack(std::vector<uint64_t> bottom_to_top, bool activate) {
    if (bottom_to_top.empty()) return;
    auto& engine = impl_->engine;
    engine.post([&engine, ids = std::move(bottom_to_top), activate] { engine.restack(ids, activate); });
}

RootlessCompositor::PerfMetrics RootlessCompositor::benchmark_present(uint32_t width, uint32_t height,
                                                                      uint32_t frame_count,
                                                                      bool dirty_rect_only) {
    PerfMetrics m{};
    if (!is_running() || frame_count == 0 || width == 0 || height == 0) return m;

    const uint64_t bench_wid = 88888;
    proto::WindowDescriptor desc{};
    desc.window_id = bench_wid;
    desc.pid = static_cast<uint32_t>(getpid());
    desc.bounds = {40, 40, static_cast<int32_t>(width), static_cast<int32_t>(height)};
    desc.visible = 1;
    create_or_update_window(desc, "WSM Frame Benchmark");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4u, 0xCC);
    std::vector<double> samples_us;
    samples_us.reserve(frame_count);

    // Warmup frame
    present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data());

    const auto t_start = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < frame_count; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = dirty_rect_only
            ? present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data(), 64, 64, 128, 64)
            : present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data());
        const auto t1 = std::chrono::steady_clock::now();
        if (ok) samples_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    const auto t_end = std::chrono::steady_clock::now();

    destroy_window(bench_wid);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (samples_us.empty()) return m;

    std::sort(samples_us.begin(), samples_us.end());
    double sum = 0.0;
    for (double v : samples_us) sum += v;
    const double total_sec = std::chrono::duration<double>(t_end - t_start).count();

    m.frames = samples_us.size();
    m.avg_us = sum / static_cast<double>(samples_us.size());
    m.p50_us = samples_us[samples_us.size() / 2];
    m.p99_us = samples_us[(samples_us.size() * 99) / 100];
    m.fps = total_sec > 0.0 ? static_cast<double>(m.frames) / total_sec : 0.0;
    return m;
}

} // namespace wsm::compositor
