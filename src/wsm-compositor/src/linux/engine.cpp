#include "engine.hpp"
#include "wsm/platform/display.hpp"
#include "wsm/platform/keys.hpp"
#include "wsm/platform/system.hpp"

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace wsm::compositor::host {

namespace {

// Leaving one WSM window for another takes two events (out, in). Only when the second one stays
// away has the focus really gone to another program.
constexpr int64_t kFocusGraceMs = 30;
constexpr int64_t kShowWaitMs = 200;
constexpr int64_t kDoubleClickMs = 500;   // Windows' default
// How long the desktop's own size stands before an unchanged runtime window (one that can't take
// that size) sets it back.
constexpr int64_t kHostSizeMs = 1500;

std::string first_line_value(const std::string& text, const std::string& key) {
    const size_t at = text.find(key);
    if (at == std::string::npos) return {};
    size_t from = text.find_first_not_of(" \t", at + key.size());
    size_t to = text.find('\n', at);
    if (from == std::string::npos || (to != std::string::npos && from >= to)) return {};
    return text.substr(from, to == std::string::npos ? std::string::npos : to - from);
}

// "0x10de" "0x2489" -> the names in the PCI ID list, as lspci shows them.
std::string pci_name(std::string vendor, std::string device) {
    auto digits = [](std::string s) { return s.rfind("0x", 0) == 0 ? s.substr(2) : s; };
    vendor = digits(vendor); device = digits(device);
    std::string line, vendor_name;
    for (const char* path : {"/usr/share/hwdata/pci.ids", "/usr/share/misc/pci.ids"}) {
        std::ifstream f(path);
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == '#') continue;
            if (line[0] != '\t') {
                if (!vendor_name.empty()) return vendor_name;   // past the vendor: device not listed
                if (line.rfind(vendor + "  ", 0) == 0) vendor_name = line.substr(vendor.size() + 2);
            } else if (!vendor_name.empty() && line.size() > 1 && line[1] != '\t' &&
                       line.compare(1, device.size() + 2, device + "  ") == 0) {
                return vendor_name + " " + line.substr(device.size() + 3);
            }
        }
        if (!vendor_name.empty()) return vendor_name;
    }
    return {};
}

// The GPU that drives the desktop. Frames reach it through the display server, so this is for the
// status page only.
std::string gpu_name() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path best;
    for (const auto& entry : fs::directory_iterator("/sys/class/drm", ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) continue;
        const fs::path device = entry.path() / "device";
        if (!fs::exists(device / "vendor", ec)) continue;
        const bool boot = platform::read_text((device / "boot_vga").string()).rfind("1", 0) == 0;
        if (best.empty() || boot) best = device;
        if (boot) break;
    }
    if (best.empty()) return "software";
    const std::string slot = fs::canonical(best, ec).filename().string();
    const std::string model = first_line_value(
        platform::read_text("/proc/driver/nvidia/gpus/" + slot + "/information"), "Model:");
    if (!model.empty()) return model;
    auto id = [&](const char* file) {
        std::string s = platform::read_text((best / file).string());
        while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
        return s;
    };
    const std::string name = pci_name(id("vendor"), id("device"));
    return name.empty() ? "GPU " + id("vendor") + ":" + id("device") : name;
}

int px(float v) { return static_cast<int>(std::lround(v)); }

} // namespace

int64_t now_ms() { return static_cast<int64_t>(platform::tick_ms()); }

// ---------------------------------------------------------------- any thread

Engine::~Engine() {
    stop();
    if (thread_.joinable()) {
        // stop() came from one of our own callbacks: that thread can't wait for itself.
        if (thread_.get_id() == std::this_thread::get_id()) thread_.detach();
        else thread_.join();
    }
    if (wake_fd_ >= 0) close(wake_fd_);
}

bool Engine::start(InputCallbacks callbacks, std::string& err) {
    std::lock_guard<std::mutex> lock(start_stop_mu_);
    if (running_.load()) return true;
    if (thread_.joinable()) thread_.join();   // the last run ended by itself (connection lost)
    if (wake_fd_ < 0) wake_fd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wake_fd_ < 0) { err = "eventfd failed"; return false; }

    const auto server = platform::display_server();
    if (server == platform::DisplayServer::None) {
        err = "No desktop session: neither a Wayland compositor nor an X server was found "
              "(WAYLAND_DISPLAY and DISPLAY are not set)";
        return false;
    }
    std::unique_ptr<Backend> backend;
    std::string why;
    if (server == platform::DisplayServer::Wayland) {
        backend = make_wayland_backend(*this);
        if (!backend->connect(why)) {
            backend.reset();
            err = why;
            // XWayland still shows the windows where the compositor lacks something WSM needs.
            if (!platform::env("WSM_DISPLAY_BACKEND").empty() || platform::env("DISPLAY").empty()) return false;
        }
    }
    if (!backend) {
        backend = make_x11_backend(*this);
        if (!backend->connect(why)) {
            err = err.empty() ? why : err + "; " + why;
            return false;
        }
    }
    err.clear();
    backend_ = std::move(backend);
    adapter_ = gpu_name() + " (" + backend_->describe() + ")";
    callbacks_ = std::move(callbacks);
    drawn_scale_.store(ui_scale_.load());
    quit_.store(false);
    {
        std::lock_guard<std::mutex> commands(commands_mu_);
        commands_.clear();
        accepting_ = true;
    }
    running_.store(true);
    thread_ = std::thread([this] { loop(); });
    return true;
}

