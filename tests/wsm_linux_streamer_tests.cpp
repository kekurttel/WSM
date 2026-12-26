// WindowStreamer on a Linux host, against a fake Mac: `ssh` and `scp` are scripts first in PATH
// that print window lists and note what they were asked, QEMU's VNC and QMP servers are threads
// here, and the compositor is a recorder in this file. Nothing reaches the user's desktop.
#include "wsm/compositor.hpp"
#include "wsm/guest_bridge.hpp"
#include "wsm/platform/display.hpp"
#include "wsm/platform/keys.hpp"
#include "wsm/platform/process.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"
#include "wsm/window_streamer.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
namespace platform = wsm::platform;
namespace proto = wsm::proto;
using wsm::runtime::WindowStreamer;

static int g_failed = 0;
#define CHECK(x) do { if (!(x)) { ++g_failed; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static bool until(const std::function<bool()>& ok, int ms = 5000) {
    const auto end = platform::tick_ms() + static_cast<uint64_t>(ms);
    while (platform::tick_ms() < end) {
        if (ok()) return true;
        platform::sleep_ms(10);
    }
    return ok();
}

// ------------------------------------------------------------------ the desktop, recorded

struct Shown {
    proto::WindowDescriptor desc{};
    std::string title, identity, icon;
    int w = 0, h = 0;
    std::vector<uint8_t> px;
    int frames = 0, partial = 0;
};
static std::mutex g_mu;
static std::map<uint64_t, Shown> g_shown;
static std::vector<uint64_t> g_destroyed;

// Every pixel the streamer hands over is read here, so a wrong size or stride shows under ASan.
struct wsm::compositor::RootlessCompositor::Impl {};
namespace wsm::compositor {
RootlessCompositor::RootlessCompositor() = default;
RootlessCompositor::~RootlessCompositor() = default;
bool RootlessCompositor::create_or_update_window(const proto::WindowDescriptor& d, const std::string& title) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_shown[d.window_id].desc = d;
    g_shown[d.window_id].title = title;
    return true;
}
bool RootlessCompositor::destroy_window(uint64_t id) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_destroyed.push_back(id);
    return g_shown.erase(id) != 0;
}
bool RootlessCompositor::present_bgra_frame(uint64_t id, uint32_t w, uint32_t h, uint32_t stride, const uint8_t* px,
                                            uint32_t, uint32_t, uint32_t dirty_w, uint32_t) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_shown.find(id);
    if (it == g_shown.end()) return false;
    Shown& s = it->second;
    s.w = static_cast<int>(w); s.h = static_cast<int>(h);
    s.px.assign(px, px + static_cast<size_t>(stride) * h);
    ++s.frames;
    if (dirty_w) ++s.partial;
    return true;
}
bool RootlessCompositor::set_window_identity(uint64_t id, const std::string& app, const std::string& icon, const std::string&, const std::string&) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_shown.find(id);
    if (it == g_shown.end()) return false;
    it->second.identity = app;
    it->second.icon = icon;
    return true;
}
float RootlessCompositor::ui_scale() const { return 1.0f; }
void RootlessCompositor::set_frame_density(float) {}
bool RootlessCompositor::window_screen_rect(uint64_t, int&, int&, int&, int&) const { return false; }
void RootlessCompositor::set_fullscreen(uint64_t, bool) {}
void RootlessCompositor::restack(std::vector<uint64_t>, bool) {}
} // namespace wsm::compositor

namespace wsm::platform {
DisplayServer display_server() { return DisplayServer::Wayland; }
std::vector<Monitor> monitors() {
    Monitor m;
    m.name = "TEST-1"; m.width = 1600; m.height = 1000; m.primary = true;
    return {m};
}
} // namespace wsm::platform

static constexpr uint64_t kBase = WindowStreamer::kIdBase;
static constexpr uint64_t kBar = kBase | 0xFFFFFF01u, kDesktop = kBase | 0xFFFFFF02u;
static bool shown(uint64_t id) { std::lock_guard<std::mutex> lk(g_mu); return g_shown.count(id) != 0; }
static Shown window(uint64_t id) { std::lock_guard<std::mutex> lk(g_mu); auto it = g_shown.find(id); return it == g_shown.end() ? Shown{} : it->second; }

// ------------------------------------------------------------------ QEMU's QMP sockets

