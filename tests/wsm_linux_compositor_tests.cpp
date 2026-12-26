// RootlessCompositor against a real Wayland compositor (a headless weston of the test's own): what
// is on its screen is read back from a screenshot.
#include "wsm/compositor.hpp"
#include "wsm_nested_desktop.hpp"

#include <png.h>

#include <atomic>
#include <iostream>
#include <mutex>

#define CHECK(x) do { if (!(x)) { std::cerr << "Compositor test failed at " << __LINE__ << ": " #x "\n"; return 1; } } while (0)

namespace {
struct Box { int x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1, count = 0; int w() const { return x1 - x0 + 1; } int h() const { return y1 - y0 + 1; } };

// Where a colour is on weston's screen; count = its pixels.
Box find_colour(NestedDesktop& desktop, uint32_t rgb) {
    namespace fs = std::filesystem;
    const pid_t shot = desktop.spawn({"weston-screenshooter"});
    waitpid(shot, nullptr, 0);
    Box box;
    for (const auto& f : fs::directory_iterator(desktop.dir)) {
        if (f.path().extension() != ".png") continue;
        png_image image{};
        image.version = PNG_IMAGE_VERSION;
        if (png_image_begin_read_from_file(&image, f.path().c_str())) {
            image.format = PNG_FORMAT_BGRA;
            std::vector<uint32_t> px(static_cast<size_t>(image.width) * image.height);
            png_image_finish_read(&image, nullptr, px.data(), 0, nullptr);
            for (int y = 0; y < static_cast<int>(image.height); ++y)
                for (int x = 0; x < static_cast<int>(image.width); ++x)
                    if ((px[static_cast<size_t>(y) * image.width + x] & 0xffffff) == rgb) {
                        box.x0 = std::min(box.x0, x); box.x1 = std::max(box.x1, x);
                        box.y0 = std::min(box.y0, y); box.y1 = std::max(box.y1, y);
                        ++box.count;
                    }
        }
        fs::remove(f.path());
    }
    return box;
}
} // namespace