void Engine::stop() {
    if (loop_thread_.load() == std::this_thread::get_id()) {   // from a callback
        quit_.store(true);
        return;
    }
    std::lock_guard<std::mutex> lock(start_stop_mu_);
    if (!thread_.joinable()) return;
    quit_.store(true);
    wake();
    thread_.join();
}

std::string Engine::adapter_name() const { return adapter_; }

void Engine::wake() {
    const uint64_t one = 1;
    [[maybe_unused]] const ssize_t n = write(wake_fd_, &one, sizeof(one));   // full = a wake-up is due anyway
}

bool Engine::post(std::function<void()> command) {
    {
        std::lock_guard<std::mutex> lock(commands_mu_);
        if (!accepting_) return false;
        commands_.push_back(std::move(command));
    }
    wake();
    return true;
}

bool Engine::present(uint64_t id, int width, int height, size_t stride, const uint8_t* bgra, const Rect* dirty) {
    if (!running_.load()) return false;
    std::shared_ptr<FrameQueue> frames;
    {
        std::lock_guard<std::mutex> lock(published_mu_);
        auto it = published_.find(id);
        if (it == published_.end()) return false;
        frames = it->second.frames;
    }
    if (!frames->push(width, height, stride, bgra, dirty)) return false;
    if (!frames->needs_wake()) return true;
    return post([this, id] {
        Window* w = find(id);
        if (!w) return;
        if (w->native) backend_->present(*w);
        else backend_->sync(*w);
    });
}

bool Engine::exists(uint64_t id) const {
    std::lock_guard<std::mutex> lock(published_mu_);
    return published_.count(id) != 0;
}

std::vector<WindowSummary> Engine::list() const {
    std::lock_guard<std::mutex> lock(published_mu_);
    std::vector<WindowSummary> out;
    out.reserve(published_.size());
    for (const auto& [id, p] : published_) {
        out.push_back(p.summary);
        out.back().frames_presented = p.frames->pushed();
    }
    return out;
}

bool Engine::screen_rect(uint64_t id, PixelRect& out) const {
    std::lock_guard<std::mutex> lock(published_mu_);
    auto it = published_.find(id);
    if (it == published_.end() || !it->second.on_desktop) return false;
    out = it->second.rect;
    return true;
}

void Engine::set_ui_scale(float scale) {
    const float k = std::clamp(scale, 1.0f, 3.0f);
    if (ui_scale_.exchange(k) == k) return;
    if (!post([this] { rescale(); })) drawn_scale_.store(k);   // before start(): no windows yet
}

// ---------------------------------------------------------------- the event loop

void Engine::loop() {
    loop_thread_.store(std::this_thread::get_id());
    std::vector<pollfd> fds;
    while (!quit_.load()) {
        run_commands();
        if (quit_.load()) break;
        int timeout_ms = -1;
        run_timers(timeout_ms);
        fds.assign(1, pollfd{wake_fd_, POLLIN, 0});
        if (!backend_->before_poll(fds, timeout_ms)) break;
        if (poll(fds.data(), fds.size(), timeout_ms) < 0)
            for (auto& f : fds) f.revents = 0;   // a signal
        if (fds[0].revents) {
            uint64_t n = 0;
            [[maybe_unused]] const ssize_t got = read(wake_fd_, &n, sizeof(n));
        }
        if (!backend_->after_poll(fds)) break;
    }

    // Stopped, or the desktop went away: that takes the windows with it.
    const uint64_t had_focus = focused_ ? focused_ : lost_focus_;
    if (!quit_.load() && had_focus && callbacks_.on_focus_lost) callbacks_.on_focus_lost(had_focus);
    for (auto& [id, w] : windows_) if (w->menu) backend_->destroy(*w);   // popups before their parents
    for (auto& [id, w] : windows_) if (!w->menu) backend_->destroy(*w);
    {   // After destroy(), as in remove().
        std::lock_guard<std::mutex> lock(published_mu_);
        published_.clear();
    }
    for (auto& [id, w] : windows_) w->frames->close();
    windows_.clear();
    backend_.reset();
    {
        std::vector<std::function<void()>> dropped;
        std::lock_guard<std::mutex> lock(commands_mu_);
        accepting_ = false;
        dropped.swap(commands_);
    }
    focused_ = last_focused_ = lost_focus_ = button_window_ = caption_window_ = 0;
    buttons_ = swallowed_ = 0;
    caption_pressed_ = false;
    keys_.clear();
    swallowed_keys_.clear();
    last_click_ = {};
    loop_thread_.store(std::thread::id{});
    running_.store(false);
}