class FakeQmp {
public:
    explicit FakeQmp(const fs::path& path) {
        fs::remove(path);
        listener_ = platform::open_socket(AF_UNIX);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        // By its folder's descriptor: a temp folder's path can be longer than sun_path.
        const int dir = ::open(path.parent_path().c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        std::snprintf(a.sun_path, sizeof(a.sun_path), "/proc/self/fd/%d/%s", dir, path.filename().c_str());
        const bool bound = ::bind(listener_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
        ::close(dir);
        if (!bound || ::listen(listener_, 8) != 0) {
            std::perror("qmp socket");
            std::exit(1);
        }
        thread_ = std::thread([this] { serve(); });
    }
    ~FakeQmp() {
        end_ = true;
        thread_.join();
        platform::close_socket(listener_);
    }
    // The input events so far as short words: "meta_l+", "c-", "left+", "abs 100,200".
    std::vector<std::string> events() { std::lock_guard<std::mutex> lk(mu_); return events_; }
    void clear() { std::lock_guard<std::mutex> lk(mu_); events_.clear(); }
    std::atomic<int> dumps{0};
    std::function<std::string()> ppm;

private:
    // QEMU serves one client per monitor socket.
    void serve() {
        while (!end_) {
            if (platform::wait_readable(listener_, 50) <= 0) continue;
            const auto s = platform::accept_socket(listener_);
            if (s < 0) continue;
            send(s, "{\"QMP\": {\"version\": {}, \"capabilities\": []}}\r\n");
            std::string buf;
            while (!end_) {
                const int ready = platform::wait_readable(s, 50);
                if (ready == 0) continue;
                char tmp[4096];
                const long n = platform::recv_some(s, tmp, sizeof(tmp));
                if (n <= 0) break;
                buf.append(tmp, static_cast<size_t>(n));
                for (size_t at; (at = buf.find('\n')) != std::string::npos; buf.erase(0, at + 1)) answer(s, buf.substr(0, at));
            }
            platform::close_socket(s);
        }
    }
    static void send(platform::Socket s, const std::string& t) { platform::send_all(s, t.data(), t.size()); }
    static std::string field(const std::string& t, const std::string& key, size_t from = 0) {
        size_t at = t.find("\"" + key + "\":", from);
        if (at == std::string::npos) return {};
        at += key.size() + 3;
        if (t[at] == '"') return t.substr(at + 1, t.find('"', at + 1) - at - 1);
        return t.substr(at, t.find_first_of(",}", at) - at);
    }
    void answer(platform::Socket s, const std::string& cmd) {
        if (cmd.find("\"screendump\"") != std::string::npos) {
            if (ppm) std::ofstream(field(cmd, "filename"), std::ios::binary) << ppm();
            ++dumps;
        }
        if (cmd.find("input-send-event") != std::string::npos) {
            std::lock_guard<std::mutex> lk(mu_);
            std::string x;
            for (size_t at = 0; (at = cmd.find("{\"type\":\"", at)) != std::string::npos; at += 9) {
                const std::string type = cmd.substr(at + 9, cmd.find('"', at + 9) - at - 9);
                if (type == "abs") {
                    if (field(cmd, "axis", at) == "x") x = field(cmd, "value", at);
                    else events_.push_back("abs " + x + "," + field(cmd, "value", at));
                } else if (type == "btn") {
                    events_.push_back(field(cmd, "button", at) + (field(cmd, "down", at) == "true" ? "+" : "-"));
                } else if (type == "qcode") {
                    const size_t down = cmd.rfind("\"down\":", at);
                    events_.push_back(field(cmd, "data", at) + (field(cmd, "down", down) == "true" ? "+" : "-"));
                }
            }
        }
        send(s, "{\"return\": {}}\r\n");
    }
    platform::Socket listener_ = -1;
    std::atomic<bool> end_{false};
    std::mutex mu_;
    std::vector<std::string> events_;
    std::thread thread_;
};

// ------------------------------------------------------------------ QEMU's VNC server

static constexpr int kW = 800, kH = 600;   // the Mac's screen, points and pixels

// Its colour tells where a pixel came from (B, G, R).
static void place_colour(int x, int y, uint8_t* bgr) {
    bgr[0] = static_cast<uint8_t>(x & 255);
    bgr[1] = static_cast<uint8_t>(y & 255);
    bgr[2] = static_cast<uint8_t>(((x >> 8) << 4) | (y >> 8));
}

class Screen {
public:
    Screen() : px_(static_cast<size_t>(kW) * kH * 4) {
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) place_colour(x, y, &px_[at(x, y)]);
        // The menu bar: one colour, an Apple logo and two menu titles.
        fill(0, 0, kW, 24, 200);
        fill(10, 6, 14, 12, 20);
        fill(50, 6, 40, 12, 20);
        fill(110, 6, 30, 12, 20);
        dirty_ = false;
    }
    void fill(int x, int y, int w, int h, uint8_t v) {
        std::lock_guard<std::mutex> lk(mu_);
        for (int r = y; r < y + h; ++r)
            for (int c = x; c < x + w; ++c) std::memset(&px_[at(c, r)], v, 3);
        dirty_ = true;
    }
    bool take_dirty() { return dirty_.exchange(false); }
    std::vector<uint8_t> copy() { std::lock_guard<std::mutex> lk(mu_); return px_; }
    std::string ppm() {
        const auto p = copy();
        std::string t = "P6\n" + std::to_string(kW) + " " + std::to_string(kH) + "\n255\n";
        for (size_t i = 0; i < p.size(); i += 4) { t += static_cast<char>(p[i + 2]); t += static_cast<char>(p[i + 1]); t += static_cast<char>(p[i]); }
        return t;
    }
private:
    static size_t at(int x, int y) { return (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4; }
    std::mutex mu_;
    std::vector<uint8_t> px_;
    std::atomic<bool> dirty_{false};
};

class FakeVnc {
public:
    explicit FakeVnc(Screen& screen, uint16_t port = 0) : screen_(screen) {
        listener_ = platform::listen_loopback(port);
        if (listener_ == platform::kInvalidSocket) { std::perror("vnc port"); std::exit(1); }
        thread_ = std::thread([this] { serve(); });
    }
    ~FakeVnc() { end_ = true; thread_.join(); platform::close_socket(listener_); }
    uint16_t port() const { return platform::local_port(listener_); }
    std::atomic<int> clients{0};
    std::atomic<bool> drop{false};

private:
    static bool get(platform::Socket s, void* p, size_t n) {
        auto* c = static_cast<char*>(p);
        while (n) { const long g = platform::recv_some(s, c, n); if (g <= 0) return false; c += g; n -= static_cast<size_t>(g); }
        return true;
    }
    void serve() {
        while (!end_) {
            if (platform::wait_readable(listener_, 50) <= 0) continue;
            const auto s = platform::accept_socket(listener_);
            if (s < 0) continue;
            ++clients;
            session(s);
            platform::close_socket(s);
        }
    }
    void session(platform::Socket s) {
        uint8_t b[32];
        platform::send_all(s, "RFB 003.008\n", 12);
        if (!get(s, b, 12)) return;
        platform::send_all(s, "\x01\x01", 2);
        if (!get(s, b, 1)) return;
        platform::send_all(s, "\0\0\0\0", 4);
        if (!get(s, b, 1)) return;
        uint8_t init[24 + 4]{};
        init[0] = kW >> 8; init[1] = kW & 255; init[2] = kH >> 8; init[3] = kH & 255;
        init[23] = 4;
        std::memcpy(init + 24, "test", 4);
        platform::send_all(s, init, sizeof(init));
        bool wants = false, whole = false;
        while (!end_ && !drop.exchange(false)) {
            const int ready = platform::wait_readable(s, 10);
            if (ready > 0) {
                if (!get(s, b, 1)) return;
                if (b[0] == 0) { if (!get(s, b, 19)) return; }
                else if (b[0] == 2) { if (!get(s, b, 3) || !get(s, b + 4, static_cast<size_t>(b[2]) * 4)) return; }
                else if (b[0] == 3) { if (!get(s, b, 9)) return; wants = true; whole = whole || !b[0]; }
                else return;
            }
            if (wants && (whole || screen_.take_dirty())) {
                std::vector<uint8_t> msg{0, 0, 0, 1, 0, 0, 0, 0, kW >> 8, kW & 255, kH >> 8, kH & 255, 0, 0, 0, 0};
                const auto px = screen_.copy();
                msg.insert(msg.end(), px.begin(), px.end());
                if (!platform::send_all(s, msg.data(), msg.size())) return;
                wants = whole = false;
            }
        }
    }
    Screen& screen_;
    platform::Socket listener_;
    std::atomic<bool> end_{false};
    std::thread thread_;
};

// ------------------------------------------------------------------ the Mac's ssh server

static fs::path g_dir;   // everything of this run

static void write_file(const fs::path& p, const std::string& text) {
    // Renamed into place: the scripts read these while they change.
    const fs::path tmp = p.string() + ".new";
    std::ofstream(tmp, std::ios::binary) << text;
    fs::rename(tmp, p);
}
static std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

// The command is the last argument, as ssh gives it to the Mac's shell. None is ever run here.
static const char* const kSsh = R"SH(#!/bin/bash
d="$WSM_FAKE_DIR"
printf '%s\n' "$*" >> "$d/ssh.log"
cmd="${!#}"
case "$cmd" in
  *UserAccountUpdater*) echo READY ;;
  *"osascript -l JavaScript -")
    cat > "$d/reporter.js"
    [ -e "$d/down" ] && exit 1
    echo "S 800 600 24"; echo "A 0"
    while [ ! -e "$d/down" ]; do
      if [ -e "$d/say" ]; then said=$(<"$d/say"); rm -f "$d/say"; echo "$said"; [ "$said" = R ] && exit 0; fi
      echo "W $(cat "$d/list")"
      sleep 0.05
    done ;;
  "exec /bin/zsh -s")
    while IFS= read -r line; do
      printf '%s\n' "$line" >> "$d/shell.log"
      case "$line" in *TEST_HANG*) sleep 1000 ;; *TEST_FAIL*) echo "no such thing"; echo "__WSM_RC__ 3"; continue ;;
        *TEST_NOPERM*) echo "head: Operation not permitted"; echo "__WSM_RC__ 1"; continue ;; esac
      echo "__WSM_RC__ 0"
    done ;;
  TEST_LINES) printf 'one\r\ntwo\nthree'; exit 7 ;;
  TEST_HANG) echo started; sleep 1000 ;;
  *TEST_NOPERM_ASKING*) exit 255 ;;   # as when nobody answers macOS in time
  *) printf '%s\n' "$cmd" >> "$d/exec.log" ;;