int main() {
    using namespace wsm;
    using namespace wsm::compositor;
    CHECK(desktop_app_id("WSM.App.com.apple.Notes") == "WSM.App.com.apple.Notes" && desktop_app_id("a b/c") == "a-b-c");

    NestedDesktop desktop;
    if (!desktop.start()) { std::cout << "SKIP: no weston here\n"; return 77; }
    RootlessCompositor c;
    std::string error;
    {   // No desktop: a clear error, no crash.
        unsetenv("WAYLAND_DISPLAY");
        CHECK(!c.start({}, error) && !error.empty() && !c.is_running());
        setenv("WAYLAND_DISPLAY", "wsm-test", 1);
    }
    std::atomic<int> action{0};
    InputCallbacks cb;
    cb.on_window_action = [&](const proto::WindowActionEvent& e) { action = static_cast<int>(e.action); c.list_windows(); };
    CHECK(c.start(cb, error));
    CHECK(!c.gpu_adapter_name().empty());

    auto until = [](auto done) { return NestedDesktop::until(done); };
    auto create = [&](uint64_t id, uint32_t style, proto::WindowRect bounds) {
        proto::WindowDescriptor d{};
        d.window_id = id; d.pid = 5; d.style_flags = style; d.bounds = bounds; d.visible = 1;
        return c.create_or_update_window(d, "window " + std::to_string(id));
    };
    auto fill = [&](uint64_t id, int w, int h, uint32_t bgra) {
        std::vector<uint32_t> px(static_cast<size_t>(w) * h, bgra);
        return c.present_bgra_frame(id, w, h, w * 4, reinterpret_cast<uint8_t*>(px.data()));
    };
    auto size_is = [&](uint64_t id, int w, int h) {
        int l = 0, t = 0, r = 0, b = 0;
        return c.window_screen_rect(id, l, t, r, b) && r - l == w && b - t == h;
    };
    auto shows = [&](uint32_t rgb, int w, int h, int count) {
        return NestedDesktop::until([&] { const Box b = find_colour(desktop, rgb); return b.count == count && (!count || (b.w() == w && b.h() == h)); }, 3000);
    };
    constexpr uint32_t kApp = 0xffb45a1e, kMenu = 0xff20c041, kDirty = 0xff1e5ab4;

    // A window and its frame, pixel for pixel.
    CHECK(create(1, 1u << 3, {100, 100, 401, 301}));
    CHECK(until([&] { return c.set_window_identity(1, "WSM.App.test", ""); }));
    CHECK(fill(1, 401, 301, kApp));
    CHECK(until([&] { return size_is(1, 401, 301); }));
    CHECK(shows(kApp & 0xffffff, 401, 301, 401 * 301));
    // A partial update.
    {
        std::vector<uint32_t> px(401 * 301, kApp);
        for (int y = 20; y < 50; ++y) std::fill_n(&px[static_cast<size_t>(y) * 401 + 10], 50, kDirty);
        CHECK(c.present_bgra_frame(1, 401, 301, 401 * 4, reinterpret_cast<uint8_t*>(px.data()), 10, 20, 50, 30));
        CHECK(shows(kDirty & 0xffffff, 50, 30, 50 * 30));
        CHECK(fill(1, 401, 301, kApp));
    }
    // A menu sits where the runtime has it relative to its app's window, also outside of it.
    CHECK(create(2, (1u << 3) | (1u << 6), {60, 150, 180, 120}));
    CHECK(until([&] { return fill(2, 180, 120, kMenu); }));
    CHECK(shows(kMenu & 0xffffff, 180, 120, 180 * 120));
    CHECK(create(2, (1u << 3) | (1u << 6), {300, 180, 180, 120}));
    CHECK(shows(kMenu & 0xffffff, 180, 120, 180 * 120));
    NestedDesktop::sleep_ms(100);
    const Box app = find_colour(desktop, kApp & 0xffffff), menu = find_colour(desktop, kMenu & 0xffffff);
    CHECK(menu.x0 - app.x0 == 200 && menu.y0 - app.y0 == 80);
    CHECK(c.destroy_window(2));
    CHECK(shows(kMenu & 0xffffff, 0, 0, 0));
    // The runtime resizes the window.
    CHECK(create(1, 1u << 3, {100, 100, 500, 350}));
    CHECK(fill(1, 500, 350, kApp));
    CHECK(until([&] { return size_is(1, 500, 350); }));
    // weston put it at a random place: the part it gained may lie past the screen's edge.
    CHECK(until([&] {
        const Box b = find_colour(desktop, kApp & 0xffffff);
        return b.count == b.w() * b.h() && (b.w() == 500 || b.x1 == 1279) && (b.h() == 350 || b.y1 == 799) && b.w() >= 401 && b.h() >= 301;
    }));
    // Fullscreen and back: the frame is fitted, the size returns.
    c.set_fullscreen(1, true);
    CHECK(until([&] { return size_is(1, 1280, 800) && action == static_cast<int>(proto::WindowActionKind::Maximize); }));
    // This weston leaves a fullscreen window where it was, so part of it is off the screen's edge.
    Box full;
    CHECK(until([&] {
        full = find_colour(desktop, kApp & 0xffffff);
        return (full.h() >= 798 || full.y1 == 799) && (std::abs(full.w() - 500 * 800 / 350) <= 3 || full.x1 == 1279);
    }));
    CHECK(full.w() > 510 || full.h() > 360);
    c.set_fullscreen(1, false);
    CHECK(until([&] { return size_is(1, 500, 350) && action == static_cast<int>(proto::WindowActionKind::Restore); }));
    // Many windows, gone again.
    for (uint64_t id = 10; id < 40; ++id) CHECK(create(id, 1u << 3, {0, 0, 200, 100}));
    CHECK(until([&] { return c.list_windows().size() == 31; }));
    for (uint64_t id = 10; id < 40; ++id) CHECK(fill(id, 200, 100, kMenu) && c.destroy_window(id));
    CHECK(c.destroy_window(1));
    CHECK(until([&] { return c.list_windows().empty(); }));
    CHECK(shows(kApp & 0xffffff, 0, 0, 0));
    const auto perf = c.benchmark_present(640, 480, 60, false);
    CHECK(perf.frames == 60 && perf.avg_us > 0);
    // Stop and start; then the desktop dies under it.
    c.stop();
    CHECK(!c.is_running() && !create(1, 0, {0, 0, 10, 10}));
    CHECK(c.start(cb, error));
    CHECK(create(1, 1u << 7, {0, 0, 640, 400}));
    CHECK(until([&] { return fill(1, 1280, 800, kApp) && size_is(1, 640, 400); }));
    NestedDesktop::end(desktop.weston);
    CHECK(until([&] { return !c.is_running(); }));
    CHECK(!fill(1, 1280, 800, kApp) && c.list_windows().empty());
    CHECK(!c.start(cb, error));
    c.stop();
    std::cout << "PASS: Wayland windows, frames, menus, resize, fullscreen, restart, lost desktop\n";
}