void Engine::run_commands() {
    std::vector<std::function<void()>> batch;
    {
        std::lock_guard<std::mutex> lock(commands_mu_);
        batch.swap(commands_);
    }
    for (auto& command : batch) {
        if (quit_.load()) return;
        command();
    }
}

void Engine::run_timers(int& timeout_ms) {
    const int64_t now = now_ms();
    auto wait = [&](int64_t left) { timeout_ms = timeout_ms < 0 ? static_cast<int>(left) : std::min(timeout_ms, static_cast<int>(left)); };
    for (auto& [id, w] : windows_) {
        if (w->native || !w->show_by_ms) continue;
        if (w->show_by_ms > now) { wait(w->show_by_ms - now); continue; }
        w->show_by_ms = 0;
        backend_->sync(*w);
    }
    if (!lost_focus_) return;
    if (const int64_t left = lost_focus_ms_ + kFocusGraceMs - now; left > 0) { wait(left); return; }
    const uint64_t id = lost_focus_;
    lost_focus_ = 0;
    keys_.clear();
    swallowed_keys_.clear();
    if (callbacks_.on_focus_lost) callbacks_.on_focus_lost(id);
}

// ---------------------------------------------------------------- windows

Window* Engine::find(uint64_t id) {
    auto it = windows_.find(id);
    return it == windows_.end() ? nullptr : it->second.get();
}

void Engine::publish(Window& w) {
    std::lock_guard<std::mutex> lock(published_mu_);
    auto& p = published_[w.id];
    p.summary.window_id = w.id;
    p.summary.pid = w.pid;
    p.summary.title = w.title;
    p.summary.x = w.bounds.x;
    p.summary.y = w.bounds.y;
    p.summary.width = w.bounds.width;
    p.summary.height = w.bounds.height;
    p.summary.visible = w.visible;
    p.summary.focused = w.focused;
    p.rect = {w.x, w.y, w.client_w, w.client_h};
    p.on_desktop = w.client_w > 0 && !w.minimized;
    p.frames = w.frames;
}

FrameLayout Engine::layout_of(const Window& w) const {
    FrameLayout f;
    f.bounds_w = w.bounds.width; f.bounds_h = w.bounds.height;
    f.surface_w = w.surface_w; f.surface_h = w.surface_h;
    f.fullscreen = w.fullscreen; f.scaled = w.scaled;
    f.anchor_right = w.anchor_right; f.anchor_bottom = w.anchor_bottom;
    f.ui_scale = w.scale; f.density = density_.load();
    return f;
}

WindowViewport Engine::view(const Window& w) const {
    auto v = frame_viewport(layout_of(w), w.client_w, w.client_h);
    // A fitted frame within a pixel or two of its own size: show it as it is. Under a fractional
    // scale a fullscreen window can be a pixel larger than the monitor, and stretching a frame of
    // the monitor's size by that pixel would blur all of it.
    if ((w.fullscreen || w.scaled) && w.surface_w && std::fabs(v.width - w.surface_w) <= 2.0f &&
        std::fabs(v.height - w.surface_h) <= 2.0f) {
        v.width = static_cast<float>(w.surface_w);
        v.height = static_cast<float>(w.surface_h);
        v.x = std::max(0.0f, std::floor((w.client_w - v.width) / 2));
        v.y = std::max(0.0f, std::floor((w.client_h - v.height) / 2));
    }
    return v;
}

bool Engine::point(const Window& w, int& x, int& y) const {
    return frame_point(layout_of(w), w.client_w, w.client_h, x, y);
}

Window* Engine::menu_parent(Window& w) {
    if (Window* now = find(w.attached_to)) return now;
    Window* best = nullptr;
    int best_rank = 0;
    for (auto& [id, p] : windows_) {
        if (p->menu || !p->visible) continue;
        int rank = 0;
        if (w.parent_id && id == w.parent_id) rank = 100;
        else if (p->pid == w.pid) rank = p->fullscreen ? 40 : 20;
        if (id == focused_) rank += 5;
        else if (id == last_focused_) rank += 4;
        if (rank && p->client_w > 0) rank += 2;
        if (rank && rank >= best_rank) { best = p.get(); best_rank = rank; }
    }
    return best;
}

bool Engine::follows_runtime(const Window& w) const {
    if (w.client_w <= 0) return true;   // not shown yet
    // Desktop mode: the user sizes and places that window; the runtime never moves it.
    return !w.in_move && !w.sizing_edge && !w.fullscreen && !w.scaled && !w.constrained && !w.host_sized_ms;
}