esac
)SH";
static const char* const kScp = R"SH(#!/bin/bash
printf '%s\n' "$*" >> "$WSM_FAKE_DIR/scp.log"
)SH";

static void script(const fs::path& p, const char* text) {
    write_file(p, text);
    ::chmod(p.c_str(), 0755);
}

// Programs of this run still alive, by the environment they got from it.
static int leaked() {
    int n = 0;
    DIR* d = ::opendir("/proc");
    while (const dirent* e = d ? ::readdir(d) : nullptr) {
        const int pid = std::atoi(e->d_name);
        if (pid <= 0 || pid == ::getpid() || !platform::process_alive(static_cast<uint32_t>(pid))) continue;
        const std::string env = platform::read_text("/proc/" + std::string(e->d_name) + "/environ");
        if (env.find("WSM_FAKE_DIR=" + g_dir.string()) == std::string::npos) continue;
        ++n;
        std::fprintf(stderr, "still running: %d %s\n", pid, platform::process_name(static_cast<uint32_t>(pid)).c_str());
    }
    if (d) ::closedir(d);
    return n;
}

// ------------------------------------------------------------------ input

static const std::string kA = "10|100|0|100|80|300|200|TextEdit|com.apple.TextEdit";
static const std::string kB = "11|101|0|250|150|300|200|Notes|com.apple.Notes";
static constexpr uint64_t A = kBase | 10, B = kBase | 11;

static void list(const std::string& text) { write_file(g_dir / "list", text); }
static bool key(WindowStreamer& s, uint32_t code, bool down, uint32_t mods = 0, uint64_t win = A, bool repeat = false) {
    proto::InputKeyEvent ev{};
    ev.window_id = win; ev.vk_code = code; ev.pressed = down; ev.repeat = repeat; ev.modifiers = mods;
    return s.on_key(ev);
}
static bool button(WindowStreamer& s, uint64_t win, int x, int y, bool down, uint8_t b = 0, uint32_t mods = 0) {
    proto::InputMouseButtonEvent ev{};
    ev.window_id = win; ev.x = x; ev.y = y; ev.button = b; ev.pressed = down; ev.modifiers = mods;
    return s.on_mouse_button(ev);
}
static bool move(WindowStreamer& s, uint64_t win, int x, int y, uint32_t mods = 0) {
    proto::InputMouseMoveEvent ev{};
    ev.window_id = win; ev.x = x; ev.y = y; ev.modifiers = mods;
    return s.on_mouse_move(ev);
}
static void focus(WindowStreamer& s, uint64_t win) {
    proto::WindowActionEvent ev{};
    ev.window_id = win; ev.action = static_cast<uint32_t>(proto::WindowActionKind::Focus);
    s.on_window_action(ev);
}
static std::string at(int x, int y) { return "abs " + std::to_string(x * 32767L / (kW - 1)) + "," + std::to_string(y * 32767L / (kH - 1)); }
static std::string join(const std::vector<std::string>& v) { std::string t; for (const auto& x : v) t += (t.empty() ? "" : " ") + x; return t; }
static bool expect(FakeQmp& q, const std::string& want) {
    const bool ok = until([&] { return join(q.events()) == want; }, 2000);
    if (!ok) std::fprintf(stderr, "  wanted: %s\n  got:    %s\n", want.c_str(), join(q.events()).c_str());
    q.clear();
    return ok;
}
// Nothing more comes for a while.
static bool quiet(FakeQmp& q, int ms = 250) { platform::sleep_ms(static_cast<uint64_t>(ms)); const bool ok = q.events().empty(); if (!ok) std::fprintf(stderr, "  got: %s\n", join(q.events()).c_str()); q.clear(); return ok; }

