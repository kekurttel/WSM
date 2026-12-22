// The Linux side of window_streamer.cpp: ssh children, and the keyboard, button and pointer state
// that Windows can be asked for and a Wayland desktop can not.
#include "wsm/window_streamer.hpp"

#include "wsm/ssh_port.hpp"
#include "wsm/ssh_tools.hpp"
#include "wsm/ssh_private_key.hpp"
#include "wsm/platform/keys.hpp"
#include "wsm/platform/path.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"

#include <algorithm>
#include <cstdlib>

namespace wsm::runtime {

namespace {
int64_t now_ms() { return static_cast<int64_t>(platform::tick_ms()); }

// The user's ~/.ssh/config stays out of it: a "Host *" with ControlMaster, ProxyJump or a
// RemoteCommand, common on Linux, would send these sessions elsewhere or keep them open.
void without_user_config(std::vector<std::string>& argv) {
    if (!argv.empty()) argv.insert(argv.begin() + 1, {"-F", "none"});
}
} // namespace

// ------------------------------------------------------------------ commands in macOS

// The command goes in as one argument as it is; no quoting for a command line and back.
std::vector<std::string> WindowStreamer::ssh_argv(const std::string& command) const {
    auto argv = platform::split_command_line(ssh_base());
    without_user_config(argv);
    argv.push_back(command);
    return argv;
}

int WindowStreamer::guest_exec(const std::string& command, std::string* out, uint32_t timeout_ms,
                               const std::function<void(const std::string&)>& on_line) const {
    if (stopping_.load()) return -1;
    last_activity_ms_.store(now_ms());
    struct Touch { std::atomic<int64_t>& t; ~Touch() { t.store(now_ms()); } } touch{last_activity_ms_};
    std::string line;
    auto feed = [&](const char* data, size_t size) {
        for (size_t i = 0; i < size; ++i) {
            if (data[i] != '\n') { line += data[i]; continue; }
            if (!line.empty() && line.back() == '\r') line.pop_back();
            on_line(line);
            line.clear();
        }
    };
    platform::RunOptions o;
    o.spawn.argv = ssh_argv(command);
    o.timeout_ms = timeout_ms;
    o.cancelled = [this] { return stopping_.load(); };
    if (on_line) o.on_output = feed;
    const auto r = platform::run(o);
    if (!r.started) return -1;
    if (on_line && !r.timed_out) feed("\n", 1);   // the last line may have no end
    if (out) *out = r.output;
    return r.timed_out ? 255 : r.code;
}

int WindowStreamer::scp(const std::string& from, const std::string& to, uint32_t timeout_ms) const {
    if (stopping_.load()) return -1;
    platform::RunOptions o;
    o.spawn.argv = platform::split_command_line(ssh_tool_command("scp"));
    without_user_config(o.spawn.argv);
    for (const std::string& a : {std::string("-q"), std::string("-i"), ssh_private_key_path(root_), std::string("-P"),
                                 std::to_string(runtime_ssh_port(root_)), std::string("-o"), std::string("IdentitiesOnly=yes"),
                                 std::string("-o"), std::string("BatchMode=yes"), std::string("-o"), std::string("StrictHostKeyChecking=no"),
                                 std::string("-o"), std::string("UserKnownHostsFile=") + platform::kNullDevice, std::string("-o"),
                                 std::string("LogLevel=ERROR"), std::string("-o"), std::string("ConnectTimeout=10"), from, to})
        o.spawn.argv.push_back(a);
    o.timeout_ms = timeout_ms;
    o.cancelled = [this] { return stopping_.load(); };
    const auto r = platform::run(o);
    return !r.started ? -1 : r.timed_out ? 255 : r.code;
}

WindowStreamer::Child WindowStreamer::spawn_guest(const std::string& command, Child& slot) {
    platform::SpawnOptions o;
    o.argv = ssh_argv(command);
    o.in = platform::Stdio::Pipe;
    o.out = platform::Stdio::Pipe;
    o.merge_err = true;
    auto p = std::make_shared<platform::Process>(platform::Process::spawn(o));
    if (!*p) return nullptr;
    {
        std::lock_guard<std::mutex> lk(proc_mu_);
        if (!stopping_.load()) { slot = p; return p; }
    }
    p->kill();   // stop() looked before this one was there
    p->wait(2000);
    return nullptr;
}

void WindowStreamer::end_child(Child& slot) {
    Child p;
    { std::lock_guard<std::mutex> lk(proc_mu_); p.swap(slot); }
    if (!p) return;
    p->kill();
    p->wait(2000);
}

void WindowStreamer::kick() {
    kick_watch_.store(true);
    std::lock_guard<std::mutex> lk(proc_mu_);
    if (watch_) watch_->kill();
}

// One SSH session kept open with a shell on the other end: commands run in milliseconds
// instead of paying for a new SSH connection (~1 s) each time.
int WindowStreamer::quick(const std::string& command, std::string* out, uint32_t timeout_ms, bool counts_as_activity) {
    if (counts_as_activity) last_activity_ms_.store(now_ms());
    std::lock_guard<std::mutex> lk(sh_mu_);
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (stopping_.load()) return -1;
        Child sh;
        { std::lock_guard<std::mutex> plk(proc_mu_); sh = sh_; }
        if (!sh || !sh->running()) {
            end_child(sh_);
            sh = spawn_guest("exec /bin/zsh -s", sh_);
            if (!sh) return -1;
        }
        const std::string line = command + " 2>&1; echo \"__WSM_RC__ $?\"\n";
        if (!sh->write(line.data(), line.size())) { end_child(sh_); continue; }
        std::string buf;
        char tmp[4096];
        const int64_t deadline = now_ms() + timeout_ms;
        for (;;) {
            const size_t m = buf.find("__WSM_RC__ ");
            if (m != std::string::npos && buf.find('\n', m) != std::string::npos) {
                const int rc = std::atoi(buf.c_str() + m + 11);
                if (out) *out = buf.substr(0, m);
                if (counts_as_activity) last_activity_ms_.store(now_ms());
                return rc;
            }
            const long n = sh->read(tmp, sizeof(tmp), 100);
            if (n > 0) { buf.append(tmp, static_cast<size_t>(n)); continue; }
            if (n == 0) break;                                  // shell died
            if (stopping_.load() || now_ms() > deadline) {      // stuck: start over
                end_child(sh_);
                return -1;
            }
        }
        end_child(sh_);
    }
    return -1;
}