bool Engine::may_show(Window& w) {
    if (!w.visible) return false;
    if (w.menu || (!w.app_id.empty() && w.frames->pushed() > 0)) return true;
    if (w.show_by_ms) return false;
    if (w.waited) return true;
    w.waited = true;
    w.show_by_ms = now_ms() + kShowWaitMs;
    return false;
}

PixelRect Engine::wanted_rect(Window& w) {
    const float k = drawn_scale_.load();
    w.scale = k;
    PixelRect r{px(w.bounds.x * k), px(w.bounds.y * k), px(w.bounds.width * k), px(w.bounds.height * k)};
    if (w.menu) {
        const Window* p = menu_parent(w);
        if (p && p->fullscreen && p->client_w > 0 && p->bounds.width > 0) {
            // Over a fullscreen window menus follow its scale and centring.
            const auto v = view(*p);
            const float s = v.width / static_cast<float>(p->bounds.width);
            r = {p->x + px(v.x + (w.bounds.x - p->bounds.x) * s), p->y + px(v.y + (w.bounds.y - p->bounds.y) * s),
                 px(w.bounds.width * s), px(w.bounds.height * s)};
            w.scale = s;
        }
    }
    if (r.width <= 0) r.width = 800;
    if (r.height <= 0) r.height = 600;
    return r;
}

void Engine::create_or_update(const proto::WindowDescriptor& desc, const std::string& title) {
    Window* w = find(desc.window_id);
    if (!w) {
        auto fresh = std::make_unique<Window>();
        w = fresh.get();
        w->id = desc.window_id;
        w->parent_id = desc.parent_window_id;
        w->pid = desc.pid;
        w->title = title;
        w->bounds = desc.bounds;
        w->visible = desc.visible != 0;
        // Popup = the guest draws its own window chrome (macOS title bar, traffic lights).
        // Menu = transient, never takes focus.
        w->popup = (desc.style_flags & (1u << 3)) != 0;
        w->modal = (desc.style_flags & (1u << 4)) != 0;
        w->menu = (desc.style_flags & (1u << 6)) != 0;
        w->scaled = (desc.style_flags & (1u << 7)) != 0;
        windows_[w->id] = std::move(fresh);
        publish(*w);
        backend_->sync(*w);
        return;
    }
    if (w->title != title) {
        w->title = title;
        backend_->set_title(*w);
    }
    const bool same_size = w->bounds.width == desc.bounds.width && w->bounds.height == desc.bounds.height;
    const bool same_place = w->bounds.x == desc.bounds.x && w->bounds.y == desc.bounds.y;
    const bool same_shown = w->visible == (desc.visible != 0);
    w->bounds = desc.bounds;
    w->visible = desc.visible != 0;
    if (w->host_sized_ms && (!same_size || now_ms() - w->host_sized_ms > kHostSizeMs)) w->host_sized_ms = 0;
    if (!w->in_move) { w->anchor_right = false; w->anchor_bottom = false; }   // an edge drag has settled
    backend_->sync(*w);
    publish(*w);
    if (!w->menu && !(same_size && same_place && same_shown)) sync_menus();   // they are placed by it
}

void Engine::release_menus_of(uint64_t id) {
    for (auto& [other, m] : windows_) {
        if (!m->menu || m->attached_to != id) continue;
        backend_->destroy(*m);
        m->attached_to = 0;
        publish(*m);
    }
}

void Engine::sync_menus() {
    for (auto& [id, m] : windows_) {
        if (!m->menu) continue;
        backend_->sync(*m);
        publish(*m);
    }
}

void Engine::shown(Window& w) {
    publish(w);
    if (!w.menu) sync_menus();
}

void Engine::remove(uint64_t id) {
    Window* w = find(id);
    if (!w) return;
    // A menu that closes under a held button takes the release with it: tell the runtime now,
    // through the window behind, or macOS would keep the button down.
    if (buttons_ && button_window_ == id) {
        Window* p = w->menu ? menu_parent(*w) : nullptr;
        if (p) {
            button_x_ += w->bounds.x - p->bounds.x;
            button_y_ += w->bounds.y - p->bounds.y;
            button_window_ = p->id;
        }
        release_buttons();
    }
    if (caption_window_ == id) { caption_pressed_ = false; caption_window_ = 0; }
    const bool menu = w->menu;
    release_menus_of(id);
    backend_->destroy(*w);
    {   // After destroy(), which takes the focus from the window and publishes that.
        std::lock_guard<std::mutex> lock(published_mu_);
        published_.erase(id);
    }
    w->frames->close();
    windows_.erase(id);
    if (focused_ == id) {
        focused_ = 0;
        lost_focus_ = id;
        lost_focus_ms_ = now_ms();
    }
    if (last_focused_ == id) last_focused_ = 0;
    if (!menu) sync_menus();
}