static void settle(FakeQmp& in) { platform::sleep_ms(400); in.clear(); }

// ------------------------------------------------------------------ tests

static void test_windows(WindowStreamer& s, Screen& screen) {
    CHECK(until([] { return shown(A) && shown(B); }));
    const Shown a = window(A);
    CHECK(a.title == "TextEdit");
    CHECK(a.desc.bounds.x == 100 && a.desc.bounds.y == 80 && a.desc.bounds.width == 300 && a.desc.bounds.height == 200);
    CHECK((a.desc.style_flags & (1u << 3)) && !(a.desc.style_flags & (1u << 6)));
    CHECK(until([] { return window(A).frames > 0 && window(B).frames > 0; }));
    CHECK(until([&] { return s.vnc_live(); }));
    CHECK(until([] { return window(A).identity == "WSM.App.com.apple.TextEdit"; }));
    CHECK(window(A).icon == (g_dir / "root/runtime/apps/icons/com.apple.TextEdit.png").string());

    // The crop: each pixel is the screen's at the window's place; outside the corner nothing.
    auto pixel_is = [](const Shown& w, int x, int y, int sx, int sy) {
        uint8_t want[3];
        place_colour(sx, sy, want);
        const uint8_t* p = &w.px[(static_cast<size_t>(y) * w.w + x) * 4];
        return std::memcmp(p, want, 3) == 0 && p[3] == 255;
    };
    CHECK(until([&] { const Shown w = window(B); return w.w == 300 && w.h == 200 && pixel_is(w, 150, 100, 400, 250) && pixel_is(w, 299, 100, 549, 250); }));
    Shown w = window(A);
    CHECK(w.w == 300 && w.h == 200);
    CHECK(pixel_is(w, 50, 100, 150, 180));
    CHECK(w.px[3] == 0);
    // B covers A's lower right part: B's pixels must not show in A.
    CHECK(!pixel_is(w, 250, 150, 350, 230));

    // A change on the Mac's screen reaches the window it lies in, as a part of it.
    const int before = window(B).partial;
    screen.fill(400, 250, 20, 10, 77);
    CHECK(until([&] { const Shown x = window(B); return x.partial > before && x.px[(static_cast<size_t>(105) * x.w + 155) * 4] == 77; }));

    const std::string bmp = (g_dir / "frame.bmp").string();
    CHECK(s.debug_dump_frame(11, bmp));
    const std::string t = read_file(bmp);
    CHECK(t.size() == 54 + 300u * 200 * 4 && t.rfind("BM", 0) == 0 && static_cast<uint8_t>(t[10]) == 54);

    // Moved and resized on the Mac.
    list("10|100|0|120|90|320|210|TextEdit|com.apple.TextEdit;" + kB);
    CHECK(until([] { const auto b = window(A).desc.bounds; return b.x == 120 && b.y == 90 && b.width == 320 && b.height == 210; }));
    CHECK(until([&] { const Shown x = window(A); return x.w == 320 && x.h == 210 && pixel_is(x, 40, 100, 160, 190); }));
    list(kA);
    CHECK(until([] { return !shown(B); }));
    list(kA + ";" + kB);
    CHECK(until([] { return shown(B) && window(A).desc.bounds.width == 300; }));
}

static void test_keys(WindowStreamer& s, FakeQmp& in) {
    namespace vk = wsm::vk;
    settle(in);
    // Ctrl is Command, so Ctrl+C copies in a Mac app; the Super key is Control.
    key(s, vk::Control, true); key(s, 'C', true, 2); key(s, 'C', false, 2); key(s, vk::Control, false, 2);
    CHECK(expect(in, "meta_l+ c+ c- meta_l-"));
    key(s, vk::LWin, true); key(s, vk::LWin, false, 8);
    CHECK(expect(in, "ctrl+ ctrl-"));
    key(s, vk::RControl, true); key(s, vk::RControl, false, 2); key(s, vk::Menu, true); key(s, vk::Menu, false, 4);
    CHECK(expect(in, "meta_r+ meta_r- alt+ alt-"));
    key(s, vk::Oem1, true); key(s, vk::Oem1, false); key(s, vk::Oem102, true); key(s, vk::Oem102, false);
    CHECK(expect(in, "semicolon+ semicolon- less+ less-"));
    // Repeats stay here; macOS makes its own.
    key(s, vk::Left, true); for (int i = 0; i < 5; ++i) key(s, vk::Left, true, 0, A, true); key(s, vk::Left, false);
    CHECK(expect(in, "left+ left-"));
    CHECK(!key(s, 'A', true, 0, 5));   // not a window of the streamer's

    // Focus goes elsewhere with keys and a button down: all go up in macOS, once.
    key(s, vk::Shift, true); key(s, 'X', true, 1);
    button(s, B, 150, 150, true, 0, 1);
    CHECK(until([&] { return in.events().size() == 4; }));
    in.clear();
    s.on_focus_lost();
    CHECK(expect(in, "shift- x- left-"));
    s.on_focus_lost();
    CHECK(quiet(in));

    // The desktop took Ctrl's release (its own shortcut): the next event without Ctrl tells.
    key(s, vk::Control, true); key(s, 'S', true, 2); key(s, 'S', false, 2);
    CHECK(expect(in, "meta_l+ s+ s-"));
    move(s, B, 200, 150, 2);
    CHECK(expect(in, at(450, 300)));
    move(s, B, 201, 150, 0);
    CHECK(expect(in, "meta_l- " + at(451, 300)));
    // A key whose bit never came with an event (AltGr, swapped keys) is left alone.
    key(s, vk::RMenu, true); move(s, B, 200, 150, 0); key(s, 'Q', true, 0); key(s, 'Q', false, 0); key(s, vk::RMenu, false, 0);
    CHECK(expect(in, "alt_r+ " + at(450, 300) + " q+ q- alt_r-"));
}