// ------------------------------------------------------------------ stopping

void WindowStreamer::background(std::function<void()> job) {
    {
        std::lock_guard<std::mutex> lk(jobs_mu_);
        if (stopping_.load()) return;
        ++jobs_;
    }
    std::thread([this, job = std::move(job)] {
        job();
        std::lock_guard<std::mutex> lk(jobs_mu_);
        --jobs_;
        jobs_cv_.notify_all();
    }).detach();
}

void WindowStreamer::wait_for_jobs() {
    std::unique_lock<std::mutex> lk(jobs_mu_);
    jobs_cv_.wait(lk, [&] { return jobs_ == 0; });
}

// Ends what the streamer's threads wait on, so they see running_ and stopping_ at once.
void WindowStreamer::end_commands() {
    { std::lock_guard<std::mutex> lk(jobs_mu_); stopping_.store(true); }
    {
        std::lock_guard<std::mutex> lk(proc_mu_);
        // Shut down, not closed: closing would not wake a thread reading it, and its number could
        // belong to another file by the time that thread reads again.
        if (vnc_sock_ != static_cast<uintptr_t>(~0ULL)) platform::shutdown_socket(static_cast<platform::Socket>(vnc_sock_));
    }
    end_child(watch_);
    end_child(sh_);
}

// ------------------------------------------------------------------ what the user holds down

namespace {
uint32_t modifier_bit(uint32_t code) {   // InputKeyEvent::modifiers
    switch (code) {
        case vk::Shift: case vk::LShift: case vk::RShift: return 1u << 0;
        case vk::Control: case vk::LControl: case vk::RControl: return 1u << 1;
        case vk::Menu: case vk::LMenu: case vk::RMenu: return 1u << 2;
        case vk::LWin: case vk::RWin: return 1u << 3;
        default: return 0;
    }
}
} // namespace

// Every event carries the modifiers as the desktop sees them. One that went up while WSM couldn't
// hear it (a desktop shortcut took the release) is let go here, at the next event of any kind.
// Only a modifier an event has shown down since it was pressed: with keys swapped in the layout
// ("Caps Lock is Ctrl", "swap Alt and Win", AltGr) the bit never comes, and that means nothing.
void WindowStreamer::note_host_modifiers(uint32_t modifiers, uint32_t except_vk) {
    bool went_up = false;
    {
        std::lock_guard<std::mutex> lk(held_mu_);
        uint32_t held = 0;
        for (auto it = host_keys_.begin(); it != host_keys_.end();) {
            const uint32_t bit = modifier_bit(*it);
            if (bit && *it != except_vk && !(modifiers & bit) && (host_mods_seen_ & bit)) {
                it = host_keys_.erase(it);
                went_up = true;
                continue;
            }
            held |= bit;
            ++it;
        }
        host_mods_seen_ = (host_mods_seen_ | modifiers) & held;
    }
    if (went_up) release_held_input(false);
}