void Engine::set_identity(uint64_t id, const std::string& app_id, std::vector<IconImage> icons) {
    Window* w = find(id);
    if (!w) return;
    if (!app_id.empty()) w->app_id = app_id;
    if (!icons.empty()) w->icons = std::move(icons);
    if (w->native) backend_->set_identity(*w);
    else backend_->sync(*w);
}

void Engine::request_fullscreen(uint64_t id, bool on) {
    Window* w = find(id);
    if (w && !w->menu && w->fullscreen != on) backend_->set_fullscreen(*w, on);
}

void Engine::toggle_fullscreen(Window& w) {
    if (!w.menu) backend_->set_fullscreen(w, !w.fullscreen);
}

void Engine::restack(const std::vector<uint64_t>& ids, bool activate) {
    std::vector<Window*> list;
    for (uint64_t id : ids) {
        Window* w = find(id);
        if (w && !w->menu && !w->fullscreen && w->visible && !w->minimized && w->client_w > 0 && !w->in_move)
            list.push_back(w);
    }
    if (list.empty()) return;
    // Within one app the desktop's own order stands (the window the user picked there). The
    // window last used stands for the top one: Wayland doesn't tell the stacking.
    const Window* top = find(last_focused_);
    const Window* front = find(ids.back());
    if (top && front && top->pid == front->pid) return;
    // The focus only moves between WSM's windows, never away from another program.
    backend_->restack(list, activate && focused_ != 0 && focused_ != list.back()->id);
}

// Geometry only arrives when a window changes in the runtime: apply the new scale to the open
// windows now (size, drawing and input mapping together).
void Engine::rescale() {
    drawn_scale_.store(ui_scale_.load());
    for (auto& [id, w] : windows_) {
        w->scale = drawn_scale_.load();
        w->host_sized_ms = 0;
        backend_->sync(*w);
        if (w->client_w > 0) backend_->redraw(*w);
        publish(*w);
    }
    // A tiled window keeps its pixels, which are another number of points now.
    for (auto& [id, w] : windows_)
        if (w->constrained && !w->menu && !w->fullscreen) sized(*w, w->client_w, w->client_h, Sized::Host);
}

// ---------------------------------------------------------------- what the desktop did

void Engine::action(const Window& w, proto::WindowActionKind kind, int a, int b) {
    if (!callbacks_.on_window_action) return;
    proto::WindowActionEvent ev{};
    ev.window_id = w.id;
    ev.action = static_cast<uint32_t>(kind);
    ev.arg1 = a;
    ev.arg2 = b;
    callbacks_.on_window_action(ev);
}

void Engine::resize_step(Window& w, int phase, int edge) {
    if (!callbacks_.on_resize) return;
    const float k = drawn_scale_.load();
    callbacks_.on_resize(w.id, phase, edge, px(w.x / k), px(w.y / k), px(w.client_w / k), px(w.client_h / k));
}

void Engine::sized(Window& w, int width, int height, Sized why) {
    const bool changed = w.client_w != width || w.client_h != height;
    w.client_w = width;
    w.client_h = height;
    if (w.menu || w.fullscreen || why == Sized::Own || (why == Sized::Drag && !callbacks_.on_resize)) {
        publish(w);
        return;
    }
    const float k = drawn_scale_.load();
    if (why == Sized::Host) {
        // Sizes the desktop chose itself (tiling, snapping, maximize) go to the runtime, which
        // resizes the Mac window to match.
        w.host_sized_ms = now_ms();
        publish(w);
        action(w, proto::WindowActionKind::Resize, px(width / k), px(height / k));
        return;
    }
    if (!changed) return;
    int phase = 1;
    if (!w.sizing_edge) {
        w.sizing_edge = w.grabbed_edge ? w.grabbed_edge : edge::BottomRight;   // the desktop's own shortcut
        phase = 0;
    }
    const int e = w.sizing_edge;
    w.in_move = true;
    w.anchor_right = e == edge::Left || e == edge::TopLeft || e == edge::BottomLeft;
    w.anchor_bottom = e == edge::Top || e == edge::TopLeft || e == edge::TopRight;
    publish(w);
    resize_step(w, phase, e);
}

void Engine::moved(Window& w, int x, int y, bool tell_runtime) {
    if (w.x == x && w.y == y) return;
    w.x = x;
    w.y = y;
    publish(w);
    if (!tell_runtime || w.menu || w.fullscreen || w.sizing_edge) return;
    const float k = drawn_scale_.load();
    action(w, proto::WindowActionKind::Move, px(x / k), px(y / k));
}

// The next geometry update from the runtime sets the final size and place: it may have refused
// the size (fixed-size windows, minimum sizes). Snapping now would flash the old size.
void Engine::drag_ended(Window& w) {
    const int e = w.sizing_edge;
    w.sizing_edge = 0;
    w.grabbed_edge = 0;
    w.in_move = false;
    if (e) resize_step(w, 2, e);
}