static void test_mouse(WindowStreamer& s, FakeQmp& in) {
    settle(in);
    CHECK(button(s, B, 150, 100, true)); CHECK(button(s, B, 150, 100, false));
    CHECK(expect(in, at(400, 250) + " left+ " + at(400, 250) + " left-"));
    button(s, B, 150, 100, true, 1); button(s, B, 150, 100, false, 1);
    CHECK(expect(in, at(400, 250) + " right+ " + at(400, 250) + " right-"));
    CHECK(!button(s, 7, 1, 1, true));

    proto::InputScrollEvent wheel{};
    wheel.window_id = B; wheel.x = 150; wheel.y = 100; wheel.delta_y = 2;
    s.on_scroll(wheel);
    CHECK(expect(in, at(400, 250) + " wheel-up+ wheel-up- wheel-up+ wheel-up-"));
    wheel.delta_y = 0; wheel.delta_x = 1;   // to the right: Shift + wheel down
    s.on_scroll(wheel);
    CHECK(expect(in, at(400, 250) + " shift+ wheel-down+ wheel-down- shift-"));

    // Focused from the keyboard (Alt+Tab): A lies behind B in macOS and is raised by its title bar,
    // clear of B (its middle, 250, is free above B).
    platform::sleep_ms(400);
    focus(s, A);
    CHECK(expect(in, at(250, 88) + " left+ left-"));
    // Focused by a press: only that press, no other click that would make it a double-click.
    platform::sleep_ms(400);
    focus(s, A); button(s, A, 20, 100, true); button(s, A, 20, 100, false);
    CHECK(expect(in, at(120, 180) + " left+ " + at(120, 180) + " left-"));
    CHECK(quiet(in));
    // A key right after the focus: the app comes to the front first.
    platform::sleep_ms(400);
    focus(s, A); key(s, 'Z', true); key(s, 'Z', false);
    CHECK(expect(in, at(250, 88) + " left+ left- z+ z-"));

    // An edge dragged on the desktop.
    s.on_resize_drag(B, 0, wsm::edge::Right, 250, 150, 300, 200);
    s.on_resize_drag(B, 1, wsm::edge::Right, 250, 150, 340, 200);
    s.on_resize_drag(B, 2, wsm::edge::Right, 250, 150, 350, 200);
    CHECK(until([&] { const auto e = in.events(); return !e.empty() && e.back() == "left-"; }));
    const auto e = in.events();
    CHECK(std::count(e.begin(), e.end(), "left+") == 1 && std::count(e.begin(), e.end(), "left-") == 1);
    CHECK(e.size() >= 2 && e[e.size() - 2] == at(599, 250));

    // The window goes while the button is down in it: no release comes, the Mac's button goes up.
    platform::sleep_ms(1300);
    in.clear();
    button(s, B, 150, 100, true);
    CHECK(expect(in, at(400, 250) + " left+"));
    list(kA);
    CHECK(expect(in, "left-"));
    CHECK(until([] { return !shown(B); }));
    // The focused window closes with a key down and the focus goes nowhere of WSM's.
    list(kA + ";" + kB);
    CHECK(until([] { return shown(B); }));
    focus(s, B);
    platform::sleep_ms(200);
    in.clear();
    key(s, wsm::vk::Shift, true, 0, B);
    CHECK(expect(in, "shift+"));
    list(kA);
    CHECK(expect(in, "shift-"));
    list(kA + ";" + kB);
    CHECK(until([] { return shown(B) && window(B).frames > 0; }));
}

static void test_hit(WindowStreamer& s) {
    CHECK(until([] { return window(A).frames > 0; }));
    CHECK(s.hit_caption(A, 0, 0) == -1);                  // the rounded corner: what is behind
    CHECK(s.hit_caption(A, 150, 10) == wsm::hit::Caption);
    CHECK(s.hit_caption(A, 49, 26) == wsm::hit::MinButton);
    CHECK(s.hit_caption(A, 72, 26) == wsm::hit::MaxButton);
    CHECK(s.hit_caption(A, 150, 150) == 0);
}