void WindowStreamer::note_host_key(const proto::InputKeyEvent& ev) {
    {
        std::lock_guard<std::mutex> lk(held_mu_);
        if (ev.pressed) host_keys_.insert(ev.vk_code);
        else host_keys_.erase(ev.vk_code);
    }
    // The key's own event may carry the modifiers from before it.
    note_host_modifiers(ev.modifiers, ev.vk_code);
}

void WindowStreamer::note_host_button(const proto::InputMouseButtonEvent& ev) {
    note_pointer(ev.window_id, ev.x, ev.y);
    if (ev.pressed) pending_focus_.store(0);   // this press focuses its window in macOS itself
    {
        std::lock_guard<std::mutex> lk(held_mu_);
        const uint32_t bit = 1u << ev.button;
        if (ev.pressed) { host_buttons_ |= bit; button_window_[ev.button] = ev.window_id; }
        else host_buttons_ &= ~bit;
    }
    note_host_modifiers(ev.modifiers);
}

// A button's release goes to the window it was pressed in. When that window goes meanwhile the
// desktop sends it nowhere, and the button stayed down in macOS. Caller holds mu_.
void WindowStreamer::release_windows(const std::vector<uint32_t>& gone) {
    if (gone.empty()) return;
    auto went = [&](uint64_t id) { return id && std::find(gone.begin(), gone.end(), static_cast<uint32_t>(id & 0xFFFFFFFFu)) != gone.end(); };
    bool any = false;
    {
        std::lock_guard<std::mutex> lk(held_mu_);
        for (uint32_t b = 0; b < 3; ++b)
            if ((host_buttons_ & (1u << b)) && went(button_window_[b])) { host_buttons_ &= ~(1u << b); any = true; }
    }
    if (any) release_held_input(false);
    if (went(resize_window_)) {   // the end of an edge drag won't come either
        resize_window_ = 0;
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}");
    }
}

// The focused window closed and no other window of WSM's took the focus: the keys go up elsewhere.
// Not at once: Command+W held over several windows moves from one to the next. Caller holds mu_.
void WindowStreamer::release_after_focus_gone() {
    const uint64_t id = focused_host_id_.load();
    if (!id || wins_.count(static_cast<uint32_t>(id & 0xFFFFFFFFu))) { focus_gone_ms_ = 0; return; }
    if (!focus_gone_ms_) { focus_gone_ms_ = now_ms(); return; }
    if (now_ms() - focus_gone_ms_ < 500) return;
    focus_gone_ms_ = 0;
    focused_host_id_.store(0);
    release_held_input(true);
}

// ------------------------------------------------------------------ focus and pointer

// Brings the window the desktop focused to the front in macOS, unless the mouse did the focusing.
void WindowStreamer::run_pending_focus() {
    const uint64_t id = pending_focus_.exchange(0);
    if (!id) return;
    { std::lock_guard<std::mutex> lk(held_mu_); if (host_buttons_) return; }
    GuestWin g;
    if (!lookup(id, g)) return;
    // The compositor holds a press on a title bar back until it is a click or a drag. One where
    // focus_guest_window would click (the middle, 8 pt down) would make a double-click with it.
    const Pointer at = pointer();
    if (at.window == id && !at.left && at.y <= 20 && std::abs(at.x - g.w / 2) <= 12) return;
    focus_guest_window(g);
}

void WindowStreamer::note_pointer(uint64_t window, int x, int y) {
    std::lock_guard<std::mutex> lk(pointer_mu_);
    if (x == kPointerLeft && y == kPointerLeft) {
        if (pointer_.window == window) { pointer_.left = true; pointer_.ms = now_ms(); }
        return;
    }
    if (pointer_.window != window || pointer_.left) pointer_.up = false;
    else if (y != pointer_.y) pointer_.up = y < pointer_.y;
    pointer_.window = window;
    pointer_.x = x;
    pointer_.y = y;
    pointer_.left = false;
    pointer_.ms = now_ms();
}

} // namespace wsm::runtime