// The runtime makes the Mac window fill its screen while this one is fullscreen and puts it back
// afterwards: only then is the picture sharp and the right shape.
void Engine::fullscreen_changed(Window& w, bool on) {
    if (w.fullscreen == on) return;
    w.fullscreen = on;
    w.host_sized_ms = 0;
    w.anchor_right = w.anchor_bottom = false;
    publish(w);
    sync_menus();
    action(w, on ? proto::WindowActionKind::Maximize : proto::WindowActionKind::Restore);
}

void Engine::close_requested(Window& w) { action(w, proto::WindowActionKind::Close); }

void Engine::dropped(Window& w, const std::vector<std::filesystem::path>& paths) {
    if (!paths.empty() && callbacks_.on_files_dropped) callbacks_.on_files_dropped(w.id, paths);
}

// ---------------------------------------------------------------- keyboard

bool Engine::vk_down(uint32_t vk) const {
    for (const auto& [evdev, code] : keys_) if (code == vk) return true;
    return false;
}

uint32_t Engine::modifiers() const {
    uint32_t m = 0;
    if (vk_down(vk::Shift))   m |= 1u << 0;
    if (vk_down(vk::Control)) m |= 1u << 1;
    if (vk_down(vk::Menu))    m |= 1u << 2;
    if (vk_down(vk::LWin) || vk_down(vk::RWin)) m |= 1u << 3;
    return m;
}

void Engine::focus_in(Window& w, std::map<uint32_t, uint32_t> held) {
    if (w.menu && w.attached_to) return;
    const bool already = focused_ == w.id || (!focused_ && lost_focus_ == w.id);
    if (Window* before = focused_ && focused_ != w.id ? find(focused_) : nullptr) {
        before->focused = false;
        publish(*before);
    }
    lost_focus_ = 0;
    focused_ = w.id;
    if (!w.menu) last_focused_ = w.id;
    w.focused = true;
    publish(w);
    // Keys let go of between two WSM windows: nobody else tells the runtime.
    std::vector<uint32_t> gone;
    for (const auto& [evdev, code] : keys_) if (!held.count(evdev) && !swallowed_keys_.count(evdev)) gone.push_back(code);
    keys_ = std::move(held);
    swallowed_keys_.clear();
    if (!already) action(w, proto::WindowActionKind::Focus);
    for (uint32_t code : gone) if (!vk_down(code)) send_key(w, code, false, false);
}

void Engine::focus_out(Window& w) {
    if (focused_ != w.id) return;
    w.focused = false;
    publish(w);
    focused_ = 0;
    lost_focus_ = w.id;
    lost_focus_ms_ = now_ms();
}

void Engine::send_key(const Window& w, uint32_t code, bool pressed, bool repeat) {
    if (!callbacks_.on_key) return;
    proto::InputKeyEvent ev{};
    ev.window_id = w.id;
    ev.vk_code = code;
    ev.mac_keycode = vk_to_mac_keycode(code);
    ev.modifiers = modifiers();
    ev.pressed = pressed ? 1 : 0;
    ev.repeat = pressed && repeat ? 1 : 0;
    callbacks_.on_key(ev);
}

void Engine::key(uint32_t evdev, uint32_t code, bool pressed, bool repeat) {
    Window* w = find(focused_);
    if (!w) return;
    if (pressed) {
        if (!code) return;
        // Shift, Ctrl and Alt have one code for both sides: the second one changes nothing.
        if (vk_down(code)) repeat = true;
        keys_[evdev] = code;
    } else {
        if (auto it = keys_.find(evdev); it != keys_.end()) {
            code = it->second;   // as it went down, whatever the layout is by now
            keys_.erase(it);
        }
        if (swallowed_keys_.erase(evdev) || !code || vk_down(code)) return;
    }
    if (pressed && (code == vk::F11 || (code == vk::Return && vk_down(vk::Menu)))) {
        swallowed_keys_.insert(evdev);
        if (!repeat) toggle_fullscreen(*w);
        return;
    }
    if (code == vk::Escape) {
        // Desktop mode: Esc belongs to macOS; F11 / Alt+Enter leave fullscreen.
        const bool consume = !w->scaled && (w->fullscreen || w->suppress_escape_release);
        const bool leave = !w->scaled && w->fullscreen && pressed && !w->suppress_escape_release;
        if (leave) w->suppress_escape_release = true;
        if (!pressed) w->suppress_escape_release = false;
        if (leave) toggle_fullscreen(*w);
        if (consume) return;
    }
    send_key(*w, code, pressed, repeat);
}

void Engine::keyboard_layout(const std::string& name) {
    if (name.empty() || name == keyboard_layout_) return;
    keyboard_layout_ = name;
    if (callbacks_.on_keyboard_layout) callbacks_.on_keyboard_layout(name);
}