static void test_menu_bar(WindowStreamer& s, FakeQmp& in) {
    list(kA);
    CHECK(until([] { return !shown(B); }));
    focus(s, A);
    move(s, A, 150, 100);
    platform::sleep_ms(500);
    CHECK(!shown(kBar));
    // Passing the top edge shows nothing; resting there does.
    // (Over a title bar the compositor only asks what is there; it reports no movement.)
    s.hit_caption(A, 150, 6); move(s, A, 150, 60);
    platform::sleep_ms(200);
    CHECK(!shown(kBar));
    s.hit_caption(A, 150, 6);
    CHECK(until([] { return shown(kBar); }, 1500));
    const auto b = window(kBar).desc;
    CHECK(b.bounds.x == 100 && b.bounds.y == 80 - 24 && b.bounds.height == 24 && b.bounds.width == 300);
    CHECK(b.style_flags & (1u << 6));
    // It stays while the pointer is on it, and its clicks open the Mac's own menus.
    move(s, kBar, 40, 10);
    platform::sleep_ms(500);
    CHECK(shown(kBar));
    in.clear();
    button(s, kBar, 40, 10, true); button(s, kBar, 40, 10, false);
    CHECK(until([&] { return in.events().size() >= 4; }));
    const auto e = in.events();
    CHECK(e.size() >= 2 && e[1] == "left+" && e[0].size() > 4 && e[0].substr(e[0].find(',') + 1) == std::to_string(10 * 32767L / (kH - 1)));
    platform::sleep_ms(700);
    move(s, kBar, WindowStreamer::kPointerLeft, WindowStreamer::kPointerLeft);
    in.clear();
    CHECK(until([] { return !shown(kBar); }, 1500));
    CHECK(in.events().empty());   // "left" is never input for the Mac
    // Leaving over the top edge brings it at once: the way to it.
    move(s, A, 150, 60); s.hit_caption(A, 150, 12);
    move(s, A, WindowStreamer::kPointerLeft, WindowStreamer::kPointerLeft);
    CHECK(until([] { return shown(kBar); }, 250));
    CHECK(until([] { return !shown(kBar); }, 3000));
    s.on_focus_lost();
    list(kA + ";" + kB);
    CHECK(until([] { return shown(B); }));
}

static void test_commands(WindowStreamer& s) {
    std::string out;
    std::vector<std::string> lines;
    CHECK(s.guest_exec("TEST_LINES", &out, 5000, [&](const std::string& l) { lines.push_back(l); }) == 7);
    CHECK(out == "one\r\ntwo\nthree");
    CHECK((lines == std::vector<std::string>{"one", "two", "three"}));
    const auto t = platform::tick_ms();
    CHECK(s.guest_exec("TEST_HANG", &out, 400) == 255);
    CHECK(out == "started\n" && platform::tick_ms() - t < 1500);
    CHECK(s.guest_exec("say \"a \\\"b\\\" c\" 'd'", nullptr) == 0);   // reaches macOS as it is
    CHECK(read_file(g_dir / "exec.log").find("say \"a \\\"b\\\" c\" 'd'\n") != std::string::npos);
    CHECK(s.quick("TEST_FAIL", &out) == 3 && out == "no such thing\n");
    CHECK(s.quick("TEST_HANG", nullptr, 300) == -1);
    CHECK(s.quick("true") == 0);   // a new shell after the stuck one
    const std::string log = read_file(g_dir / "ssh.log");
    CHECK(log.find("-F none -i " + (g_dir / "root/runtime/config/guest/id_ed25519").string() + " -p 2345 ") != std::string::npos);
    CHECK(log.find("UserKnownHostsFile=/dev/null") != std::string::npos);
    CHECK(read_file(g_dir / "reporter.js").find("CGWindowListCopyWindowInfo") != std::string::npos);
}

static std::string g_copied;   // the text macOS copied last (g_mu)

static void test_clipboard(WindowStreamer& s) {
    write_file(g_dir / "say", "C w6fDtsWfIDEyMw==\n");
    CHECK(until([] { std::lock_guard<std::mutex> lk(g_mu); return g_copied == "\xC3\xA7\xC3\xB6\xC5\x9F 123"; }));
    s.set_guest_clipboard("\xC3\xA7\xC3\xB6\xC5\x9F 123");   // its own text back: not sent
    s.set_guest_clipboard("it's $HOME");
    CHECK(until([] { return read_file(g_dir / "shell.log").find("printf %s 'aXQncyAkSE9NRQ==' | base64 -D") != std::string::npos; }));
    CHECK(read_file(g_dir / "shell.log").find("w6fDtsWfIDEyMw==") == std::string::npos);
}

static void test_files(WindowStreamer& s) {
    const fs::path home = g_dir / "home";
    s.set_share("http://10.0.2.2:17422/token/", true);
    CHECK(until([] { return read_file(g_dir / "shell.log").find("/sbin/mount_webdav -S -v Linux 'http://10.0.2.2:17422/token/' ~/Linux") != std::string::npos; }));
    CHECK(until([] { return read_file(g_dir / "shell.log").find("ln -sfn \"$HOME/Linux/Home/Documents\" \"$HOME/Linux Documents\"") != std::string::npos; }));
    s.open_dropped_files(A, {home / "Documents" / "a $b.txt"});
    CHECK(until([] { return read_file(g_dir / "shell.log").find("open -b com.apple.TextEdit \"$HOME/Linux/Home/Documents/a \\$b.txt\"") != std::string::npos; }));
    // Not in the share: copied into the Mac first.
    const fs::path other = g_dir / "other file.txt";
    write_file(other, "x");
    s.open_dropped_files(A, {other});
    CHECK(until([] { return read_file(g_dir / "shell.log").find("open -b com.apple.TextEdit \"$HOME/FromLinux/other_file.txt\"") != std::string::npos; }));
    CHECK(read_file(g_dir / "scp.log").find(other.string() + " wsm@127.0.0.1:FromLinux/other_file.txt") != std::string::npos);
    CHECK(read_file(g_dir / "shell.log").find("chmod a-w \"$HOME/FromLinux/other_file.txt\"") != std::string::npos);
    // What the file manager's "Open with" is told.
    CHECK(s.open_files("com.apple.TextEdit", {home / "Documents" / "a $b.txt"}).empty());
    CHECK(!s.open_files("com.apple.TextEdit", {g_dir / "no such file"}).empty());
    CHECK(!s.open_files("x; reboot", {other}).empty());
    // macOS refuses the share: it is made to ask, and the app isn't opened with what it can't read.
    write_file(home / "Documents" / "TEST_NOPERM.txt", "x");
    CHECK(s.open_files("com.apple.TextEdit", {home / "Documents" / "TEST_NOPERM.txt"}).find("Network Volumes") != std::string::npos);
    write_file(home / "Documents" / "TEST_NOPERM_ASKING.txt", "x");
    CHECK(s.open_files("com.apple.TextEdit", {home / "Documents" / "TEST_NOPERM_ASKING.txt"}).find("Choose Allow") != std::string::npos);
    CHECK(read_file(g_dir / "exec.log").find("-e 'end run' \"$HOME/Linux/Home/Documents/TEST_NOPERM.txt\"") != std::string::npos);
    CHECK(read_file(g_dir / "shell.log").find("open -b com.apple.TextEdit \"$HOME/Linux/Home/Documents/TEST_NOPERM.txt\"") == std::string::npos);
    CHECK(read_file(g_dir / "shell.log").find("Windows") == std::string::npos);
}