void Engine::release_keys() {
    std::set<uint32_t> codes;
    for (const auto& [evdev, code] : keys_) if (!swallowed_keys_.count(evdev)) codes.insert(code);
    keys_.clear();
    swallowed_keys_.clear();
    for (uint32_t code : codes)
        if (const Window* w = find(focused_)) send_key(*w, code, false, false);
}

// ---------------------------------------------------------------- pointer

int Engine::hit(Window& w, int x, int y) {
    if (!w.popup) return w.own_frame && !w.fullscreen && !w.constrained
                             ? std::max<int>(hit::Client, resize_band_hit(x, y, w.client_w, w.client_h, w.scale))
                             : hit::Client;
    if (!callbacks_.hit_caption) return hit::Client;
    if (!w.menu && callbacks_.on_resize && !w.fullscreen)
        if (const int edge = resize_band_hit(x, y, w.client_w, w.client_h, w.scale)) return edge;
    if (!point(w, x, y)) return hit::Client;
    const int h = callbacks_.hit_caption(w.id, x, y);
    if (h == kHitTransparent) return kHitTransparent;
    if (w.menu || h == 0 || (w.fullscreen && h == hit::Caption)) return hit::Client;
    return h;
}

// The window a point belongs to: a menu's transparent parts let it through to the window behind.
Window* Engine::under(Window& w, int& x, int& y, int& h) {
    h = hit(w, x, y);
    if (h != kHitTransparent) return &w;
    Window* p = w.menu ? menu_parent(w) : nullptr;
    if (!p) return nullptr;
    const int px_ = x + w.x - p->x, py_ = y + w.y - p->y;
    if (px_ < 0 || py_ < 0 || px_ >= p->client_w || py_ >= p->client_h) return nullptr;
    h = hit(*p, px_, py_);
    if (h == kHitTransparent) return nullptr;
    x = px_;
    y = py_;
    return p;
}

void Engine::pointer_moved(Window& w, int x, int y) {
    if (caption_pressed_) {
        const int slack = std::max(4, px(4 * w.scale));
        if (caption_window_ != w.id || (std::abs(x - caption_x_) <= slack && std::abs(y - caption_y_) <= slack)) return;
        caption_pressed_ = false;
        w.in_move = true;
        backend_->begin_move(w);
        return;
    }
    Window* t = &w;
    if (buttons_) {
        // Keep reporting moves while a button is held (drags that leave the window).
        t = find(button_window_);
        if (!t) return;
        if (t != &w) { x += w.x - t->x; y += w.y - t->y; }
    } else {
        int h = 0;
        t = under(w, x, y, h);
        Cursor cursor = Cursor::Arrow;
        if (h == hit::Left || h == hit::Right) cursor = Cursor::SizeWE;
        else if (h == hit::Top || h == hit::Bottom) cursor = Cursor::SizeNS;
        else if (h == hit::TopLeft || h == hit::BottomRight) cursor = Cursor::SizeNWSE;
        else if (h == hit::TopRight || h == hit::BottomLeft) cursor = Cursor::SizeNESW;
        backend_->set_cursor(w, cursor);
        if (!t || h != hit::Client) return;
    }
    point(*t, x, y);
    button_x_ = x;
    button_y_ = y;
    if (!callbacks_.on_mouse_move) return;
    proto::InputMouseMoveEvent ev{};
    ev.window_id = t->id;
    ev.x = x;
    ev.y = y;
    ev.modifiers = modifiers();
    callbacks_.on_mouse_move(ev);
}

void Engine::send_button(const Window& w, int button, bool pressed, int x, int y, int clicks) {
    button_x_ = x;
    button_y_ = y;
    if (!callbacks_.on_mouse_button) return;
    proto::InputMouseButtonEvent ev{};
    ev.window_id = w.id;
    ev.x = x;
    ev.y = y;
    ev.button = static_cast<uint8_t>(button);
    ev.pressed = pressed ? 1 : 0;
    ev.clicks = static_cast<uint16_t>(clicks);
    ev.modifiers = modifiers();
    callbacks_.on_mouse_button(ev);
}