static void test_desktop_mode(WindowStreamer& s, FakeQmp& in) {
    s.set_desktop_mode(true);
    CHECK(until([] { return shown(kDesktop) && !shown(A); }));
    const auto d = window(kDesktop).desc;
    CHECK((d.style_flags & (1u << 7)) && d.bounds.width == kW && d.bounds.height == kH);
    CHECK(until([] { return window(kDesktop).w == kW && window(kDesktop).h == kH; }));
    CHECK(until([&] { return s.desktop_app_names() == std::set<std::string>{"TextEdit", "Notes"}; }));
    in.clear();
    button(s, kDesktop, 300, 200, true); button(s, kDesktop, 300, 200, false);
    CHECK(expect(in, at(300, 200) + " left+ " + at(300, 200) + " left-"));
    // GPU desktop mode: the engine shows macOS, so no window and no VNC; the app list goes on.
    s.set_gpu_desktop(true);
    CHECK(until([&] { return !shown(kDesktop) && !shown(A) && !shown(B) && !s.vnc_live(); }));
    CHECK(until([&] { return s.desktop_app_names() == std::set<std::string>{"TextEdit", "Notes"}; }));
    s.set_desktop_mode(false);
    s.show_desktop();
    platform::sleep_ms(400);
    CHECK(!shown(kDesktop) && !shown(A) && s.window_count() == 0);
    s.set_gpu_desktop(false);
    CHECK(until([&] { return shown(A) && shown(B) && !shown(kDesktop) && s.vnc_live(); }));
}

static void test_reconnect(WindowStreamer& s, Screen& screen, std::unique_ptr<FakeVnc>& vnc, FakeQmp& cap, FakeQmp& in) {
    // QEMU's VNC server goes: screendumps take over, and the VNC again when it is back.
    const uint16_t port = vnc->port();
    vnc.reset();
    CHECK(until([&] { return !s.vnc_live(); }));
    const int dumps = cap.dumps;
    screen.fill(300, 300, 30, 10, 99);
    CHECK(until([&] { const Shown x = window(B); return cap.dumps > dumps && !x.px.empty() && x.px[(static_cast<size_t>(155) * x.w + 60) * 4] == 99; }, 8000));
    vnc = std::make_unique<FakeVnc>(screen, port);
    CHECK(until([&] { return s.vnc_live(); }, 8000));
    // Only the connection drops.
    vnc->drop = true;
    CHECK(until([&] { return vnc->clients >= 2 && s.vnc_live(); }, 8000));
    screen.fill(300, 300, 30, 10, 55);
    CHECK(until([&] { const Shown x = window(B); return x.px[(static_cast<size_t>(155) * x.w + 60) * 4] == 55; }));

    // The Mac goes (ssh ends) with a key down: every window goes, the key goes up, and all return.
    settle(in);
    key(s, wsm::vk::Shift, true);
    CHECK(expect(in, "shift+"));
    write_file(g_dir / "down", "");
    CHECK(until([&] { return !s.watching() && !shown(A) && !shown(B); }));
    CHECK(expect(in, "shift-"));
    fs::remove(g_dir / "down");
    CHECK(until([&] { return s.watching() && shown(A) && shown(B) && window(A).frames > 0; }, 10000));
    // The reporter hands over to a new one ("R"): no window goes.
    size_t destroyed;
    { std::lock_guard<std::mutex> lk(g_mu); destroyed = g_destroyed.size(); }
    const auto reporters = [] {
        const std::string t = read_file(g_dir / "ssh.log");
        size_t n = 0;
        for (size_t p = 0; (p = t.find("osascript -l", p)) != std::string::npos; ++p) ++n;
        return n;
    };
    const size_t before = reporters();
    write_file(g_dir / "say", "R\n");
    CHECK(until([&] { return reporters() > before; }, 8000));
    platform::sleep_ms(300);
    { std::lock_guard<std::mutex> lk(g_mu); CHECK(g_destroyed.size() == destroyed); }
    CHECK(s.watching());
    s.kick();
    CHECK(until([&] { return reporters() > before + 1; }, 8000));
    CHECK(until([&] { return s.watching() && shown(A); }, 8000));
}

static void test_stop(WindowStreamer& s, FakeQmp& in) {
    settle(in);
    key(s, 'K', true);
    CHECK(expect(in, "k+"));
    // Commands in every state: one run by another thread, one in the kept shell, one in a job.
    std::atomic<int> codes[2]{{0}, {0}};
    std::thread a([&] { codes[0] = s.guest_exec("TEST_HANG", nullptr, 60000); });
    std::thread b([&] { codes[1] = s.quick("TEST_HANG", nullptr, 60000); });
    platform::sleep_ms(300);
    s.set_share("http://10.0.2.2:17422/token/", true);   // a job, waiting for the shell
    platform::sleep_ms(100);
    const auto t = platform::tick_ms();
    s.stop();
    const auto took = platform::tick_ms() - t;
    if (took > 1500) std::fprintf(stderr, "  stop() took %d ms\n", static_cast<int>(took));
    CHECK(took <= 1500);
    a.join(); b.join();
    CHECK(codes[0] != 0 && codes[1] == -1);
    CHECK(join(in.events()).find("k-") != std::string::npos);   // nothing stays down behind WSM
    CHECK(until([] { return leaked() == 0; }, 2000));
    CHECK(s.guest_exec("true") == -1 && s.quick("true") == -1);
    s.stop();
    CHECK(!s.watching() && !s.vnc_live());
}

// The old agent's bridge: windows and frames in, input out, and a stop() that ends its read.
static void test_bridge() {
    const auto listener = platform::listen_loopback(0);
    wsm::compositor::RootlessCompositor compositor;
    wsm::services::ClipboardBridge clipboard;
    wsm::services::WasapiAudioBridge audio;
    wsm::runtime::GuestBridge bridge(compositor, clipboard, audio);
    bridge.start("127.0.0.1", platform::local_port(listener));
    const auto s = platform::accept_socket(listener);
    CHECK(until([&] { return bridge.is_connected(); }));
    proto::WindowDescriptor d{};
    d.window_id = 77; d.title_len = 200;   // longer than what follows: only that is read
    proto::FrameHeader h{};
    h.type = static_cast<uint16_t>(proto::MsgType::WindowCreated);
    h.payload_size = sizeof(d) + 3;
    platform::send_all(s, &h, sizeof(h));
    platform::send_all(s, &d, sizeof(d));
    platform::send_all(s, "abc", 3);
    CHECK(until([] { return window(77).title == "abc"; }));
    const uint32_t word = 42;
    CHECK(bridge.send_frame(proto::Channel::Window, proto::MsgType::InputKey, &word, sizeof(word)));
    char buf[sizeof(proto::FrameHeader) + 4];
    size_t n = 0;
    while (n < sizeof(buf)) { const long g = platform::recv_some(s, buf + n, sizeof(buf) - n); if (g <= 0) break; n += static_cast<size_t>(g); }
    CHECK(n == sizeof(buf) && std::memcmp(buf + sizeof(proto::FrameHeader), &word, 4) == 0);
    const auto t = platform::tick_ms();
    bridge.stop();
    CHECK(platform::tick_ms() - t < 500 && !bridge.is_connected());
    platform::close_socket(s);
    platform::close_socket(listener);
}

int main() {
    std::string name = (fs::temp_directory_path() / "wsm-streamer-XXXXXX").string();
    if (!::mkdtemp(name.data())) { std::perror("mkdtemp"); return 1; }
    g_dir = name;
    const fs::path root = g_dir / "root", vm = root / "runtime/reims-ctl/vms/wsm-default", config = root / "runtime/config";
    for (const auto& d : {g_dir / "bin", g_dir / "run", g_dir / "home/Documents", vm, config / "guest", root / "runtime/apps/icons"}) fs::create_directories(d);
    script(g_dir / "bin/ssh", kSsh);
    script(g_dir / "bin/scp", kScp);
    platform::set_env("PATH", (g_dir / "bin").string() + ":" + platform::env("PATH"));
    platform::set_env("WSM_FAKE_DIR", g_dir.string());
    platform::set_env("HOME", (g_dir / "home").string());
    platform::set_env("XDG_RUNTIME_DIR", (g_dir / "run").string());
    for (const char* v : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "WAYLAND_DISPLAY", "DISPLAY", "WSM_ROOT", "WSM_STREAM_SCREENDUMPS"}) ::unsetenv(v);
    ::setenv("WSM_ROOT", (g_dir / "root").c_str(), 1);   // not the settings of the WSM these are built in
    write_file(g_dir / "home/Documents/a $b.txt", "x");
    write_file(config / "runtime-ready.json", "{}");
    write_file(config / "guest/id_ed25519", "not a key");
    write_file(root / "runtime/apps/icons/com.apple.TextEdit.png", "png");
    write_file(vm / "vm.toml", "[network]\nssh_port = 2345\n");
    list(kA + ";" + kB);

    {
        Screen screen;
        FakeQmp in(vm / "wsm-in.sock"), cap(vm / "wsm-cap.sock"), qmp(vm / "qmp.sock");
        cap.ppm = [&] { return screen.ppm(); };
        auto vnc = std::make_unique<FakeVnc>(screen);
        wsm::compositor::RootlessCompositor compositor;
        WindowStreamer s(compositor, root.string());
        s.set_vnc_port(vnc->port());
        s.set_on_guest_clipboard([](const std::string& t) { std::lock_guard<std::mutex> lk(g_mu); g_copied = t; });
        s.start();
        const std::pair<const char*, std::function<void()>> tests[] = {
            {"windows", [&] { test_windows(s, screen); }},
            {"keys", [&] { test_keys(s, in); }},
            {"mouse", [&] { test_mouse(s, in); }},
            {"hit", [&] { test_hit(s); }},
            {"menu bar", [&] { test_menu_bar(s, in); }},
            {"commands", [&] { test_commands(s); }},
            {"clipboard", [&] { test_clipboard(s); }},
            {"files", [&] { test_files(s); }},
            {"desktop mode", [&] { test_desktop_mode(s, in); }},
            {"reconnect", [&] { test_reconnect(s, screen, vnc, cap, in); }},
            {"stop", [&] { test_stop(s, in); }},
            {"bridge", [] { test_bridge(); }},
        };
        for (const auto& [what, run] : tests) {
            const int before = g_failed;
            const auto t = platform::tick_ms();
            run();
            std::printf("%-14s %s (%d ms)\n", what, g_failed == before ? "ok" : "FAILED", static_cast<int>(platform::tick_ms() - t));
            std::fflush(stdout);
        }
    }
    if (!g_failed) fs::remove_all(g_dir);
    else std::fprintf(stderr, "kept: %s\n", g_dir.c_str());
    if (g_failed) std::printf("%d checks failed\n", g_failed);
    else std::printf("all streamer tests passed\n");
    return g_failed ? 1 : 0;
}