void Engine::pointer_button(Window& w, int button, bool pressed, int x, int y) {
    if (button < 0 || button > 4) return;
    const uint32_t bit = 1u << button;
    if (!pressed) {
        if (button == 0 && caption_pressed_) {
            // Released without dragging: forward the click to the app so title-bar buttons, tabs
            // and fields still respond normally.
            caption_pressed_ = false;
            Window* t = find(caption_window_);
            if (!t) return;
            int cx = caption_x_, cy = caption_y_;
            point(*t, cx, cy);
            send_button(*t, 0, true, cx, cy, 1);
            send_button(*t, 0, false, cx, cy, 1);
            return;
        }
        if (swallowed_ & bit) { swallowed_ &= ~bit; return; }
        if (!(buttons_ & bit)) return;
        buttons_ &= ~bit;
        Window* t = find(button_window_);
        if (!t) return;
        if (t != &w) { x += w.x - t->x; y += w.y - t->y; }
        point(*t, x, y);
        send_button(*t, button, false, x, y, 1);
        return;
    }

    int h = 0;
    Window* t = under(w, x, y, h);
    if (!t) { swallowed_ |= bit; return; }
    const int64_t now = now_ms();
    const int slack = std::max(4, px(4 * t->scale));
    const bool twice = last_click_.id == t->id && last_click_.button == button && now - last_click_.ms <= kDoubleClickMs &&
                       std::abs(x - last_click_.x) <= slack && std::abs(y - last_click_.y) <= slack;
    last_click_ = twice ? Click{} : Click{t->id, button, x, y, now};
    if (button == 0 && h != hit::Client) {
        if (h >= hit::Left && h <= hit::BottomRight) {
            t->grabbed_edge = h - 9;   // Win32's numbers: the hit-test code minus 9 is the edge
            t->in_move = true;
            backend_->begin_resize(*t, h);
            return;
        }
        if (h == hit::Caption && callbacks_.on_mouse_button) {
            if (!twice) {
                // Decide drag vs. click before forwarding to macOS: sending mouse-down to the
                // guest first would let macOS start dragging the window inside its own screen
                // at the same time as the desktop moves the host window.
                caption_pressed_ = true;
                caption_window_ = t->id;
                caption_x_ = x;
                caption_y_ = y;
                return;
            }
            // No maximize (the guest owns the window's size). The second click of a double-click
            // on the bar goes to the app, which then sees a double-click.
            swallowed_ |= bit;
            point(*t, x, y);
            send_button(*t, 0, true, x, y, 1);
            send_button(*t, 0, false, x, y, 1);
            return;
        }
        swallowed_ |= bit;
        if (h == hit::MinButton) backend_->minimize(*t);
        else if (h == hit::MaxButton) toggle_fullscreen(*t);
        return;
    }
    if (!point(*t, x, y)) { swallowed_ |= bit; return; }
    if (!buttons_) button_window_ = t->id;
    buttons_ |= bit;
    send_button(*t, button, true, x, y, twice ? 2 : 1);
}

void Engine::release_buttons() {
    const uint32_t held = buttons_;
    buttons_ = 0;
    for (int b = 0; b < 5; ++b)
        if (const Window* w = find(button_window_); w && (held & (1u << b)))
            send_button(*w, b, false, button_x_, button_y_, 1);
}

void Engine::pointer_left(Window& w) {
    if (caption_window_ == w.id) caption_pressed_ = false;
    // Not while a button is held, normally: the desktop took the pointer (a shortcut of its own,
    // a drag). The release won't come here.
    if (buttons_ && button_window_ == w.id) release_buttons();
    swallowed_ = 0;
    if (!callbacks_.on_mouse_move) return;
    proto::InputMouseMoveEvent ev{};
    ev.window_id = w.id;
    ev.x = ev.y = INT32_MIN;   // no place in the window (InputCallbacks::on_mouse_move)
    ev.modifiers = modifiers();
    callbacks_.on_mouse_move(ev);
}

void Engine::pointer_grabbed() {
    caption_pressed_ = false;
    release_buttons();
    swallowed_ = 0;
}

void Engine::scrolled(Window& w, int x, int y, float notches_x, float notches_y) {
    if (!callbacks_.on_scroll) return;
    int h = 0;
    Window* t = under(w, x, y, h);
    if (!t || !point(*t, x, y)) return;
    // One event per direction, as Windows has two messages for them.
    for (const bool sideways : {false, true}) {
        const float notches = sideways ? notches_x : notches_y;
        if (notches == 0.0f) continue;
        proto::InputScrollEvent ev{};
        ev.window_id = t->id;
        ev.x = x;
        ev.y = y;
        (sideways ? ev.delta_x : ev.delta_y) = notches;
        ev.modifiers = modifiers();
        callbacks_.on_scroll(ev);
    }
}

// QEMU has no gesture to give macOS, so a pinch is macOS's zoom shortcut, a step at a time: Ctrl
// (sent on as Command) with the keypad's + or -, which every keyboard layout has in one place.
void Engine::pinched(double scale) {
    constexpr double kStep = 1.18;
    if (scale <= 0) { pinch_step_ = 1.0; return; }
    Window* w = find(focused_);
    if (!w || vk_down(vk::Control)) return;
    auto step = [&](uint32_t code) {
        send_key(*w, vk::Control, true, false);
        send_key(*w, code, true, false);
        send_key(*w, code, false, false);
        send_key(*w, vk::Control, false, false);
    };
    for (; scale >= pinch_step_ * kStep; pinch_step_ *= kStep) step(vk::Add);
    for (; scale <= pinch_step_ / kStep; pinch_step_ /= kStep) step(vk::Subtract);
}

} // namespace wsm::compositor::host
