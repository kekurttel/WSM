#include "wsm/child_processes.hpp"
#include "wsm/event_log.hpp"
#include "wsm/window_streamer.hpp"
#include "wsm/setup_assistant.hpp"
#include "wsm/ssh_private_key.hpp"
#include "wsm/ssh_tools.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/runtime_desktop.hpp"
#include "wsm/window_pixels.hpp"
#include "wsm/input_batches.hpp"
#include "wsm/window_focus.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/host_keyboard.hpp"
#include "wsm/host_timezone.hpp"
#include "wsm/paths.hpp"
#include "wsm/platform/keys.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <tlhelp32.h>
#include <shlobj.h>
#else
#include "wsm/webdav_server.hpp"
#include "wsm/platform/dirs.hpp"
#include "wsm/platform/display.hpp"
#include "wsm/platform/process.hpp"
#include <sys/resource.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <algorithm>
#include <climits>
#include <tuple>
#include <cstdlib>
#include <cctype>
#include <set>
#include <iterator>

namespace wsm::runtime {

using platform::np;
using platform::sleep_ms;

namespace {
// The runtime starts macOS 27 (the macOS 27 build or Settings' check wrote macos27.json saying so).
bool macos27_runtime_at(const std::string& root) {
    std::ifstream f(root + np("\\runtime\\config\\macos27.json"), std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return text.find("\"macos27\":true") != std::string::npos;
}
}


namespace {

std::string b64_decode(const std::string& in) {
    static int T[256]; static bool init = false;
    if (!init) {
        for (int& v : T) v = -1;
        const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) T[static_cast<unsigned char>(a[i])] = i;
        init = true;
    }
    std::string out; int val = 0, bits = -8;
    for (unsigned char c : in) {
        if (T[c] < 0) continue;
        val = (val << 6) + T[c]; bits += 6;
        if (bits >= 0) { out.push_back(static_cast<char>((val >> bits) & 0xFF)); bits -= 8; }
    }
    return out;
}

std::string b64_encode(const std::string& in) {
    const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out; int val = 0, bits = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c; bits += 8;
        while (bits >= 0) { out.push_back(a[(val >> bits) & 0x3F]); bits -= 6; }
    }
    if (bits > -6) out.push_back(a[((val << 8) >> (bits + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

const char* const kDisconnected = "\x01";  // apply_window_list: watcher lost the runtime

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Runtime-side window reporter. Prints "S <w> <h>" once, then "W <list>" whenever the set of
// windows or their geometry changes ("K" as a keepalive otherwise). Entries are
// wid|pid|layer|x|y|w|h|owner|bundle, separated by ';'. Runs until the SSH session closes.
const char* kWindowScript = R"JXA(
ObjC.import('CoreGraphics'); ObjC.import('AppKit');
// Declared as returning an object, so the list can be released below: JXA never does, and the
// reporter grew by ~200 MB an hour (#219).
ObjC.bindFunction('CGWindowListCopyWindowInfo', ['id', ['unsigned int', 'unsigned int']]);
var so = $.NSFileHandle.fileHandleWithStandardOutput;
function out(s) { so.writeData($(s + "\n").dataUsingEncoding($.NSUTF8StringEncoding)); }
// The runtime's desktop is one flat colour. Nothing else is ever shown, and the host turns
// that colour transparent where it shows through a window's rounded corners.
try {
  var dir = "/Users/wsm/Library/Application Support/WSM", png = dir + "/backdrop.png";
  var fm = $.NSFileManager.defaultManager;
  fm.createDirectoryAtPathWithIntermediateDirectoriesAttributesError(dir, true, $(), null);
  if (!fm.fileExistsAtPath(png)) {
    var rep = $.NSBitmapImageRep.alloc.initWithBitmapDataPlanesPixelsWidePixelsHighBitsPerSampleSamplesPerPixelHasAlphaIsPlanarColorSpaceNameBytesPerRowBitsPerPixel(
      null, 8, 8, 8, 3, false, false, "NSDeviceRGBColorSpace", 0, 0);
    var c = $.NSColor.colorWithDeviceRedGreenBlueAlpha(18/255, 20/255, 22/255, 1);
    for (var y = 0; y < 8; y++) for (var x = 0; x < 8; x++) rep.setColorAtXY(c, x, y);
    rep.representationUsingTypeProperties(4 /* PNG */, $()).writeToFileAtomically(png, true);
  }
  var u = $.NSURL.fileURLWithPath(png), ws = $.NSWorkspace.sharedWorkspace, sc = $.NSScreen.mainScreen;
  var cur = ws.desktopImageURLForScreen(sc);
  if (!cur || cur.isNil() || ObjC.unwrap(cur.path) != png) ws.setDesktopImageURLForScreenOptionsError(u, sc, $(), null);
} catch (e) {}
var f = $.NSScreen.mainScreen.frame, vf = $.NSScreen.mainScreen.visibleFrame;
var mh = Math.round(f.size.height - (vf.origin.y + vf.size.height));
out("S " + Math.round(f.size.width) + " " + Math.round(f.size.height) + (mh >= 18 && mh <= 44 ? " " + mh : ""));
var skip = {"Window Server":1,"Dock":1,"SystemUIServer":1,"Control Center":1,"Spotlight":1,
  "Notification Center":1,"NotificationCenter":1,"WindowManager":1,"Wallpaper":1,"loginwindow":1,
  "TextInputMenuAgent":1,"TextInputSwitcher":1,"universalAccessAuthWarn":1,"CursorUIViewService":1,
  "KeyboardSetupAssistant":1,"Installer Progress":1};
var bundles = {};
function bid(pid) {
  if (bundles[pid] !== undefined) return bundles[pid];
  var a = $.NSRunningApplication.runningApplicationWithProcessIdentifier(pid);
  var b = (a && a.bundleIdentifier && !a.bundleIdentifier.isNil()) ? ObjC.unwrap(a.bundleIdentifier) : "";
  if (a && a.executableURL && !a.executableURL.isNil() && ObjC.unwrap(a.executableURL.lastPathComponent) === "talagentd") b = "__WSM_RESTORE_PLACEHOLDER__";
  if (b) bundles[pid] = b; return b;
}
var last = "", n = 0, lastSetup = null, iter = 0;
// The pasteboard's changeCount never changes in this process (no run loop takes its
// notifications: issue #163, Mac copies never reached Windows), so the text itself is compared,
// by its length and hash, a few times a second.
var pb = $.NSPasteboard.generalPasteboard, pbKey = null, pbTick = 0;
function pbText() { var t = pb.stringForType("public.utf8-plain-text"); return (t && !t.isNil()) ? t : null; }
(function () { var t = pbText(); pbKey = t ? t.length + ":" + t.hash : ""; })();
while (true) {
  if (++pbTick % 6 == 0) {
    var t = pbText(), key = t ? t.length + ":" + t.hash : "";
    if (key != pbKey) {                           // the app copied something: send it to Windows
      pbKey = key;
      if (t && t.length > 0 && t.length < 1000000)
        out("C " + ObjC.unwrap(t.dataUsingEncoding($.NSUTF8StringEncoding).base64EncodedStringWithOptions(0)));
    }
  }
  var info = $.CGWindowListCopyWindowInfo(1 | 16, 0), l = [];
  if (info && !info.isNil()) { l = ObjC.deepUnwrap(info) || []; info.release; }
  var r = [], setup = false;
  for (var i = l.length - 1; i >= 0; i--) {   // back to front
    var w = l[i], L = w.kCGWindowLayer, o = w.kCGWindowOwnerName || "";
    if (L >= 0 && L < 500 && w.kCGWindowAlpha !== 0 &&
        (o === "Setup Assistant" || o === "SetupAssistantSpringboard")) setup = true;
    // App windows, panels and menus (up to 101); never macOS's own overlays above that (the
    // first-login "Installer Progress" Apple logo is at 993-996 and covers the whole screen).
    if (L < 0 || L >= 500 || L == 20 || L == 24 || L == 25) continue;
    if (skip[o] || w.kCGWindowAlpha === 0 || (L >= 20 && w.kCGWindowAlpha < 0.95)) continue;
    var b = w.kCGWindowBounds;
    if (b.Width < 24 || b.Height < 16) continue;
    if (b.Width > 2 * f.size.width || b.Height > 2 * f.size.height) continue;   // backdrops, not windows
    var bundle = bid(w.kCGWindowOwnerPID);
    if (bundle === "__WSM_RESTORE_PLACEHOLDER__") continue; // frozen session previews are not app windows
    r.push([w.kCGWindowNumber, w.kCGWindowOwnerPID, L, Math.round(b.X), Math.round(b.Y),
            Math.round(b.Width), Math.round(b.Height), o.replace(/[|;]/g, " "), bundle].join("|"));
  }
  if (setup !== lastSetup) { out("A " + (setup ? "1" : "0")); lastSetup = setup; }
  var s = r.join(";");
  if (s != last || ++n % 80 == 0) { out("W " + s); last = s; } else out("K");
  // CGWindowListCopyWindowInfo's arrays are never freed in JXA (~3.5 MB a minute, #219): hand over to
  // a fresh reporter every 10 minutes. WSM starts the next one without dropping any window.
  if (++iter >= 12000) { out("R"); break; }
  delay(0.05);
}
)JXA";

std::string vk_to_qcode(uint32_t code) {
    if (code >= 'A' && code <= 'Z') return std::string(1, static_cast<char>(code - 'A' + 'a'));
    if (code >= '0' && code <= '9') return std::string(1, static_cast<char>(code));
    if (code >= vk::F1 && code <= vk::F12) return "f" + std::to_string(code - vk::F1 + 1);
    if (code >= vk::Numpad0 && code <= vk::Numpad9) return "kp_" + std::to_string(code - vk::Numpad0);
    // OEM virtual keys move with the Windows layout (Turkish Q: the key right of M is VK_OEM_2),
    // while macOS wants the physical key: go through the scan code.
    if ((code >= vk::Oem1 && code <= vk::Oem3) || (code >= vk::Oem4 && code <= 0xDF /* VK_OEM_8 */) || code == vk::Oem102) {
#ifdef _WIN32
        switch (MapVirtualKeyW(code, MAPVK_VK_TO_VSC)) {
            case 0x0C: return "minus";        case 0x0D: return "equal";
            case 0x1A: return "bracket_left"; case 0x1B: return "bracket_right";
            case 0x27: return "semicolon";    case 0x28: return "apostrophe";
            case 0x29: return "grave_accent"; case 0x2B: return "backslash";
            case 0x33: return "comma";        case 0x34: return "dot";
            case 0x35: return "slash";        case 0x56: return "less";
        }
#else
        // The Linux compositor names a key by its place on the keyboard (evdev code), so an OEM
        // code already is the physical key of the US layout: the table below.
#endif
    }
    switch (code) {
        case vk::Return: return "ret";       case vk::Tab: return "tab";
        case vk::Space: return "spc";        case vk::Back: return "backspace";
        case vk::Escape: return "esc";       case vk::Delete: return "delete";
        case vk::Insert: return "insert";    case vk::Home: return "home";
        case vk::End: return "end";          case vk::Prior: return "pgup";
        case vk::Next: return "pgdn";        case vk::Left: return "left";
        case vk::Right: return "right";      case vk::Up: return "up";
        case vk::Down: return "down";        case vk::Capital: return "caps_lock";
        // Windows Ctrl acts as Command and the Windows key as Control, so the usual
        // shortcuts (Ctrl+C, Ctrl+S, Ctrl+Z ...) do what a Windows user expects.
        case vk::Control: case vk::LControl: return "meta_l";
        case vk::RControl: return "meta_r";
        case vk::LWin: return "ctrl";        case vk::RWin: return "ctrl_r";
        case vk::Shift: case vk::LShift: return "shift";
        case vk::RShift: return "shift_r";
        case vk::Menu: case vk::LMenu: return "alt";
        case vk::RMenu: return "alt_r";
        case vk::Oem1: return "semicolon";  case vk::OemPlus: return "equal";
        case vk::OemComma: return "comma";  case vk::OemMinus: return "minus";
        case vk::OemPeriod: return "dot";   case vk::Oem2: return "slash";
        case vk::Oem3: return "grave_accent"; case vk::Oem4: return "bracket_left";
        case vk::Oem5: return "backslash";  case vk::Oem6: return "bracket_right";
        case vk::Oem7: return "apostrophe"; case vk::Oem102: return "less";
        case vk::Multiply: return "kp_multiply"; case vk::Add: return "kp_add";
        case vk::Subtract: return "kp_subtract"; case vk::Decimal: return "kp_decimal";
        case vk::Divide: return "kp_divide";
        default: return {};
    }
}

std::string quote_arg(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"') o += "\\\"";
        else o += c;
    }
    return o + "\"";
}

#ifdef _WIN32
struct Proc {
    HANDLE process = nullptr;
    HANDLE in_w = nullptr;   // our end of child's stdin
    HANDLE out_r = nullptr;  // our end of child's stdout
};

bool spawn(const std::string& cmdline, Proc& p) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_r = nullptr, out_w = nullptr;
    if (!CreatePipe(&in_r, &p.in_w, &sa, 0)) return false;
    if (!CreatePipe(&p.out_r, &out_w, &sa, 0)) return false;
    SetHandleInformation(p.in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(p.out_r, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = in_r;
    si.hStdOutput = out_w;
    si.hStdError = out_w;
    PROCESS_INFORMATION pi{};
    std::string cl = cmdline;
    BOOL ok = wsm::runtime::create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (!ok) {
        CloseHandle(p.in_w); CloseHandle(p.out_r);
        p = {};
        return false;
    }
    CloseHandle(pi.hThread);
    p.process = pi.hProcess;
    return true;
}

void close_proc(Proc& p) {
    if (p.in_w) CloseHandle(p.in_w);
    if (p.out_r) CloseHandle(p.out_r);
    if (p.process) CloseHandle(p.process);
    p = {};
}

void raise_thread_priority() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL); }

struct WorkArea { long left = 0, top = 0, right = 0, bottom = 0; };
WorkArea work_area() {
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    return {wa.left, wa.top, wa.right, wa.bottom};
}
#else
// Best effort: an ordinary user may only raise a thread within RLIMIT_NICE, usually not at all.
void raise_thread_priority() { (void)::setpriority(PRIO_PROCESS, static_cast<id_t>(::gettid()), -5); }

// The primary monitor, in the compositor's pixels. Panels are not taken off: Wayland tells no
// program what they reserve, and there the desktop places the windows itself anyway. Asked again
// every few seconds only: each question is a round trip to the display server.
struct WorkArea { long left = 0, top = 0, right = 0, bottom = 0; };
WorkArea work_area() {
    static std::mutex mu;
    static WorkArea last;
    static int64_t asked = 0;
    std::lock_guard<std::mutex> lk(mu);
    if (asked && now_ms() - asked < 5000) return last;
    asked = now_ms();
    const auto monitors = platform::monitors();
    if (monitors.empty()) { last = {0, 0, 1920, 1080}; return last; }
    auto m = std::find_if(monitors.begin(), monitors.end(), [](const auto& x) { return x.primary; });
    if (m == monitors.end()) m = monitors.begin();
    const long x = std::lround(m->x * m->scale), y = std::lround(m->y * m->scale);
    last = {x, y, x + m->width, y + m->height};
    return last;
}
#endif

[[maybe_unused]] uint64_t fnv1a(const uint8_t* d, size_t n, uint64_t h = 1469598103934665603ull) {
    // Sampled hash: every 7th byte is enough to notice a changed frame and keeps it cheap.
    for (size_t i = 0; i < n; i += 7) { h ^= d[i]; h *= 1099511628211ull; }
    return h;
}

} // namespace

WindowStreamer::WindowStreamer(compositor::RootlessCompositor& compositor, std::string wsm_root)
    : compositor_(compositor), root_(std::move(wsm_root)) {
    // The per-frame screendump goes to %TEMP% (normally the system SSD), never to the drive
    // holding the runtime, so frame captures don't compete with macOS's own disk reads.
#ifdef _WIN32
    char tmp[MAX_PATH] = {};
    DWORD n = GetTempPathA(MAX_PATH, tmp);
    ppm_path_ = (n > 0 && n < MAX_PATH ? std::string(tmp) : root_ + "\\cache\\tmp\\") + "wsm_stream_frame.ppm";
#else
    // In memory, and in a folder only this user can open: /tmp would show the Mac screen to others.
    ppm_path_ = (platform::runtime_dir() / "wsm_stream_frame.ppm").string();
#endif
    std::error_code ec;
    desktop_mode_.store(std::filesystem::exists(root_ + np("\\runtime\\config\\desktop-mode"), ec));
}

void WindowStreamer::set_desktop_mode(bool on) {
    std::error_code ec;
    const std::string marker = root_ + np("\\runtime\\config\\desktop-mode");
    if (on) { std::filesystem::create_directories(root_ + np("\\runtime\\config"), ec); std::ofstream(marker) << "on\n"; }
    else std::filesystem::remove(marker, ec);
    desktop_hidden_.store(false);
    if (desktop_mode_.exchange(on) != on) {
        // Every Windows window of the other mode goes; the next window list (~100 ms) brings
        // this mode's own (rootless: one per Mac window again).
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& [wid, g] : wins_) compositor_.destroy_window(kIdBase | wid);
        wins_.clear();
        desktop_apps_.clear();
        menubar_pid_ = 0;
        pid_offset_.clear();
        host_fullscreen_.clear();
        if (on && watching_.load() && !gpu_desktop_.load()) apply_desktop_window(false);
    }
    if (watching_.load()) background([this] { apply_guest_desktop_profile(whole_desktop()); });
}

void WindowStreamer::set_gpu_desktop(bool on) {
    if (gpu_desktop_.exchange(on) == on) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& [wid, g] : wins_) compositor_.destroy_window(kIdBase | wid);
        wins_.clear();
        desktop_apps_.clear();
        menubar_pid_ = 0;
        pid_offset_.clear();
        host_fullscreen_.clear();
    }
}

void WindowStreamer::show_desktop() {
    desktop_hidden_.store(false);
    if (!desktop_mode_.load() || gpu_desktop_.load()) return;
    std::lock_guard<std::mutex> lk(mu_);
    apply_desktop_window(!watching_.load());
}

std::set<std::string> WindowStreamer::desktop_app_names() const {
    std::lock_guard<std::mutex> lk(mu_);
    return whole_desktop() ? desktop_apps_ : std::set<std::string>{};
}

void WindowStreamer::apply_guest_desktop_profile(bool on) {
    // Desktop mode shows macOS as a Mac does: the Dock (rootless mode hides it for good, so it
    // stays out of cropped app windows) and the icons on the desktop. Dock and Finder restart
    // only when something changed. /Library/WSM/desktop-mode tells wsm-trim.sh to leave them.
    // Only WSM's own hiding (a delay of a day) is undone: a Dock the user hides for a moment's delay
    // was shown again at every start. Their settings wait in com.wsm.dock while app windows are used.
    const std::string cmd = on
        ? "sudo -n mkdir -p /Library/WSM; sudo -n touch /Library/WSM/desktop-mode; d=0; f=0; "
          "if [ \"$(defaults read com.apple.dock autohide-delay 2>/dev/null)\" = 86400 ]; then "
          "[ \"$(defaults read com.wsm.dock autohide 2>/dev/null)\" = 1 ] && h=true || h=false; defaults write com.apple.dock autohide -bool $h; "
          "for k in autohide-delay autohide-time-modifier; do v=$(defaults read com.wsm.dock $k 2>/dev/null) && "
          "defaults write com.apple.dock $k -float $v || defaults delete com.apple.dock $k 2>/dev/null; done; d=1; fi; "
          "if [ \"$(defaults read com.apple.finder CreateDesktop 2>/dev/null)\" != 1 ]; then "
          "defaults write com.apple.finder CreateDesktop -bool true; f=1; fi; "
          "[ $d = 1 ] && killall Dock 2>/dev/null; [ $f = 1 ] && killall Finder 2>/dev/null; true"
        : "sudo -n rm -f /Library/WSM/desktop-mode; d=0; f=0; "
          "if [ \"$(defaults read com.apple.dock autohide 2>/dev/null)\" != 1 ] || "
          "[ \"$(defaults read com.apple.dock autohide-delay 2>/dev/null)\" != 86400 ]; then "
          "for k in autohide autohide-delay autohide-time-modifier; do v=$(defaults read com.apple.dock $k 2>/dev/null) && "
          "defaults write com.wsm.dock $k -float $v || defaults delete com.wsm.dock $k 2>/dev/null; done; "
          "defaults write com.apple.dock autohide -bool true; defaults write com.apple.dock autohide-delay -float 86400; "
          "defaults write com.apple.dock autohide-time-modifier -float 0; d=1; fi; "
          "if [ \"$(defaults read com.apple.finder CreateDesktop 2>/dev/null)\" != 0 ]; then "
          "defaults write com.apple.finder CreateDesktop -bool false; f=1; fi; "
          "[ $d = 1 ] && killall Dock 2>/dev/null; [ $f = 1 ] && killall Finder 2>/dev/null; true";
    quick(cmd, nullptr, 15000, false);
}

// Caller holds mu_.
void WindowStreamer::apply_desktop_window(bool disconnected) {
    for (auto it = wins_.begin(); it != wins_.end();) {
        if (it->first == kDesktopWid) { ++it; continue; }
        compositor_.destroy_window(kIdBase | it->first);
        it = wins_.erase(it);
    }
    menubar_pid_ = 0;
    if (disconnected || desktop_hidden_.load()) {
        if (wins_.erase(kDesktopWid)) compositor_.destroy_window(kIdBase | kDesktopWid);
        return;
    }
    const bool fresh = !wins_.count(kDesktopWid);
    GuestWin& g = wins_[kDesktopWid];
    if (!fresh && g.w == screen_w_ && g.h == screen_h_) return;
    g.wid = kDesktopWid; g.layer = 0; g.x = 0; g.y = 0; g.w = screen_w_; g.h = screen_h_;
    g.owner = "macOS"; g.created = true; g.last_hash = 0; g.changed_ms = now_ms();
    // A normal Windows window (title bar, resizable, maximizable), first sized to show the Mac
    // screen at most 1:1 and at most 90 % of the work area, centred. The user sizes it from
    // then on; the screen is scaled to fit. Bounds are in points (the compositor's UI scale).
    const float k = compositor_.ui_scale();
    const WorkArea wa = work_area();
#ifdef _WIN32
    RECT frame{0, 0, 0, 0};
    AdjustWindowRectEx(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0);
    const double extra_w = (frame.right - frame.left) / k, extra_h = (frame.bottom - frame.top) / k;
#else
    const double extra_w = 0, extra_h = 0;   // the bounds are the picture's; the desktop adds its title bar
#endif
    const double aw = (wa.right - wa.left) / k * 0.9 - extra_w, ah = (wa.bottom - wa.top) / k * 0.9 - extra_h;
    const double f = std::min({1.0, aw / std::max(1, screen_w_), ah / std::max(1, screen_h_)});
    const int w = static_cast<int>(screen_w_ * f + extra_w), h = static_cast<int>(screen_h_ * f + extra_h);
    proto::WindowDescriptor d{};
    d.window_id = kIdBase | kDesktopWid;
    d.style_flags = 1u << 7;   // desktop: whole screen, scaled to fit
    d.bounds = {static_cast<int>(wa.left / k + ((wa.right - wa.left) / k - w) / 2),
                static_cast<int>(wa.top / k + ((wa.bottom - wa.top) / k - h) / 2), w, h};
    d.visible = 1;
    compositor_.create_or_update_window(d, "macOS (WSM)");
}

WindowStreamer::~WindowStreamer() { stop(); }

std::string WindowStreamer::ssh_base() const {
    return ssh_tool_command("ssh") + " -i " + quote_arg(ssh_private_key_path(root_)) +
           " -p " + std::to_string(runtime_ssh_port(root_)) + " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=" + platform::kNullDevice + " -o LogLevel=ERROR"
           " -o ConnectTimeout=10 -o ServerAliveInterval=10 -o ServerAliveCountMax=3 wsm@127.0.0.1 ";
}

#ifdef _WIN32   // the Linux host's guest_exec, scp, quick and kick are in linux/window_streamer_linux.cpp
int WindowStreamer::guest_exec(const std::string& command, std::string* out, uint32_t timeout_ms,
                               const std::function<void(const std::string&)>& on_line) const {
    last_activity_ms_.store(now_ms());
    struct Touch { std::atomic<int64_t>& t; ~Touch() { t.store(now_ms()); } } touch{last_activity_ms_};
    Proc p;
    if (!spawn(ssh_base() + quote_arg(command), p)) return -1;
    size_t fed = 0;
    auto feed = [&](std::string& b) {
        if (!on_line) return;
        size_t pos;
        while ((pos = b.find('\n', fed)) != std::string::npos) {
            std::string line = b.substr(fed, pos - fed);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            on_line(line);
            fed = pos + 1;
        }
    };
    CloseHandle(p.in_w); p.in_w = nullptr;
    std::string buf;
    char tmp[4096];
    DWORD n = 0;
    int64_t deadline = now_ms() + timeout_ms;
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(p.out_r, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            if (ReadFile(p.out_r, tmp, sizeof(tmp), &n, nullptr) && n > 0) { buf.append(tmp, n); feed(buf); }
            continue;
        }
        if (WaitForSingleObject(p.process, 30) == WAIT_OBJECT_0) {
            while (PeekNamedPipe(p.out_r, nullptr, 0, nullptr, &avail, nullptr) && avail > 0 &&
                   ReadFile(p.out_r, tmp, sizeof(tmp), &n, nullptr) && n > 0) buf.append(tmp, n);
            buf += "\n";
            feed(buf);
            buf.pop_back();
            break;
        }
        if (now_ms() > deadline) { TerminateProcess(p.process, 255); break; }
    }
    DWORD code = 255;
    GetExitCodeProcess(p.process, &code);
    close_proc(p);
    if (out) *out = buf;
    return static_cast<int>(code);
}

int WindowStreamer::scp(const std::string& from, const std::string& to, uint32_t timeout_ms) const {
    std::string cmd = ssh_tool_command("scp") + " -q -i " +
                      quote_arg(ssh_private_key_path(root_)) +
                      " -P " + std::to_string(runtime_ssh_port(root_)) + " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL"
                      " -o LogLevel=ERROR -o ConnectTimeout=10 " + quote_arg(from) + " " + quote_arg(to);
    Proc p;
    if (!spawn(cmd, p)) return -1;
    CloseHandle(p.in_w); p.in_w = nullptr;
    char tmp[1024]; DWORD n = 0, avail = 0;
    int64_t deadline = now_ms() + timeout_ms;
    while (WaitForSingleObject(p.process, 50) != WAIT_OBJECT_0) {
        while (PeekNamedPipe(p.out_r, nullptr, 0, nullptr, &avail, nullptr) && avail > 0 &&
               ReadFile(p.out_r, tmp, sizeof(tmp), &n, nullptr) && n > 0) {}
        if (now_ms() > deadline) { TerminateProcess(p.process, 255); break; }
    }
    DWORD code = 255;
    GetExitCodeProcess(p.process, &code);
    close_proc(p);
    return static_cast<int>(code);
}
#endif

bool WindowStreamer::copy_to_guest(const std::string& local, const std::string& remote_rel) const {
    return scp(local, "wsm@127.0.0.1:" + remote_rel, 120 * 60 * 1000) == 0;   // a 12 GB Xcode archive on a slow disk
}

bool WindowStreamer::copy_from_guest(const std::string& remote, const std::string& local) const {
    return scp("wsm@127.0.0.1:" + remote, local, 120000) == 0;
}

#ifdef _WIN32
void WindowStreamer::kick() {
    kick_watch_.store(true);
    if (watch_proc_) TerminateProcess(static_cast<HANDLE>(watch_proc_), 0);
}

// One SSH session kept open with a shell on the other end: commands run in milliseconds
// instead of paying for a new SSH connection (~1 s) each time.
int WindowStreamer::quick(const std::string& command, std::string* out, uint32_t timeout_ms, bool counts_as_activity) {
    if (counts_as_activity) last_activity_ms_.store(now_ms());
    std::lock_guard<std::mutex> lk(sh_mu_);
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!sh_proc_ || WaitForSingleObject(static_cast<HANDLE>(sh_proc_), 0) == WAIT_OBJECT_0) {
            if (sh_proc_) { CloseHandle(static_cast<HANDLE>(sh_in_)); CloseHandle(static_cast<HANDLE>(sh_out_)); CloseHandle(static_cast<HANDLE>(sh_proc_)); }
            sh_proc_ = sh_in_ = sh_out_ = nullptr;
            Proc p;
            if (!spawn(ssh_base() + quote_arg("exec /bin/zsh -s"), p)) return -1;
            sh_proc_ = p.process; sh_in_ = p.in_w; sh_out_ = p.out_r;
        }
        std::string line = command + " 2>&1; echo \"__WSM_RC__ $?\"\n";
        DWORD wr = 0;
        if (!WriteFile(static_cast<HANDLE>(sh_in_), line.data(), static_cast<DWORD>(line.size()), &wr, nullptr)) {
            TerminateProcess(static_cast<HANDLE>(sh_proc_), 0);
            continue;
        }
        std::string buf;
        char tmp[4096]; DWORD n = 0, avail = 0;
        int64_t deadline = now_ms() + timeout_ms;
        for (;;) {
            size_t m = buf.find("__WSM_RC__ ");
            if (m != std::string::npos && buf.find('\n', m) != std::string::npos) {
                int rc = std::atoi(buf.c_str() + m + 11);
                if (out) *out = buf.substr(0, m);
                if (counts_as_activity) last_activity_ms_.store(now_ms());
                return rc;
            }
            if (PeekNamedPipe(static_cast<HANDLE>(sh_out_), nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                if (ReadFile(static_cast<HANDLE>(sh_out_), tmp, sizeof(tmp), &n, nullptr) && n > 0) buf.append(tmp, n);
                continue;
            }
            if (WaitForSingleObject(static_cast<HANDLE>(sh_proc_), 5) == WAIT_OBJECT_0) break;  // shell died
            if (now_ms() > deadline) {                                                   // stuck: start over
                TerminateProcess(static_cast<HANDLE>(sh_proc_), 0);
                return -1;
            }
        }
    }
    return -1;
}

void WindowStreamer::background(std::function<void()> job) { std::thread(std::move(job)).detach(); }
#endif

void WindowStreamer::set_guest_clipboard(const std::string& text) {
    if (text.empty() || text.size() > 1000000 || !watching_.load()) return;
    {
        std::lock_guard<std::mutex> lk(clip_mu_);
        if (text == last_clip_) return;                            // came from the guest
        last_clip_ = text;
    }
    background([this, text] {
        quick("printf %s '" + b64_encode(text) + "' | base64 -D | LANG=en_US.UTF-8 pbcopy", nullptr, 15000);
    });
}

void WindowStreamer::set_host_keyboard(const std::string& name) {
    {
        std::lock_guard<std::mutex> lk(keyboard_mu_);
        host_keyboard_ = name;
    }
    background([this] { sync_guest_keyboard(); });
}

void WindowStreamer::sync_guest_keyboard() {
    if (!watching_.load()) return;   // the watcher calls again once macOS is up
    std::lock_guard<std::mutex> turn(keyboard_sync_mu_);
    std::string name;
    {
        std::lock_guard<std::mutex> lk(keyboard_mu_);
        name = host_keyboard_;       // the latest one, however many changes are waiting here
    }
    if (const std::string command = guest_keyboard_command(name); !command.empty() && guest_exec(command, nullptr, 20000) != 0)
        wsm::core::LogTo(root_, "window-stream.log", wsm::core::LogLevel::Warn, "windows") << "macOS didn't take the keyboard layout \"" << name << "\"\n";
}

// The user asked for this app: its windows may show now (also when it was started hidden).
void WindowStreamer::expect_app(const std::string& app) {
    desktop_hidden_.store(false);   // desktop mode: a closed desktop window comes back with the app
    std::lock_guard<std::mutex> lk(mu_);
    if (hidden_bundle_ == app) hidden_bundle_.clear();
    bool visible = false;
    for (const auto& [wid, window] : wins_)
        if (window.bundle == app || window.owner == app ||
            (app.find('/') != std::string::npos && guest_app_name(app) == window.owner)) visible = true;
    if (!visible) pending_launches_[app] = now_ms();
}

bool WindowStreamer::launch_app(const std::string& app, std::string& err, const std::string& bundle_path) {
    bool has_window = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [wid, window] : wins_) if (window.bundle == app) has_window = true;
    }
    auto cmd = app_launch_command(app, bundle_path, has_window);
    int timeout_ms = 30000;
    if (app == "com.apple.dt.Xcode") {
        // Xcode's first launch (also after each update) installs system components and asks for
        // an administrator password in a dialog. The runtime account has passwordless sudo, so
        // do it here first (0.2 s check; ~30 s once), and Xcode opens straight to its window.
        cmd = "xcodebuild -checkFirstLaunchStatus >/dev/null 2>&1 || { sudo -n xcodebuild -license accept; sudo -n xcodebuild -runFirstLaunch; } >/dev/null 2>&1; " + cmd;
        timeout_ms = 300000;
    }
    expect_app(app);
    std::string out;
    int rc = quick(cmd, &out, timeout_ms);
    if (rc != 0) {
        { std::lock_guard<std::mutex> lock(mu_); pending_launches_.erase(app); }
        err = out.empty() ? ("exit " + std::to_string(rc)) : out; return false;
    }
    last_input_ms_.store(now_ms());
    if (app.find('/') == std::string::npos && app.find('.') != std::string::npos) remember_recent(app);
    return true;
}

void WindowStreamer::remember_recent(const std::string& id) {
    std::lock_guard<std::mutex> lk(recent_mu_);
    const std::string path = root_ + np("\\runtime\\config\\recent-apps.txt");
    std::vector<std::string> ids{id};
    std::ifstream in(path);
    for (std::string l; std::getline(in, l) && ids.size() < 6;)
        if (!l.empty() && l != id) ids.push_back(l);
    in.close();
    std::ofstream o(path, std::ios::trunc);
    for (auto& x : ids) o << x << "\n";
}

void WindowStreamer::set_share(const std::string& url, bool on) {
    {
        std::lock_guard<std::mutex> lk(share_mu_);
        share_url_ = url;
        share_on_ = on;
    }
    if (watching_.load()) background([this] { mount_share(); });
}

namespace {
std::string utf8_of(const std::filesystem::path& p) {
    const auto u = p.u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

// The folder in the Mac home the host's files are mounted at, also in the names of the links there.
#ifdef _WIN32
#define WSM_SHARE "Windows"
#else
#define WSM_SHARE "Linux"
#endif

#ifdef _WIN32
std::string utf8_of(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// C:\Users\x\file.txt -> $HOME/Windows/C/Users/x/file.txt (as the WebDAV share mounts it).
// Empty for paths the share doesn't cover (\\server\share, \\?\ forms).
std::string guest_path_of_windows(const std::wstring& path) {
    if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return {};
    const wchar_t drive = static_cast<wchar_t>(towupper(path[0]));
    if (drive < L'A' || drive > L'Z') return {};
    std::wstring rest = path.substr(3);
    for (auto& c : rest) if (c == L'\\') c = L'/';
    while (!rest.empty() && rest.back() == L'/') rest.pop_back();
    return "$HOME/Windows/" + std::string(1, static_cast<char>(drive)) + (rest.empty() ? "" : "/" + utf8_of(rest));
}
std::string guest_path_of_host(const std::filesystem::path& path) { return guest_path_of_windows(path.wstring()); }
#else
// ~/Documents/a.txt -> $HOME/Linux/Home/Documents/a.txt (as the WebDAV share mounts it). Empty for
// paths the share doesn't cover.
std::string guest_path_of_host(const std::filesystem::path& path) {
    std::string rel = webdav_guest_path(path);
    while (!rel.empty() && rel.front() == '/') rel.erase(0, 1);
    while (!rel.empty() && rel.back() == '/') rel.pop_back();
    return rel.empty() ? std::string() : "$HOME/" WSM_SHARE "/" + rel;
}
#endif

// A double-quoted zsh word that keeps $HOME live and everything else literal.
std::string dq_home(const std::string& p) {
    std::string o = "\"";
    for (size_t i = 0; i < p.size(); ++i) {
        const char c = p[i];
        if (c == '$' && p.compare(i, 5, "$HOME") == 0) { o += "$HOME"; i += 4; continue; }
        if (c == '"' || c == '\\' || c == '$' || c == '`') o += '\\';
        o += c;
    }
    return o + "\"";
}

// A file's name for its copy in ~/FromLinux, which scp's far side and a shell see. Empty = none.
std::string guest_file_name(const std::filesystem::path& path) {
    std::string safe;
    for (char c : utf8_of(path.filename())) {
        const auto u = static_cast<unsigned char>(c);
        safe += (u >= 0x80 || std::isalnum(u) || c == '.' || c == '-' || c == '_') ? c : '_';
    }
    return safe.empty() || safe[0] == '-' ? std::string() : safe;
}

#ifdef _WIN32
std::string known_folder_guest(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::string out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) out = guest_path_of_windows(p);
    CoTaskMemFree(p);
    return out;
}
#else
std::string known_folder_guest(const char* xdg_name) {
    const auto dir = platform::user_dir(xdg_name);
    // user_dir answers the home folder for one that isn't there: no link then.
    return dir == platform::home_dir() ? std::string() : guest_path_of_host(dir);
}
#endif
} // namespace

void WindowStreamer::reveal_windows_drives() {
    mount_share();
    quick("mkdir -p ~/" WSM_SHARE "; open ~/" WSM_SHARE, nullptr, 15000);
}

#ifndef _WIN32
void WindowStreamer::open_dropped_files(uint64_t host_window_id, const std::vector<std::filesystem::path>& paths) {
    GuestWin g;
    if (!lookup(host_window_id, g) || paths.empty()) return;
    background([this, bundle = g.bundle, paths] {
        if (const std::string problem = open_files(bundle, paths); !problem.empty())
            wsm::core::log_event(root_, wsm::core::LogLevel::Warn, "drop", problem);
    });
}

std::string WindowStreamer::open_files(const std::string& bundle, const std::vector<std::filesystem::path>& paths) {
    for (char c : bundle)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_')) return "This app has no usable name in macOS.";
    bool share_on;
    { std::lock_guard<std::mutex> lk(share_mu_); share_on = share_on_ && !share_url_.empty(); }
    if (share_on) mount_share();
    std::string args;
    for (const auto& path : paths) {
        std::error_code ec;
        std::string guest = share_on ? guest_path_of_host(path) : std::string();
        if (!guest.empty()) {
            if (const std::string problem = shared_file_problem(dq_home(guest)); !problem.empty()) return problem;
        } else if (std::filesystem::is_regular_file(path, ec)) {
            const std::string name = guest_file_name(path);
            if (name.empty()) return "macOS can't use this file's name: " + path.filename().string();
            const std::string copy = dq_home("$HOME/FromLinux/" + name);
            // Locked: changes saved to a copy would look like changes to the file itself.
            if (quick("mkdir -p ~/FromLinux && rm -f " + copy, nullptr, 15000) != 0 || !copy_to_guest(path.string(), "FromLinux/" + name) ||
                quick("chmod a-w " + copy, nullptr, 15000) != 0)
                return "The file couldn't be copied into macOS: " + path.string();
            guest = "$HOME/FromLinux/" + name;
        } else {
            return "macOS doesn't see this folder: " + path.string();
        }
        args += " " + dq_home(guest);
    }
    if (args.empty()) return {};
    std::string out;
    // Finder: show the items; any other app: open them with it.
    const std::string open = bundle == "com.apple.finder" ? "open -R" : bundle.empty() ? "open" : "open -b " + bundle;
    if (!bundle.empty()) expect_app(bundle);
    if (quick(open + args, &out, 60000) == 0) return {};
    { std::lock_guard<std::mutex> lk(mu_); pending_launches_.erase(bundle); }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return "macOS couldn't open the file" + (out.empty() ? "." : ": " + out);
}

// macOS keeps network volumes, which the share is one of, from what comes over SSH until the user
// allows it: the app would then say "You don't have permission". Plain reads are refused without a
// question; AppleScript's "read" puts it. `file` is quoted already.
std::string WindowStreamer::shared_file_problem(const std::string& file) {
    const std::string read = "( if [ -d " + file + " ]; then ls " + file + "; else head -c 1 " + file + "; fi 2>&1 >/dev/null )";
    std::string out;
    if (quick(read, &out, 20000) == 0) return {};
    if (out.find("not permitted") != std::string::npos) {
        const int asked = guest_exec("osascript -e 'on run a' -e 'read (POSIX file (item 1 of a)) for 1' -e 'end run' " + file, nullptr, 5 * 60 * 1000);
        if (quick(read, &out, 20000) == 0) return {};
        if (asked == 255)   // no answer in that time: the question is still there
            return "macOS is asking whether sshd-keygen-wrapper (WSM) may access files on a network volume: your shared folders. "
                   "Choose Allow there, then open the file again.";
        if (out.find("not permitted") != std::string::npos)
            return "macOS doesn't let WSM use your shared folders. In the Mac, open System Settings > Privacy & Security > "
                   "Files & Folders and turn on Network Volumes for sshd-keygen-wrapper.";
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return "macOS couldn't read the file" + (out.empty() ? "." : ": " + out);
}
#else
void WindowStreamer::open_dropped_files(uint64_t host_window_id, const std::vector<std::filesystem::path>& paths) {
    GuestWin g;
    if (!lookup(host_window_id, g) || paths.empty()) return;
    bool share_on;
    { std::lock_guard<std::mutex> lk(share_mu_); share_on = share_on_ && !share_url_.empty(); }
    const std::string bundle = g.bundle;
    std::vector<std::filesystem::path> list = paths;
    background([this, bundle, list, share_on] {
        if (share_on) mount_share();
        std::string args;
        for (const auto& w : list) {
            std::string guest = share_on ? guest_path_of_host(w) : std::string();
            if (guest.empty()) {
                // Not on a shared drive: copy it into the runtime first.
                std::string safe;
                for (char c : utf8_of(w.filename())) safe += (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_') ? c : '_';
                std::error_code dir_ec;
                if (safe.empty() || std::filesystem::is_directory(w, dir_ec)) continue;
                quick("mkdir -p ~/Downloads/WSM", nullptr, 10000);
                std::string local;
                try { local = w.string(); } catch (...) { continue; }   // not representable in the ANSI code page
                if (!copy_to_guest(local, "Downloads/WSM/" + safe)) continue;
                guest = "$HOME/Downloads/WSM/" + safe;
            }
            args += " " + dq_home(guest);
        }
        if (args.empty()) return;
        bool ok_bundle = !bundle.empty();
        for (char c : bundle) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_')) ok_bundle = false;
        // Finder: show the items; any other app: open them with it.
        if (ok_bundle && bundle == "com.apple.finder") quick("open -R" + args, nullptr, 20000);
        else if (ok_bundle) quick("open -b " + bundle + args, nullptr, 20000);
        else quick("open" + args, nullptr, 20000);
    });
}
#endif

void WindowStreamer::drop_on_desktop(std::vector<std::filesystem::path> paths) {
    background([this, paths = std::move(paths)] {
        // Not ~/Desktop or ~/Downloads: macOS keeps those from everything that comes over SSH.
        quick("mkdir -p ~/FromLinux", nullptr, 10000);
        std::string show, open;
        for (const auto& path : paths) {
            std::error_code ec;
            std::string guest;
            if (std::filesystem::is_directory(path, ec)) {   // where it is, in the shared folder
                mount_share();
                guest = guest_path_of_host(path);
            } else if (std::filesystem::is_regular_file(path, ec)) {
                const std::string safe = guest_file_name(path);
                if (safe.empty() || !copy_to_guest(path.string(), "FromLinux/" + safe)) {
                    wsm::core::LogTo(root_, "runtime.log", wsm::core::LogLevel::Warn, "drop") << "a dropped file couldn't be copied into macOS";
                    continue;
                }
                guest = "$HOME/FromLinux/" + safe;
            }
            if (guest.empty()) continue;
            std::string ext = path.extension().string();
            for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            (ext == ".dmg" || ext == ".pkg" || ext == ".mpkg" ? open : show) += " " + dq_home(guest);
        }
        if (!show.empty()) quick("open -R" + show, nullptr, 20000);
        if (!open.empty()) quick("open" + open, nullptr, 60000);
    });
}

void WindowStreamer::mount_share() {
    std::string url;
    bool on;
    {
        std::lock_guard<std::mutex> lk(share_mu_);
        url = share_url_;
        on = share_on_;
    }
    if (url.empty()) return;
    for (char c : url) if (c == '\'' || c == '"' || c == '\\') return;
    // macOS's own WebDAV client; -S: never show a dialog. Read-write because the server speaks
    // WebDAV class 2 (locks).
    if (on) {
        quick("mkdir -p ~/" WSM_SHARE "; mount | grep -q \" on $HOME/" WSM_SHARE " \" || /sbin/mount_webdav -S -v " WSM_SHARE " '" + url +
              "' ~/" WSM_SHARE, nullptr, 30000);
        // Your Windows Desktop, Documents and Downloads next to the Mac ones: links in the home
        // folder and in Finder's sidebar, and Save dialogs start in Windows Documents once, so
        // a document saved from a Mac app is simply in Documents on Windows.
#ifdef _WIN32
        const std::string desk = known_folder_guest(FOLDERID_Desktop);
        const std::string docs = known_folder_guest(FOLDERID_Documents);
        const std::string down = known_folder_guest(FOLDERID_Downloads);
        const std::string done = "~/Library/Caches/WSM/.finder-sidebar";
#else
        const std::string desk = known_folder_guest("DESKTOP");
        const std::string docs = known_folder_guest("DOCUMENTS");
        const std::string down = known_folder_guest("DOWNLOAD");
        // Its own mark: a runtime brought over from Windows already has the other one.
        const std::string done = "~/Library/Caches/WSM/.finder-sidebar-linux";
#endif
        std::string cmd = "mount | grep -q \" on $HOME/" WSM_SHARE " \" || exit 0; ";
        const std::pair<const char*, std::string> links[] = {{WSM_SHARE " Desktop", desk}, {WSM_SHARE " Documents", docs}, {WSM_SHARE " Downloads", down}};
        for (const auto& [name, target] : links) {
            if (target.empty()) continue;
            cmd += "[ -d " + dq_home(target) + " ] && ln -sfn " + dq_home(target) + " \"$HOME/" + name + "\"; ";
        }
        cmd += "if [ ! -e " + done + " ]; then "
               "for f in \"$HOME/" WSM_SHARE "\" \"$HOME/" WSM_SHARE " Desktop\" \"$HOME/" WSM_SHARE " Documents\" \"$HOME/" WSM_SHARE " Downloads\"; do "
               "[ -e \"$f\" ] && /usr/bin/sfltool add-item com.apple.LSSharedFileList.FavoriteItems \"file://$f/\" >/dev/null 2>&1; done; "
               "[ -d \"$HOME/" WSM_SHARE " Documents\" ] && defaults write -g NSNavLastRootDirectory -string \"$HOME/" WSM_SHARE " Documents\"; "
               "mkdir -p ~/Library/Caches/WSM && touch " + done + "; fi; true";
        quick(cmd, nullptr, 30000);
    } else
        quick("mount | grep -q \" on $HOME/" WSM_SHARE " \" && umount ~/" WSM_SHARE "; true", nullptr, 30000);
}

// Icons for the "System Apps" folder (Finder, Calculator, ...), rendered inside macOS once and
// unpacked to runtime\apps\icons\system\<bundle id>.png. Without them the folder showed
// letters until each app had been opened once (#141).
void WindowStreamer::fetch_system_icons() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string dir = root_ + np("\\runtime\\apps\\icons\\system");
    if (fs::exists(dir + np("\\complete"), ec)) return;
    if (!copy_to_guest(wsm::core::wsm_asset(root_, "src/wsm-guest/agent/wsm-system-icons.sh"), "Library/Caches/WSM/wsm-system-icons.sh")) return;
    std::string out;
    if (guest_exec("zsh ~/Library/Caches/WSM/wsm-system-icons.sh ~/Library/Caches/WSM/system-icons.tar", &out, 11 * 60 * 1000) != 0) return;
    int done = 0, total = 0;
    const auto at = out.find("ICONS ");
    if (at == std::string::npos || std::sscanf(out.c_str() + at + 6, "%d %d", &done, &total) < 1 || done <= 0) return;
    fs::create_directories(dir, ec);
    const std::string tar = dir + np("\\system-icons.tar");
    if (!copy_from_guest("Library/Caches/WSM/system-icons.tar", tar)) return;
#ifdef _WIN32
    std::wstring cmd = L"C:\\Windows\\System32\\tar.exe -xf \"" + fs::path(tar).wstring() + L"\" -C \"" + fs::path(dir).wstring() + L"\"";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 60000);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
#else
    platform::RunOptions unpack;
    unpack.spawn.argv = {"tar", "-xf", tar, "-C", dir};
    unpack.timeout_ms = 60000;
    unpack.cancelled = [this] { return stopping_.load(); };
    if (platform::run(unpack).code != 0) { fs::remove(tar, ec); return; }   // tried again next start
#endif
    fs::remove(tar, ec);
    // A few bundles have no identifier; a slow first run that stopped early is retried next start.
    if (total > 0 && done + 3 >= total) std::ofstream(dir + np("\\complete")) << done << "\n";
}

std::string WindowStreamer::check_app(const std::string& bundle_path) {
    // Opened, but no window came (#155): ask macOS why. "CHECK <reason> <detail>", or empty.
    if (bundle_path.empty() || bundle_path.find('\'') != std::string::npos) return {};
    if (!copy_to_guest(wsm::core::wsm_asset(root_, "src/wsm-guest/agent/wsm-app-check.sh"), "Library/Caches/WSM/wsm-app-check.sh")) return {};
    std::string out;
    guest_exec("zsh ~/Library/Caches/WSM/wsm-app-check.sh '" + bundle_path + "'", &out, 30000);
    const auto at = out.find("CHECK ");
    if (at == std::string::npos) return {};
    auto end = out.find('\n', at);
    return out.substr(at + 6, end == std::string::npos ? std::string::npos : end - at - 6);
}

void WindowStreamer::tune_simulators() {
    // A Simulator window appeared: make its booted devices lighter (wsm-sim-tune.sh, once per
    // device). The window shows while a device is still booting (a first boot takes minutes):
    // tried again every 30 s while the script reports one booting, for up to 15 minutes.
    const int64_t now = now_ms();
    if (now - sim_tune_ms_.load() < 20000) return;
    sim_tune_ms_.store(now);
    background([this] {
        if (!copy_to_guest(wsm::core::wsm_asset(root_, "src/wsm-guest/agent/wsm-sim-tune.sh"), "Library/Caches/WSM/wsm-sim-tune.sh")) return;
        for (int round = 0; round < 30; ++round) {
            for (int i = 0; i < (round ? 30 : 5) && running_.load(); ++i) sleep_ms(1000);
            if (!running_.load()) return;
            std::string out;
            guest_exec("zsh ~/Library/Caches/WSM/wsm-sim-tune.sh", &out, 120000);
            if (out.find("BOOTING") == std::string::npos) return;
        }
    });
}

void WindowStreamer::prewarm_apps() {
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lk(recent_mu_);
        std::ifstream in(root_ + np("\\runtime\\config\\recent-apps.txt"));
        for (std::string l; std::getline(in, l) && ids.size() < 3;) {
            bool ok = !l.empty() && l.size() < 200;
            for (char c : l) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_')) ok = false;
            if (ok) ids.push_back(l);
        }
    }
    if (ids.empty()) return;
    // Warm only each recent app's main executable binary (never recursively catting thousands of
    // .lproj/resource files, which saturated slow disks and caused -1712 launch timeouts), and
    // never spawn a hidden instance that can race with a user click and mask its window.
    std::string list;
    for (auto& id : ids) list += " " + id;
    background([this, list] {
        for (int i = 0; i < 15 && running_.load(); ++i) sleep_ms(1000);
        if (!running_.load() || !watching_.load()) return;
        quick("( ( for id in" + list + "; do "
              "p=$(osascript -l JavaScript -e \"ObjC.import('AppKit'); $.NSWorkspace.sharedWorkspace.URLForApplicationWithBundleIdentifier('$id').path.js\" 2>/dev/null); "
              "[[ -n $p && -d \"$p/Contents/MacOS\" ]] && taskpolicy -b find \"$p/Contents/MacOS\" -maxdepth 1 -type f -size -96M -exec cat {} + >/dev/null 2>&1; "
              "done ) </dev/null &>/dev/null & )", nullptr, 15000);
    });
}

void WindowStreamer::start() {
    if (running_.exchange(true)) return;
    stopping_.store(false);
    // Never the throwing overload: with cache (or cache\tmp) a junction to a drive that is gone it
    // threw, and wsmd ended at every start before it could say why (#148).
    std::error_code dir_ec;
    std::filesystem::create_directories(root_ + np("\\cache\\tmp"), dir_ec);
    watch_thread_ = std::thread(&WindowStreamer::watch_loop, this);
    capture_thread_ = std::thread(&WindowStreamer::capture_loop, this);
    menubar_thread_ = std::thread(&WindowStreamer::menubar_loop, this);
    dump_thread_ = std::thread(&WindowStreamer::dump_loop, this);
    vnc_thread_ = std::thread(&WindowStreamer::vnc_loop, this);
    input_thread_ = std::thread(&WindowStreamer::input_loop, this);
    setup_thread_ = std::thread(&WindowStreamer::setup_assistant_loop, this);
}

void WindowStreamer::stop() {
#ifdef _WIN32
    if (!running_.exchange(false)) return;
    stopping_.store(true);
    if (watch_proc_) TerminateProcess(static_cast<HANDLE>(watch_proc_), 0);
    in_cv_.notify_all();
    if (vnc_sock_ != static_cast<uintptr_t>(INVALID_SOCKET)) closesocket(static_cast<SOCKET>(vnc_sock_));
    if (sh_proc_) TerminateProcess(static_cast<HANDLE>(sh_proc_), 0);
#else
    const bool was_running = running_.exchange(false);
    end_commands();
    if (!was_running) { wait_for_jobs(); return; }   // commands also run before start()
    in_cv_.notify_all();
#endif
    if (vnc_thread_.joinable()) vnc_thread_.join();
    if (watch_thread_.joinable()) watch_thread_.join();
    if (capture_thread_.joinable()) capture_thread_.join();
    if (menubar_thread_.joinable()) menubar_thread_.join();
    dump_cv_.notify_all();
    if (dump_thread_.joinable()) dump_thread_.join();
    if (input_thread_.joinable()) input_thread_.join();
    if (setup_thread_.joinable()) setup_thread_.join();
#ifndef _WIN32
    wait_for_jobs();
    vnc_live_.store(false);
    watching_.store(false);
    std::lock_guard<std::mutex> lk(mu_);
    place_req_.clear();
    place_busy_ = false;
#endif
}

std::string WindowStreamer::debug_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::ostringstream o;
    o << "[";
    bool first = true;
    for (auto& [wid, g] : wins_) {
        o << (first ? "" : ",") << "{\"wid\":" << wid << ",\"pid\":" << g.pid << ",\"layer\":" << g.layer << ",\"z\":" << g.z
          << ",\"x\":" << g.x << ",\"y\":" << g.y << ",\"w\":" << g.w << ",\"h\":" << g.h << ",\"missing\":" << g.missing << ",\"covered\":" << g.covered_rects
          << ",\"menu\":" << (g.menubar_child ? 1 : 0) << ",\"trim\":" << g.trim_l << ",\"bundle\":\"" << g.bundle << "\",\"identity_sent\":" << (g.created ? "true" : "false") << "}";
        first = false;
    }
    o << "]";
    return o.str();
}

bool WindowStreamer::debug_dump_frame(uint32_t wid, const std::string& path) {
    std::lock_guard<std::mutex> lk(frame_mu_);
    auto it = frames_by_win_.find(wid);
    if (it == frames_by_win_.end() || it->second.px.empty()) return false;
    const Frame& f = it->second;
#ifdef _WIN32
    BITMAPFILEHEADER bf{}; BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(bi); bi.biWidth = f.w; bi.biHeight = -f.h; bi.biPlanes = 1; bi.biBitCount = 32;
    bf.bfType = 0x4D42; bf.bfOffBits = sizeof(bf) + sizeof(bi);
    bf.bfSize = bf.bfOffBits + static_cast<DWORD>(f.px.size());
    std::ofstream o(path, std::ios::binary | std::ios::trunc);
    o.write(reinterpret_cast<const char*>(&bf), sizeof(bf));
    o.write(reinterpret_cast<const char*>(&bi), sizeof(bi));
#else
    // BITMAPFILEHEADER and BITMAPINFOHEADER: little-endian, 54 bytes, rows from the top.
    std::string head = "BM";
    auto put = [&](uint32_t v, int bytes) { for (int i = 0; i < bytes; ++i) head += static_cast<char>(v >> (8 * i)); };
    put(static_cast<uint32_t>(54 + f.px.size()), 4); put(0, 4); put(54, 4);
    put(40, 4); put(static_cast<uint32_t>(f.w), 4); put(static_cast<uint32_t>(-f.h), 4); put(1, 2); put(32, 2);
    head.resize(54, '\0');
    std::ofstream o(path, std::ios::binary | std::ios::trunc);
    o.write(head.data(), static_cast<std::streamsize>(head.size()));
#endif
    o.write(reinterpret_cast<const char*>(f.px.data()), static_cast<std::streamsize>(f.px.size()));
    return static_cast<bool>(o);
}

size_t WindowStreamer::window_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return wins_.size() - wins_.count(kMenuBarWid);   // WSM's menu bar strip is no app window
}

void WindowStreamer::watch_loop() {
    uint32_t recovered_updater = 0;
    while (running_.load()) {
        // Never connect over SSH, run wsm-trim/prewarm_apps, or mark the guest "watching" while
        // provisioning owns the runtime; doing so competes with UserAccountUpdater on first sign-in
        // and used to trigger wsmd's idle auto-pause right in the middle of 96% setup.
        std::error_code ec;
        if (std::filesystem::exists(root_ + np("\\runtime\\config\\setup-running"), ec) ||
            !std::filesystem::exists(root_ + np("\\runtime\\config\\runtime-ready.json"), ec)) {
            sleep_ms(2000);
            continue;
        }
        setup_detection_known_.store(false);
        std::string desktop;
        if (guest_exec(desktop_probe_command(), &desktop, 15000) != 0) { sleep_ms(2000); continue; }
        if (desktop.rfind("UAU ", 0) == 0) {
            std::istringstream probe(desktop.substr(4));
            uint32_t pid = 0; std::string elapsed;
            if (probe >> pid >> elapsed; pid && account_recovery_due(desktop_elapsed_seconds(elapsed)) && recovered_updater != pid) {
                recovered_updater = pid;
                wsm::core::LogTo(root_, "window-stream.log")
                    << "Recovering stalled runtime UserAccountUpdater pid " << pid << ", age " << elapsed << "\n";
                guest_exec(recover_runtime_account_command(pid), nullptr, 15000);
            }
            sleep_ms(2000); continue;
        }
        recovered_updater = 0;
        if (desktop.rfind("LOGIN ", 0) == 0) {
            // A set-up runtime at the login window: its session ended (a logout), and macOS logs
            // in automatically only at boot. Restart it, at most once every 10 minutes.
            static int64_t last_login_reboot = 0;
            const long age = desktop_elapsed_seconds(desktop.substr(6));
            // 2 minutes: automatic login happens within seconds of loginwindow starting, but a
            // slow boot (USB drive, load 100+) kept it at the login window for ~50 s once.
            // An emulated runtime (arm64 PCs, TCG) takes several minutes to get there: restarting
            // it at 2 minutes started its boot over (measured: still at loginwindow at 120 s).
            // macOS 27 signs in by itself too, but its first sign-in after a boot runs under Liberator's
            // translator: ~9 minutes on an SSD, ~27 on a hard disk. Restarting it at 2 minutes started
            // the boot over and over, so it never reached the desktop.
            static const long base_limit = wsm::core::runtime_emulated() ? 600 : 120;
            const long login_limit = macos27_runtime_at(root_) ? 1800 : base_limit;
            if (age >= login_limit && (last_login_reboot == 0 || now_ms() - last_login_reboot > 600000)) {
                last_login_reboot = now_ms();
                wsm::core::LogTo(root_, "window-stream.log", wsm::core::LogLevel::Warn, "windows")
                    << "Runtime at the login window for " << age << " s: restarting it to log in automatically\n";
                guest_exec("sync; sudo -n shutdown -r now", nullptr, 15000);
                sleep_ms(20000);
            }
            sleep_ms(2000); continue;
        }
        if (desktop != "READY\n" && desktop != "READY\r\n") { sleep_ms(2000); continue; }
        // SSH can answer during boot, before a GUI session exists. AppKit calls
        // can block indefinitely there; wait for this runtime user's console.
        const std::string reporter = "test \"$(stat -f %Su /dev/console)\" = wsm && exec osascript -l JavaScript -";
#ifdef _WIN32
        Proc p;
        if (!spawn(ssh_base() + quote_arg(reporter), p)) { sleep_ms(2000); continue; }
        watch_proc_ = p.process;
        DWORD wr = 0;
        WriteFile(p.in_w, kWindowScript, static_cast<DWORD>(std::strlen(kWindowScript)), &wr, nullptr);
        CloseHandle(p.in_w); p.in_w = nullptr;
#else
        const Child p = spawn_guest(reporter, watch_);
        if (!p) { sleep_ms(running_.load() ? 2000 : 0); continue; }
        p->write(kWindowScript, std::strlen(kWindowScript));
        p->close_stdin();
#endif

        std::string acc, last_list;
        bool handover = false;   // the reporter asked to be replaced ("R"): keep the windows
        char buf[8192];
        int64_t last_output = now_ms(); bool received_output = false;
        while (running_.load()) {
#ifdef _WIN32
            DWORD available = 0, n = 0;
            if (!PeekNamedPipe(p.out_r, nullptr, 0, nullptr, &available, nullptr)) break;
            if (!available) {
                if (WaitForSingleObject(p.process, 10) == WAIT_OBJECT_0) break;
                if (window_watcher_timed_out(now_ms() - last_output, received_output)) {
                    wsm::core::LogTo(root_, "window-stream.log", wsm::core::LogLevel::Warn, "windows") << "Window reporter stopped responding; reconnecting without restarting macOS\n";
                    break;
                }
                continue;
            }
            if (!ReadFile(p.out_r, buf, std::min<DWORD>(sizeof(buf), available), &n, nullptr) || !n) break;
#else
            const long n = p->read(buf, sizeof(buf), 100);
            if (n == 0) break;   // the session closed
            if (n < 0) {
                if (window_watcher_timed_out(now_ms() - last_output, received_output)) {
                    wsm::core::LogTo(root_, "window-stream.log", wsm::core::LogLevel::Warn, "windows") << "Window reporter stopped responding; reconnecting without restarting macOS\n";
                    break;
                }
                continue;
            }
#endif
            last_output = now_ms();
            acc.append(buf, static_cast<size_t>(n));
            size_t pos;
            while ((pos = acc.find('\n')) != std::string::npos) {
                std::string line = acc.substr(0, pos);
                acc.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                // Screen dimensions arrive before AppKit finishes its cold
                // start. Tight heartbeat deadlines apply only to the reporter
                // loop, not the initial framework loading on a hard disk.
                if (line == "K" || line.rfind("W ", 0) == 0) received_output = true;
                if (line == "R") { handover = true; continue; }
                if (line.rfind("S ", 0) == 0) {
                    int w = 0, h = 0, mh = 0;
                    const int got = std::sscanf(line.c_str() + 2, "%d %d %d", &w, &h, &mh);
                    if (got >= 2 && w > 0 && h > 0) {
                        std::lock_guard<std::mutex> lk(mu_);
                        screen_w_ = w; screen_h_ = h;
                        if (got >= 3 && mh >= 18 && mh <= 44) { reported_menubar_h_ = mh; menubar_h_ = mh; }
                    }
                    if (!watching_.exchange(true)) {
                        background([this] {
                            // The first SSH response can arrive before Setup Assistant closes.
                            // Avoid prewarming an app or cleaning up while its overlay is active.
                            while (running_.load() && (!setup_detection_known_.load() || setup_active_.load())) sleep_ms(500);
                            if (!running_.load()) return;
                            // scp doesn't create folders, and cache cleanup inside macOS can remove it.
                            quick("mkdir -p ~/Library/Caches/WSM/icons ~/Library/Caches/WSM/inbox", nullptr, 15000);
                            if (const std::string set_zone = guest_timezone_command(host_timezone()); !set_zone.empty())
                                guest_exec(set_zone, nullptr, 20000);
                            sync_guest_keyboard();
                            if (copy_to_guest(wsm::core::wsm_asset(root_, "src/wsm-guest/agent/wsm-trim.sh"), "Library/Caches/WSM/wsm-trim.sh")) {
                                std::string out;
                                int trc = guest_exec("zsh ~/Library/Caches/WSM/wsm-trim.sh", &out, 120000);
                                trim_report_ = out;
                                if (whole_desktop()) apply_guest_desktop_profile(true);
#ifndef _WIN32
                                else apply_guest_desktop_profile(false);   // GPU desktop mode ends with macOS shut down
#endif
                                prewarm_apps();
                                mount_share();
                                // After the first app launch has had the disk to itself.
                                background([this] {
                                    for (int i = 0; i < 60 && running_.load(); ++i) sleep_ms(1000);
                                    if (running_.load() && watching_.load()) fetch_system_icons();
                                });
                                if (trc == 0) {
                                    // Defer 17 GB leftover cleanup so it never starves the user's
                                    // very first app launch right after setup completes.
                                    background([this] {
                                        for (int i = 0; i < 25 && running_.load(); ++i) sleep_ms(1000);
                                        if (running_.load() && watching_.load()) post_setup_cleanup();
                                    });
                                }
                            }
                        });
                    }
                } else if (line.rfind("C ", 0) == 0) {
                    std::string text = b64_decode(line.substr(2));
                    {
                        std::lock_guard<std::mutex> lk(clip_mu_);
                        if (text == last_clip_) continue;          // our own paste coming back
                        last_clip_ = text;
                    }
                    if (on_guest_clipboard_) on_guest_clipboard_(text);
                } else if (line == "A 1") {
                    setup_detection_known_.store(true);
                    if (!setup_active_.exchange(true)) apply_window_list(kDisconnected);
                } else if (line == "A 0") {
                    setup_detection_known_.store(true);
                    if (setup_active_.exchange(false) && !last_list.empty()) apply_window_list(last_list);
                } else if (line.rfind("W", 0) == 0) {
                    last_list = line.size() > 2 ? line.substr(2) : std::string();
                    if (!setup_active_ || setup_unhandled_) apply_window_list(last_list);
                } else if (line == "K") {
                    // Unchanged: apply it again so windows missing from it finish closing.
                    if (!setup_active_ || setup_unhandled_) apply_window_list(last_list);
                }
            }
        }
        if (handover && running_.load()) {
            // A planned replacement: the windows stay as they are and the next reporter starts now.
#ifdef _WIN32
            watch_proc_ = nullptr;
            WaitForSingleObject(p.process, 2000);
            TerminateProcess(p.process, 0);
            close_proc(p);
#else
            p->wait(2000);
            end_child(watch_);
#endif
            continue;
        }
        watching_.store(false);
        setup_detection_known_.store(false);
        setup_active_.store(false);
        setup_needs_attention_.store(false);
#ifdef _WIN32
        watch_proc_ = nullptr;
        TerminateProcess(p.process, 0);
        close_proc(p);
#else
        end_child(watch_);
#endif
        // Runtime gone (paused/stopped/booting): drop its windows, retry shortly.
        apply_window_list(kDisconnected);  // disconnected: drop windows, quit nothing
        for (int i = 0; i < 30 && running_.load() && !kick_watch_.exchange(false); ++i) sleep_ms(100);
    }
}

void WindowStreamer::setup_assistant_loop() {
    SetupAssistantStep previous = SetupAssistantStep::Unknown;
    int matching_frames = 0;
    int64_t unknown_since = 0;
    const std::string ppm = root_ + np("\\cache\\tmp\\wsm-setup-guard.ppm");
    wsm::core::QmpUnixClient q(root_ + np("\\runtime\\reims-ctl\\vms\\wsm-default\\qmp.sock"));
    while (running_.load()) {
        if (!watching_ || !setup_active_) {
            previous = SetupAssistantStep::Unknown; matching_frames = 0; unknown_since = 0;
            setup_needs_attention_.store(false); setup_unhandled_.store(false); sleep_ms(500); continue;
        }
        if (!unknown_since) unknown_since = now_ms();
        // The runtime finished setup, so this is MiniBuddy (after an update or new system
        // components). Screens WSM recognises are clicked below; anything else is shown to the
        // user after 20 s, with the app windows, instead of hiding them all behind a banner.
        // Never end Setup Assistant: that logs the user out.
        if (now_ms() - unknown_since > 20000 && !setup_unhandled_.exchange(true)) {
            // A Setup Assistant that loginwindow didn't start (no -MiniBuddyYes: macOS reopening
            // it at login after it was left open, or an upsell agent) ends cleanly with SIGTERM;
            // verified to leave the session alone. The loginwindow MiniBuddy is never ended (that
            // logs the user out): its launch flag is cleared so the next login doesn't show it,
            // and its window is shown so it can be answered.
            quick("defaults delete com.apple.loginwindow MiniBuddyLaunch 2>/dev/null; "
                  "P=$(pgrep -f 'Setup Assistant.app/Contents/MacOS/Setup Assistant$'); "
                  "[ -f /var/db/.AppleSetupDone ] && [ -n \"$P\" ] && kill -TERM $P; true", nullptr, 15000);
        }
        std::string error;
        if (!q.capture_screendump_ppm(ppm, error)) { matching_frames = 0; sleep_ms(1000); continue; }
        std::ifstream f(ppm, std::ios::binary);
        std::string magic; int w = 0, h = 0, max = 0;
        f >> magic >> w >> h >> max; f.get();
        if (magic != "P6" || w < 160 || h < 90 || w > 8192 || h > 8192 || max != 255) { matching_frames = 0; sleep_ms(1000); continue; }
        std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 3);
        f.read(reinterpret_cast<char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
        if (static_cast<size_t>(f.gcount()) != pixels.size()) { matching_frames = 0; sleep_ms(1000); continue; }
        const auto action = recognize_setup_assistant(pixels.data(), w, h);
        // The initial country screen is a detection marker, never an actionable button.
        // Apple Account is safe to handle: its template click is specifically "Other Sign-In
        // Options". The following AccountMenu template clicks only "Set Up Later". No
        // credential field or Continue button is ever guessed or submitted.
        if (!setup_action_clickable(action.step)) {
            previous = action.step; matching_frames = 0;
            sleep_ms(1000); continue;
        }
        unknown_since = 0; setup_needs_attention_.store(false); setup_unhandled_.store(false);
        matching_frames = action.step == previous ? matching_frames + 1 : 1;
        previous = action.step;
        if (matching_frames >= 2 && setup_active_.load() && watching_.load()) {
            // Only these exact setup screens are handled. Unknown screens, including legal or
            // account-specific prompts, are left untouched; never guess at a blue button.
            q.send_mouse_click(action.x, action.y);
            previous = SetupAssistantStep::Unknown; matching_frames = 0;
            sleep_ms(2500);
        } else sleep_ms(1000);
    }
}

void WindowStreamer::post_setup_cleanup() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string cfg = root_ + np("\\runtime\\config\\");
    if (!fs::exists(cfg + "runtime-ready.json", ec) || fs::exists(cfg + "setup-cleaned", ec)) return;
    // Confirmed working: we got here because macOS booted, logged in, answers over SSH and its
    // window watcher runs. Inside macOS: the installer's own 17 GB copy ("Previous Content").
    std::string out;
    if (!copy_to_guest(wsm::core::wsm_asset(root_, "src/wsm-guest/agent/wsm-shrink.sh"), "Library/Caches/WSM/wsm-shrink.sh") ||
        guest_exec("taskpolicy -b zsh ~/Library/Caches/WSM/wsm-shrink.sh --leftovers-only", &out, 15 * 60 * 1000) != 0)
        return;  // try again next start
    // On this PC: the installer / recovery images in WSM's own installers folder. Only finished ones:
    // a .part is a download in progress (deleting it killed one), and nothing while a download runs.
    // An installer the user picked from a folder of their own is theirs, and stays.
    uint64_t freed = 0;
    const std::string inst = root_ + np("\\runtime\\reims-ctl\\installers");
#ifndef _WIN32
    if (!wsm::platform::processes_named("reims-util").empty()) return;   // try again next start
#else
    {
        HANDLE lk = CreateFileA((inst + "\\.lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (lk == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION) return;   // try again next start
        if (lk != INVALID_HANDLE_VALUE) CloseHandle(lk);
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        bool downloading = false;
        PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
        if (snap != INVALID_HANDLE_VALUE && Process32FirstW(snap, &pe))
            do { downloading |= _wcsicmp(pe.szExeFile, L"reims-util.exe") == 0; } while (Process32NextW(snap, &pe));
        if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
        if (downloading) return;                                   // try again next start
    }
#endif
    for (auto& e : fs::directory_iterator(inst, ec)) {
        auto ext = e.path().extension().string();
        for (auto& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        // A link here leads to an image kept elsewhere.
        if (e.is_symlink(ec) || !e.is_regular_file(ec) || (ext != ".img" && ext != ".dmg" && ext != ".pkg")) continue;
        uint64_t sz = e.file_size(ec);
        if (fs::remove(e.path(), ec)) freed += sz;
    }
    std::ofstream(cfg + "setup-cleaned") << "installer images removed: " << (freed >> 20) << " MB\n" << out;
    // The disk image only gives the freed space back when it's rewritten offline; wsmd does
    // that the next time the runtime is idle.
    std::ofstream(cfg + "compact-pending") << "after setup\n";
}

void WindowStreamer::apply_window_list(const std::string& list) {
#ifndef _WIN32
    // Every window goes: no release of what is held will reach WSM any more.
    if (list == kDisconnected) release_held_input(true);
#endif
    std::map<uint32_t, GuestWin> seen;
    std::stringstream ss(list);
    std::string item;
    while (std::getline(ss, item, ';')) {
        std::vector<std::string> f;
        std::stringstream is(item);
        std::string part;
        while (std::getline(is, part, '|')) f.push_back(part);
        if (f.size() < 8) continue;
        GuestWin g;
        g.wid = static_cast<uint32_t>(std::stoul(f[0]));
        g.pid = static_cast<uint32_t>(std::stoul(f[1]));
        g.layer = std::stoi(f[2]);
        g.x = std::stoi(f[3]); g.y = std::stoi(f[4]);
        g.w = std::stoi(f[5]); g.h = std::stoi(f[6]);
        g.owner = f[7]; g.bundle = f.size() > 8 ? f[8] : "";
        g.z = static_cast<int>(seen.size());   // list is back to front
        {
            // Started hidden by prewarm_apps and not opened yet: not on the Windows desktop.
            std::lock_guard<std::mutex> lk(mu_);
            if (!hidden_bundle_.empty() && g.bundle == hidden_bundle_ && now_ms() < hidden_until_ms_) continue;
            for (auto pending = pending_launches_.begin(); pending != pending_launches_.end();) {
                const auto& app = pending->first;
                const bool matches = app == g.bundle || app == g.owner ||
                    (app.find('/') != std::string::npos && guest_app_name(app) == g.owner);
                pending = matches ? pending_launches_.erase(pending) : std::next(pending);
            }
        }
        seen[g.wid] = g;
    }

    std::vector<uint32_t> gone;
    std::lock_guard<std::mutex> lk(mu_);
    if (whole_desktop()) {
        desktop_apps_.clear();
        for (const auto& [wid, g] : seen)
            if (app_layer(g.layer) && !g.owner.empty()) desktop_apps_.insert(g.owner);
        if (!gpu_desktop_.load()) apply_desktop_window(list == kDisconnected);
        return;
    }
    {
        // Stacking (and bounds) signature: while it just changed, the screen may already show
        // the new order while this list doesn't yet (see capture_loop's clean frames).
        std::string sig;
        for (auto& [wid, g] : seen)
            sig += std::to_string(wid) + ":" + std::to_string(g.z) + ":" + std::to_string(g.x) + "," + std::to_string(g.y) + "," +
                   std::to_string(g.w) + "," + std::to_string(g.h) + ";";
        if (sig != stack_sig_ && list != kDisconnected) { stack_sig_ = sig; stack_changed_ms_.store(now_ms()); }
        if (list != kDisconnected) list_seq_.fetch_add(1);
    }
    // Windows behaviour: closing an app's last window quits the app. Only apps that had a
    // window streamed (so a launching app with no window yet is left alone), after a short grace.
    {
        std::map<uint32_t, int> now_count;
        for (auto& [wid, g] : seen) if (app_layer(g.layer)) now_count[g.pid]++;
        int64_t t = now_ms();
        for (auto& [wid, g] : wins_) {
            if (!app_layer(g.layer) || g.owner == "Finder" || g.bundle == "com.apple.finder" ||
                now_count.count(g.pid) || list == kDisconnected) continue;
            // Only when the user closed it: a window an app replaces by itself (Xcode's welcome
            // window, a splash or progress window) must never take the whole app down.
            const auto closed = user_close_ms_.find(g.pid);
            if (closed == user_close_ms_.end() || t - closed->second > 10000) continue;
            pid_empty_since_.emplace(g.pid, t);
        }
        for (auto it = user_close_ms_.begin(); it != user_close_ms_.end();)
            it = t - it->second > 60000 ? user_close_ms_.erase(it) : std::next(it);
        for (auto it = pid_empty_since_.begin(); it != pid_empty_since_.end();) {
            if (now_count.count(it->first)) { it = pid_empty_since_.erase(it); continue; }
            if (t - it->second > 2500) {
                uint32_t pid = it->first;
                background([this, pid] { quick("kill -TERM " + std::to_string(pid), nullptr, 15000); });
                pid_offset_.erase(pid);
                it = pid_empty_since_.erase(it);
                continue;
            }
            ++it;
        }
    }
    // While macOS switches the active app it can report no windows (or not all) for ~100 ms.
    // Closing on that blip destroyed and re-created every window on each app switch (flicker),
    // so a window is gone only after 3 lists in a row without it (~300 ms), or on disconnect.
    const bool disconnected = list == kDisconnected;
    for (auto& [wid, g] : wins_) {
        if (wid == kMenuBarWid) continue;     // WSM's own menu bar strip
        if (seen.count(wid)) { g.missing = 0; continue; }
        // App windows wait 3 lists (~150 ms) to survive activation blips; transient menus vanish
        // immediately so they never linger showing dark backdrop pixels after closing.
        if (disconnected || !app_layer(g.layer) || ++g.missing >= 3) gone.push_back(wid);
    }
#ifndef _WIN32
    release_windows(gone);
#endif
    for (uint32_t wid : gone) {
        compositor_.destroy_window(kIdBase | wid);
        wins_.erase(wid);
    }
    for (auto& [wid, s] : seen) {
        auto it = wins_.find(wid);
        if (it == wins_.end()) {
            wins_[wid] = s;
            wins_[wid].raw_x = s.x; wins_[wid].raw_y = s.y; wins_[wid].raw_w = s.w; wins_[wid].raw_h = s.h;
            // Menus of the bar's app that hang from the menu bar (moving along the bar opens the
            // next one without a click), their submenus, and anything right after a click on
            // the bar belong under WSM's bar. Placed by the app's window offset instead, the
            // same menu showed a second time beside the real one.
            if (!app_layer(s.layer) && menubar_pid_ == s.pid) {
                bool sibling_open = false;
                for (const auto& [ow, o] : wins_) sibling_open |= o.menubar_child;
                if (s.y <= menubar_h_ + 12 || sibling_open || now_ms() - menubar_click_ms_.load() < 3000) {
                    wins_[wid].menubar_child = true;
                    // On macOS 26 (Tahoe), top-bar menu CGWindowBounds start right below the menu
                    // bar (y >= menubar_h_ - 4) with no shadow padding; only macOS 27 wraps menus
                    // in a ~75 pt shadow frame (y < 0) that needs pixel trimming.
                    if (menubar_h_ > 0 && s.y >= menubar_h_ - 4) wins_[wid].trim_known = true;
                }
            }
            // A normal-layer window that opens inside another window of its app, hanging from
            // that window's toolbar, is a list or popover of it (Safari's address bar suggestions,
            // issue #162): shown as a menu. As a window of its own it took a taskbar button,
            // focus and a raising click on its top row, which chose a suggestion: typing in the
            // address bar "stuck" and windows multiplied.
            if (s.layer == 0 && !wins_[wid].menubar_child) {
                for (const auto& [ow, o] : wins_) {
                    if (ow == wid || ow == kMenuBarWid || o.pid != s.pid || o.layer != 0 || o.toolbar_popup) continue;
                    const bool inside = s.x >= o.x - 2 && s.y >= o.y && s.x + s.w <= o.x + o.w + 2 && s.y + s.h <= o.y + o.h + 2;
                    const bool from_toolbar = s.y - o.y <= 140;
#ifdef _WIN32
                    const bool hangs = from_toolbar;
#else
                    // A Wayland window can't choose its place, so a popover, sheet or alert that opens
                    // further down (Safari's start page options) landed in the middle of the desktop,
                    // a second time beside the picture of it in its parent. Shown as a menu it is placed
                    // by its parent. A real window (About, a small document) has traffic lights, which its
                    // first frame shows: has_traffic_lights() then gives it back.
                    const bool hangs = from_toolbar || o.created;
#endif
                    if (inside && hangs && 2ll * s.w * s.h < 1ll * o.w * o.h) {
                        wins_[wid].toolbar_popup = true;
                        wins_[wid].popup_parent = ow;
                        wins_[wid].lights_unchecked = wins_[wid].popup_stays = !from_toolbar;
                        wins_[wid].layer = kPopupLayer;
                        break;
                    }
                }
            }
            sync_host_window(wins_[wid]);
            if (s.bundle == "com.apple.iphonesimulator" && app_layer(s.layer)) tune_simulators();
        } else {
            GuestWin& g = it->second;
            const bool raw_moved = g.raw_x != s.x || g.raw_y != s.y || g.raw_w != s.w || g.raw_h != s.h;
            if (raw_moved) {
                g.trim_l = g.trim_t = g.trim_r = g.trim_b = 0;
                g.trim_known = (g.menubar_child && menubar_h_ > 0 && s.y >= menubar_h_ - 4);
            }
            g.raw_x = s.x; g.raw_y = s.y; g.raw_w = s.w; g.raw_h = s.h;
            const int nx = s.x + g.trim_l, ny = s.y + g.trim_t, nw = s.w - g.trim_l - g.trim_r, nh = s.h - g.trim_t - g.trim_b;
            bool moved = g.x != nx || g.y != ny || g.w != nw || g.h != nh;
            g.x = nx; g.y = ny; g.w = nw; g.h = nh; g.layer = g.toolbar_popup ? kPopupLayer : s.layer; g.z = s.z;
            if (moved) { g.last_hash = 0; g.changed_ms = now_ms(); sync_host_window(g); }
            // An app still launching reports no bundle ID with its first window (macOS has not
            // registered it yet): its taskbar button had no icon and no group of its own for
            // good. Once the ID comes, the window takes them.
            if (g.bundle.empty() && !s.bundle.empty()) {
                g.bundle = s.bundle;
                g.created = false;
                sync_host_window(g);
            }
        }
    }
    if (resize_resync_wid_ && !resize_window_ && now_ms() - resize_end_ms_ >= 150) {
        if (auto rit = wins_.find(resize_resync_wid_); rit != wins_.end()) sync_host_window(rit->second);
        resize_resync_wid_ = 0;
    }
#ifndef _WIN32
    release_after_focus_gone();
#endif
    if (!disconnected) restack_host_windows();
    if (!disconnected) leave_native_fullscreen();
}

// macOS put another app in front by itself (an app opening a window, one quitting, a Dock or
// Command-Tab switch inside the runtime): Windows kept the old stacking, so the window macOS now
// covers stayed on top, showing the parts it no longer has as frozen or grey. Its app windows
// follow macOS's order, and the front one takes the focus while WSM has it. Not while a switch
// the user made on Windows is still reaching macOS, and not within one app: there Windows' own
// order stands (the window the user picked).
void WindowStreamer::restack_host_windows() {
    std::vector<std::pair<int, uint32_t>> order;
    for (const auto& [wid, g] : wins_)
        if (wid != kMenuBarWid && app_layer(g.layer) && !g.menubar_child && g.created && g.missing == 0)
            order.push_back({g.z, wid});
    std::sort(order.begin(), order.end());
    std::string sig;
    for (const auto& [z, wid] : order) sig += std::to_string(wid) + ",";
    if (sig == guest_order_sig_) return;
    guest_order_sig_ = sig;
    const int64_t t = now_ms();
    if (order.empty() || t - host_focus_ms_.load() < 1500 || t - last_raise_ms_.load() < 1500) return;
    std::vector<uint64_t> ids;
    for (const auto& [z, wid] : order) ids.push_back(kIdBase | wid);
    compositor_.restack(std::move(ids), true);
}

// A window's close button at the top left: macOS draws it red while the window is in front, which it
// is when it has just opened. Popovers, sheets and alerts have none. `px` is BGRA.
static bool has_traffic_lights(const std::vector<uint8_t>& px, int w, int h, double scale) {
    const int x1 = std::min(w, static_cast<int>(34 * scale)), y1 = std::min(h, static_cast<int>(40 * scale));
    int red = 0;
    for (int y = static_cast<int>(5 * scale); y < y1; ++y)
        for (int x = static_cast<int>(6 * scale); x < x1; ++x) {
            const uint8_t* q = &px[(static_cast<size_t>(y) * w + x) * 4];
            red += q[2] > 215 && q[1] > 60 && q[1] < 130 && q[0] > 50 && q[0] < 125;
        }
    return red >= static_cast<int>(45 * scale * scale);   // a disc of 12 points has 113 of them
}

// Caller holds mu_.
static constexpr int kMenuBarPadL = 8;

void WindowStreamer::sync_host_window(GuestWin& g) {
    if (g.wid == kMenuBarWid || g.menubar_child) {
        proto::WindowDescriptor d{};
        d.window_id = kIdBase | g.wid;
        d.pid = g.pid;
        d.style_flags = (1u << 3) | (1u << 6);   // guest-drawn, menu-like (no focus, topmost)
        const int pad_x = g.menubar_child ? kMenuBarPadL : 0;
        d.bounds = {g.x + menubar_off_.first + pad_x, g.y + menubar_off_.second, g.w, g.h};
        d.visible = (g.menubar_child && !g.trim_known && g.w > 40 && g.h > 40) ? 0 : 1;
        compositor_.create_or_update_window(d, g.wid == kMenuBarWid ? "Menu bar" : g.owner);
        return;
    }
    auto off = pid_offset_.find(g.pid);
    if (off == pid_offset_.end()) {
        // First window of this app: place it where it is in the runtime, kept inside the
        // primary monitor's work area. Later windows of the app keep the same offset so menus
        // and sheets line up with their parent.
        WorkArea wa = work_area();
        // Window geometry is in runtime points; the compositor multiplies it by its UI scale.
        const float k = compositor_.ui_scale();
        wa = {std::lround(wa.left / k), std::lround(wa.top / k), std::lround(wa.right / k), std::lround(wa.bottom / k)};
        int ox = 0, oy = 0;
        if (g.x + g.w > wa.right) ox = wa.right - (g.x + g.w);
        if (g.y + g.h > wa.bottom) oy = wa.bottom - (g.y + g.h);
        if (g.x + ox < wa.left) ox = wa.left - g.x;
        if (g.y + oy < wa.top) oy = wa.top - g.y;
        off = pid_offset_.emplace(g.pid, std::make_pair(ox, oy)).first;
    }
    proto::WindowDescriptor d{};
    d.window_id = kIdBase | g.wid;
    d.pid = g.pid;
    d.style_flags = (1u << 3) | (!app_layer(g.layer) ? (1u << 6) : 0u);
    if (g.popup_parent && g.toolbar_popup) d.parent_window_id = kIdBase | g.popup_parent;
    d.bounds = {g.x + off->second.first, g.y + off->second.second, g.w, g.h};
    d.visible = (g.layer == 101 && !g.trim_known && g.w > 40 && g.h > 40) ? 0 : 1;
    compositor_.create_or_update_window(d, g.owner);
    if (!g.created) {
        g.created = true;
#ifndef _WIN32
        // Desktops here take PNG icons: the one the .ico was made from, or the System Apps one.
        const std::string icons = root_ + np("\\runtime\\apps\\icons\\");
        std::error_code icon_ec;
        const std::string png = std::filesystem::exists(icons + g.bundle + ".png", icon_ec) ? icons + g.bundle + ".png"
                                                                                           : icons + "system/" + g.bundle + ".png";
#endif
        std::string bundle = g.bundle, owner = g.owner, icon = root_ + np("\\runtime\\apps\\icons\\") + g.bundle + ".ico";
        uint64_t id = d.window_id;
        // The HWND is created asynchronously on the compositor thread.
        // Relaunching or pinning the taskbar button opens the app as its Start menu shortcut does.
#ifdef _WIN32
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const std::filesystem::path launcher_path = std::filesystem::path(exe).parent_path() / L"wsmlaunch.exe";
#else
        if (!bundle.empty() && std::filesystem::exists(png, icon_ec)) icon = png;
        const std::filesystem::path launcher_path = platform::executable_path().parent_path() / "wsmlaunch";
#endif
        const std::string launcher = utf8_of(launcher_path);
        std::string relaunch;
        std::error_code exists_ec;
        if (!bundle.empty() && bundle.find('"') == std::string::npos && std::filesystem::exists(launcher_path, exists_ec))
            relaunch = "\"" + launcher + "\" \"" + bundle + "\"";
        background([this, id, bundle, icon, relaunch, owner] {
            const bool have_icon = std::filesystem::exists(icon);
            for (int i = 0; i < 100 && !stopping_.load(); ++i) {   // up to 5 s: a busy compositor makes it late
                sleep_ms(50);
                if (compositor_.set_window_identity(id, bundle.empty() ? "" : "WSM.App." + bundle,
                                                    have_icon ? icon : "", relaunch,
                                                    owner.empty() ? bundle : owner)) break;
            }
        });
    }
}

bool WindowStreamer::lookup(uint64_t host_id, GuestWin& out) const {
    if ((host_id & kIdBase) == 0) return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = wins_.find(static_cast<uint32_t>(host_id & 0xFFFFFFFFu));
    if (it == wins_.end()) return false;
    out = it->second;
    return true;
}

bool WindowStreamer::focus_guest_window(const GuestWin& g, bool pointer_click, int x, int y) {
    if (!app_layer(g.layer) || g.wid == kDesktopWid) return true;
    std::vector<FocusBounds> windows; int sw = 0, sh = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& [wid, w] : wins_) if (wid != kMenuBarWid) windows.push_back({w.x,w.y,w.w,w.h,w.z});
        sw = screen_w_; sh = screen_h_;
    }
    if (pointer_click && !guest_point_covered(x, y, g.z, windows)) return true;
    if (!pointer_click && std::none_of(windows.begin(), windows.end(), [&](const auto& w){return w.z > g.z;})) return true;
    const auto now = now_ms();
    if (last_raise_pid_.load() == g.pid && now - last_raise_ms_.load() < 300) return true;
    if (auto point = visible_title_point({g.x,g.y,g.w,g.h,g.z}, windows, sw, sh)) {
        // This activates the real guest window in HID order before the actual
        // click, rather than waiting behind a potentially slow SSH/open call.
        last_raise_pid_ = g.pid; last_raise_ms_ = now;
        queue_abs(point->first, point->second);
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"left\"}}");
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}");
        return true;
    }
    // Completely covered: activate first and consume this click, so it cannot
    // operate a different application underneath the independent host window.
    if (!g.bundle.empty() && now - last_raise_ms_.load() >= 300) {
        last_raise_pid_ = 0; last_raise_ms_ = now;
        background([this, bundle = g.bundle] { quick(gui_open_command(bundle), nullptr, 15000); });
    }
    return false;
}

namespace {

bool sock_read(platform::Socket s, void* buf, size_t len) {
    auto* p = static_cast<char*>(buf);
    while (len) {
        const long n = platform::recv_some(s, p, len > (1 << 20) ? (1 << 20) : len);
#ifndef _WIN32
        if (n == 0) errno = ECONNRESET;   // closed: errno would still say what an earlier read ended with
#endif
        if (n <= 0) return false;
        p += n; len -= static_cast<size_t>(n);
    }
    return true;
}
bool sock_write(platform::Socket s, const void* buf, size_t len) { return platform::send_all(s, buf, len); }
bool sock_timed_out() {
#ifdef _WIN32
    return WSAGetLastError() == WSAETIMEDOUT;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}
uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

} // namespace

// Frames from QEMU's VNC server on 127.0.0.1 (the runtime is started with -vnc). QEMU tracks
// which parts of the screen changed and sends only those, so a blinking caret costs a few
// hundred bytes instead of a 6 MB screen capture. Pixels land straight in fb_ (BGRX).
void WindowStreamer::vnc_loop() {
    while (running_.load()) {
        if (!watching_.load() || gpu_desktop_.load()) { vnc_live_.store(false); sleep_ms(500); continue; }
        // The streamer also launches SSH children with handle inheritance enabled. Keep the
        // VNC connection private to wsmd so a child cannot retain it after this loop closes it.
        const platform::Socket s = platform::connect_loopback(vnc_port_);
        if (s == platform::kInvalidSocket) {
            vnc_live_.store(false);
            for (int i = 0; i < 30 && running_.load(); ++i) sleep_ms(100);
            continue;
        }
        platform::set_no_delay(s);
#ifdef _WIN32
        int rcv = 8 << 20;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv), sizeof(rcv));
        vnc_sock_ = static_cast<uintptr_t>(s);
#else
        // No SO_RCVBUF: Linux grows the buffer by itself (to 6 MB), and asking for a size stops
        // that and gives net.core.rmem_max at most, usually far less.
        {
            std::lock_guard<std::mutex> lk(proc_mu_);
            vnc_sock_ = static_cast<uintptr_t>(s);
            if (!running_.load()) platform::shutdown_socket(s);   // stop() looked before it was here
        }
#endif

        bool ok = true;
        uint8_t b[256];   // the server's list of security types alone can be 255 bytes
        // Handshake: RFB 3.8, no authentication (the server listens on localhost only).
        ok = ok && sock_read(s, b, 12) && std::memcmp(b, "RFB ", 4) == 0 && sock_write(s, "RFB 003.008\n", 12);
        uint8_t ntypes = 0;
        ok = ok && sock_read(s, &ntypes, 1) && ntypes > 0 && sock_read(s, b, ntypes);
        uint8_t none = 1;
        ok = ok && sock_write(s, &none, 1) && sock_read(s, b, 4) && be32(b) == 0;
        uint8_t shared = 1;
        ok = ok && sock_write(s, &shared, 1) && sock_read(s, b, 24);
        int w = ok ? be16(b) : 0, h = ok ? be16(b + 2) : 0;
        uint32_t name_len = ok ? be32(b + 20) : 0;
        ok = ok && name_len <= 4096;   // QEMU's is a few bytes; anything else isn't our VNC server
        std::vector<uint8_t> name(ok ? name_len : 0);
        ok = ok && (name_len == 0 || sock_read(s, name.data(), name_len));
        // 32-bit little-endian true colour with red at bit 16: bytes arrive as B,G,R,X.
        const uint8_t setfmt[20] = {0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0};
        ok = ok && sock_write(s, setfmt, sizeof(setfmt));
        const uint8_t setenc[12] = {2, 0, 0, 2, 0, 0, 0, 0 /*raw*/, 0xFF, 0xFF, 0xFF, 0x21 /*DesktopSize*/};
        ok = ok && sock_write(s, setenc, sizeof(setenc));
        auto request = [&](bool incremental) {
            uint8_t r[10] = {3, static_cast<uint8_t>(incremental ? 1 : 0), 0, 0, 0, 0,
                             static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w), static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h)};
            std::lock_guard<std::mutex> lw(vnc_write_mu_);
            return sock_write(s, r, sizeof(r));
        };
        if (ok) {
            std::lock_guard<std::mutex> lk(fb_mu_);
            fb_w_ = w; fb_h_ = h;
            fb_.assign(static_cast<size_t>(w) * h * 4, 0);
        }
        ok = ok && request(false);
        if (ok) vnc_live_.store(true);

        std::vector<uint8_t> row;
        platform::set_recv_timeout(s, 3000);
        while (ok && running_.load()) {
            uint8_t type = 0;
            if (!watching_.load() || gpu_desktop_.load()) break;
            if (!sock_read(s, &type, 1)) {
                if (sock_timed_out() && watching_.load()) continue;  // nothing changed
                break;
            }
            if (type == 0) {                                   // FramebufferUpdate
                if (!sock_read(s, b, 3)) break;
                int n = be16(b + 1);
                int dx0 = INT_MAX, dy0 = INT_MAX, dx1 = 0, dy1 = 0;
                for (int i = 0; i < n && ok; ++i) {
                    if (!sock_read(s, b, 12)) { ok = false; break; }
                    int rx = be16(b), ry = be16(b + 2), rw = be16(b + 4), rh = be16(b + 6);
                    int32_t enc = static_cast<int32_t>(be32(b + 8));
                    if (enc == 0) {
                        if (rx < 0 || ry < 0 || rw <= 0 || rh <= 0 || rx + rw > w || ry + rh > h) { ok = false; break; }
                        const size_t stride = static_cast<size_t>(rw) * 4;
                        row.resize(stride * rh);
                        if (!sock_read(s, row.data(), row.size())) { ok = false; break; }
                        // Commit a complete rectangle atomically. Per-row recv/locking
                        // produced thousands of syscalls and mixed old/new rows.
                        {
                            std::lock_guard<std::mutex> lk(fb_mu_);
                            if (rx + rw <= fb_w_ && ry + rh <= fb_h_)
                                for (int y = 0; y < rh; ++y)
                                    std::memcpy(&fb_[(static_cast<size_t>(ry + y) * fb_w_ + rx) * 4], row.data() + y * stride, stride);
                        }
                        dx0 = std::min(dx0, rx); dy0 = std::min(dy0, ry);
                        dx1 = std::max(dx1, rx + rw); dy1 = std::max(dy1, ry + rh);
                    } else if (enc == -223) {                  // DesktopSize: the screen was resized
                        w = rw; h = rh;
                        std::lock_guard<std::mutex> lk(fb_mu_);
                        fb_w_ = w; fb_h_ = h;
                        fb_.assign(static_cast<size_t>(w) * h * 4, 0);
                        dx0 = 0; dy0 = 0; dx1 = w; dy1 = h;
                    } else { ok = false; }                     // never asked for anything else
                }
                if (!ok) break;
                if (dx1 > dx0) {
                    std::lock_guard<std::mutex> lk(fb_mu_);
                    dirty_x0_ = std::min(dirty_x0_, dx0); dirty_y0_ = std::min(dirty_y0_, dy0);
                    dirty_x1_ = std::max(dirty_x1_, dx1); dirty_y1_ = std::max(dirty_y1_, dy1);
                }
                cap_kick_.store(true);
                cap_cv_.notify_one();
                ok = request(true);
            } else if (type == 1) {                            // SetColourMapEntries (unused)
                if (!sock_read(s, b, 5)) break;
                std::vector<uint8_t> skip(static_cast<size_t>(be16(b + 3)) * 6);
                if (!sock_read(s, skip.data(), skip.size())) break;
            } else if (type == 2) {                            // Bell
            } else if (type == 3) {                            // ServerCutText
                if (!sock_read(s, b, 7)) break;
                // Skip the text in pieces: its length comes from the server and can be up to 4 GB.
                uint32_t left = be32(b + 3);
                while (left > 0 && sock_read(s, b, std::min<uint32_t>(left, sizeof(b)))) left -= std::min<uint32_t>(left, sizeof(b));
                if (left > 0) break;
            } else break;
        }
        vnc_live_.store(false);
#ifdef _WIN32
        vnc_sock_ = static_cast<uintptr_t>(INVALID_SOCKET);
        closesocket(s);
#else
        {
            // Closed under the lock: stop() must never shut down a descriptor somebody else got since.
            std::lock_guard<std::mutex> lk(proc_mu_);
            vnc_sock_ = static_cast<uintptr_t>(~0ULL);
            platform::close_socket(s);
        }
#endif
        for (int i = 0; i < 10 && running_.load(); ++i) sleep_ms(100);
    }
}

void WindowStreamer::capture_loop() {
    raise_thread_priority();
    std::vector<uint8_t> shot, crop;                 // shot: screendump pixels (RGB)
    uint64_t shot_seq = 0;                           // the dump_loop frame in `shot`
    std::map<uint32_t, std::vector<uint8_t>> prev;   // last presented pixels per window
    std::map<uint32_t, std::tuple<int, int, int, int>> prev_geom;
    // Per window: pixels known to be its own (taken only while the stack was settled). Covered
    // parts are filled from here, so another app's pixels can never get stuck in a window.
    std::map<uint32_t, std::vector<uint8_t>> clean;
    // Pixels become clean only once a window list read after them still showed the same stack.
    // macOS switches the windows on screen before the list says so: a frame taken in that gap
    // already holds the app now in front, and saving it as the one behind's own pixels showed a
    // copy of the focused window inside the other one from then on (#248).
    struct Pending { std::vector<uint8_t> px; uint64_t seq; int64_t at; };
    std::map<uint32_t, Pending> pending_clean;
    int64_t seen_stack_change = 0;
    std::set<uint32_t> redo;                          // shown while unsettled: render again once settled
    int64_t last_full = 0;
    while (running_.load()) {
        std::vector<GuestWin> list;
        uint64_t resizing = 0;
        std::set<uint32_t> full;   // in Windows fullscreen: square corners
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& [wid, g] : wins_) list.push_back(g);
            resizing = resize_window_;
            for (auto& [wid, saved] : host_fullscreen_) full.insert(wid);
        }
        auto alive = [&](uint32_t wid) { for (auto& g : list) if (g.wid == wid) return true; return false; };
        for (auto it = prev.begin(); it != prev.end();) it = alive(it->first) ? std::next(it) : prev.erase(it);
        for (auto it = prev_geom.begin(); it != prev_geom.end();) it = alive(it->first) ? std::next(it) : prev_geom.erase(it);
        for (auto it = clean.begin(); it != clean.end();) it = alive(it->first) ? std::next(it) : clean.erase(it);
        for (auto it = pending_clean.begin(); it != pending_clean.end();) it = alive(it->first) ? std::next(it) : pending_clean.erase(it);
        const bool settled = now_ms() - stack_changed_ms_.load() > 250;
        // The stack changed: every window is drawn again once it settles, with the new parts
        // covered. A frame shown before the list caught up (the app now in front already on
        // screen, still listed behind) otherwise stayed up while nothing else moved (#248).
        if (const int64_t sc = stack_changed_ms_.load(); sc != seen_stack_change) {
            seen_stack_change = sc;
            for (auto& g : list) redo.insert(g.wid);
        }
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            for (auto it = frames_by_win_.begin(); it != frames_by_win_.end();)
                it = alive(it->first) ? std::next(it) : frames_by_win_.erase(it);
        }
        if (list.empty()) {
            std::unique_lock<std::mutex> lk(cap_mu_);
            cap_cv_.wait_for(lk, std::chrono::milliseconds(150));
            continue;
        }
        int64_t t0 = now_ms();
        // QEMU's VNC server checks the screen less often while it's quiet (up to seconds), so
        // right after clicks/keys/scrolls frames come from screendumps; plain mouse hover stays
        // on zero-disk VNC so moving the cursor never triggers 6 MB PPM disk churn.
        const bool typing = now_ms() - last_input_ms_.load() < 900 || now_ms() - stack_changed_ms_.load() < 900;
        // (Tried: VNC only, with QEMU's refresh forced back to 30 ms after each input. Measured
        // slower than screendumps here: median 106 vs 68 ms key -> pixel in Safari.)
        // WSM's QEMU now refreshes VNC at 16 ms and backs off to 100 ms at most (ui/vnc.c):
        // measured 54 frames a second, 18 ms apart, during a Safari animation, where screendumps
        // gave ~23 (43 ms each, a 6 MB file per frame). VNC is used throughout, screendumps only
        // without it; WSM_STREAM_SCREENDUMPS=1 brings back the screendumps after input.
        static const bool dumps_after_input = [] {
#ifdef _WIN32
            char v[4]{};
            return GetEnvironmentVariableA("WSM_STREAM_SCREENDUMPS", v, sizeof(v)) > 0 && v[0] == '1';
#else
            return platform::env("WSM_STREAM_SCREENDUMPS").rfind("1", 0) == 0;
#endif
        }();
        const bool vnc = vnc_live_.load() && !(typing && dumps_after_input);
        int bpp = 4;                                  // VNC: B,G,R,X   screendump: R,G,B

        // The frame to crop from: QEMU's VNC framebuffer (only what changed), or a screendump.
        std::unique_lock<std::mutex> fb_lock(fb_mu_, std::defer_lock);
        const uint8_t* src = nullptr;
        int fw = 0, fh = 0;
        int dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;     // changed area this round
        if (vnc) {
            fb_lock.lock();
            src = fb_.data(); fw = fb_w_; fh = fb_h_;
            dx0 = dirty_x0_; dy0 = dirty_y0_; dx1 = dirty_x1_; dy1 = dirty_y1_;
            dirty_x0_ = dirty_y0_ = INT_MAX; dirty_x1_ = dirty_y1_ = 0;
            if (fw <= 0 || fh <= 0) { fb_lock.unlock(); sleep_ms(50); continue; }
            if (now_ms() - last_full > 2000) { dx0 = 0; dy0 = 0; dx1 = fw; dy1 = fh; last_full = now_ms(); }
        } else {
            // The newest screendump from dump_loop (it already captures the next one meanwhile).
            dump_wanted_ms_.store(now_ms());
            dump_cv_.notify_one();
            {
                std::unique_lock<std::mutex> lk(dump_mu_);
                if (!dump_cv_.wait_for(lk, std::chrono::milliseconds(300), [&] { return dump_seq_ != shot_seq || !running_.load(); }))
                    continue;
                if (!running_.load()) break;
                shot.swap(dump_px_);          // dump_loop refills its own buffer next
                fw = dump_w_; fh = dump_h_;
                shot_seq = dump_seq_;
                dump_taken_ = dump_seq_;
            }
            dump_cv_.notify_all();            // dump_loop may capture the next one now
            if (fw <= 0 || fh <= 0 || shot.size() < static_cast<size_t>(fw) * fh * 3) continue;
            src = shot.data();
            bpp = 3;
            dx0 = 0; dy0 = 0; dx1 = fw; dy1 = fh;
        }

        int sw, sh, reported_mh = 0, mb_x0 = 0, mb_x1 = 0, mb_h = 0;
        { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; reported_mh = reported_menubar_h_; mb_x0 = menubar_x0_; mb_x1 = menubar_x1_; mb_h = menubar_h_; }
        double sx = static_cast<double>(fw) / sw, sy = static_cast<double>(fh) / sh;
        compositor_.set_frame_density(static_cast<float>(sx));
        if (dy0 < static_cast<int>(48 * sy) && fw > 200 && fh > 100) {
            // The runtime's menu bar: prefer the exact height from NSScreen.visibleFrame so
            // dark desktop backdrops below the bar never inflate the scan past the real bar.
            auto pix = [&](int x, int y) { return src + (static_cast<size_t>(y) * fw + x) * bpp; };
            const uint8_t* bg = pix(fw / 2, 1);
            auto same = [&](const uint8_t* q) { return std::abs(q[0] - bg[0]) < 12 && std::abs(q[1] - bg[1]) < 12 && std::abs(q[2] - bg[2]) < 12; };
            int bar_h = reported_mh > 0 ? std::min(fh, static_cast<int>(std::lround(reported_mh * sy))) : 0;
            if (bar_h == 0) {
                while (bar_h < std::min(fh, static_cast<int>(32 * sy)) && same(pix(fw / 2, bar_h))) ++bar_h;
            }
            if (bar_h >= static_cast<int>(18 * sy)) {
                std::vector<std::pair<int, int>> runs;
                int start = -1;
                for (int x = 0; x < fw * 3 / 4; ++x) {
                    bool ink = false;
                    for (int y = bar_h / 6; y < bar_h * 5 / 6 && !ink; ++y) {
                        const uint8_t* q = pix(x, y);
                        ink = std::abs(q[0] - bg[0]) > 40 || std::abs(q[1] - bg[1]) > 40 || std::abs(q[2] - bg[2]) > 40;
                    }
                    if (ink && start < 0) start = x;
                    if (!ink && start >= 0) { runs.push_back({start, x - 1}); start = -1; }
                }
                if (runs.size() >= 2 && runs[0].first < static_cast<int>(60 * sx)) {
                    const int x0 = runs[0].second + static_cast<int>(4 * sx);       // after the Apple logo, before the app pill
                    int x1 = runs[1].second;
                    for (size_t i = 2; i < runs.size() && runs[i].first - x1 < static_cast<int>(120 * sx); ++i) x1 = runs[i].second;
                    x1 += static_cast<int>(18 * sx);
                    std::lock_guard<std::mutex> lk(mu_);
                    menubar_x0_ = static_cast<int>(x0 / sx);
                    menubar_x1_ = static_cast<int>(x1 / sx);
                    menubar_h_ = reported_mh > 0 ? reported_mh : static_cast<int>(bar_h / sy);
                    mb_x0 = menubar_x0_; mb_x1 = menubar_x1_; mb_h = menubar_h_;
                }
            }
        }

        struct Out { uint32_t wid; int pw, ph, y0, y1; bool full; std::vector<uint8_t> px; double radius = 24; int bar_h_px = 0; double scale = 1.0; uint8_t skirt_bg[4]{0, 0, 0, 255}; };
        std::vector<Out> outs;
        for (const GuestWin& g : list) {
            int px = static_cast<int>(g.x * sx), py = static_cast<int>(g.y * sy);
            int pw = static_cast<int>(g.w * sx), ph = static_cast<int>(g.h * sy);
            const bool is_menubar = g.wid == kMenuBarWid;
            if (px < 0) { pw += px; px = 0; }
            if (py < 0) { ph += py; py = 0; }
            if (!is_menubar && px + pw > fw) pw = fw - px;
            if (!is_menubar && py + ph > fh) ph = fh - py;
            if (pw <= 0 || ph <= 0) continue;
            // While a window is moving inside the runtime, its reported bounds trail the pixels;
            // presenting then would show the wrong area (flicker). Wait until it settles.
            if (now_ms() - g.changed_ms < 60) continue;
            // An app moving or resizing its own window (a player fitting a new video, a window
            // animating open or to a new size) reports its bounds after the pixels have already
            // moved, frame by frame, so each crop in between held a strip of the macOS desktop
            // at one edge. Keep the last whole frame until the bounds have stopped changing.
            // A resize the user drags on Windows stays live: there the pixels follow the edge.
            const bool user_resizing = resizing == (kIdBase | g.wid);
            if (app_layer(g.layer) && !user_resizing && prev.count(g.wid) && now_ms() - g.changed_ms < 250) continue;
            auto geom = std::make_tuple(px, py, pw, ph);
            bool geom_changed = prev_geom[g.wid] != geom;
            // Nothing changed inside this window: no work at all.
            const bool must_redo = settled && redo.count(g.wid);
            if (!must_redo && !geom_changed && prev.count(g.wid) && !(dx0 < px + pw && px < dx1 && dy0 < py + ph && py < dy1)) continue;
            if (settled) redo.erase(g.wid); else redo.insert(g.wid);
            // Parts covered by other windows inside the runtime (crop-relative pixel rects).
            // Those pixels belong to the other app; they're masked below.
            struct Rc { int x0, y0, x1, y1; };
            std::vector<Rc> cover;
            std::vector<Rc> own;   // the app's own pop-ups, menus and sheets above it (shown as they are)
            for (const GuestWin& w2 : list) {
                if (w2.wid == g.wid || w2.z <= g.z || w2.wid == kMenuBarWid) continue;   // WSM's bar: not in the runtime
                // The app's own dropdowns, popovers, sheets and menus: nothing foreign to hide
                // (their own Windows window covers that spot), and masking them froze the parent
                // around them, e.g. Safari's address bar above its Favorites dropdown.
                // Except menus opened from WSM's menu bar: on Windows they hang from the bar, so
                // their pixels inside the app's window would show as a second copy of the menu.
                if (w2.pid == g.pid && !w2.menubar_child) {
                    int ox0 = static_cast<int>(w2.x * sx) - px, oy0 = static_cast<int>(w2.y * sy) - py;
                    int ox1 = static_cast<int>((w2.x + w2.w) * sx) - px, oy1 = static_cast<int>((w2.y + w2.h) * sy) - py;
                    ox0 = std::max(ox0, 0); oy0 = std::max(oy0, 0); ox1 = std::min(ox1, pw); oy1 = std::min(oy1, ph);
                    if (ox0 < ox1 && oy0 < oy1) own.push_back({ox0, oy0, ox1, oy1});
                    continue;
                }
                // Plus its shadow, which macOS draws outside the window's bounds (deeper below).
                // Use raw guest bounds for menu windows so no part of a menu can leak through into
                // the app window underneath it.
                const int w2x = w2.raw_w > 0 ? w2.raw_x : w2.x;
                const int w2y = w2.raw_h > 0 ? w2.raw_y : w2.y;
                const int w2w = w2.raw_w > 0 ? w2.raw_w : w2.w;
                const int w2h = w2.raw_h > 0 ? w2.raw_h : w2.h;
                const int sh_side = app_layer(w2.layer) ? 28 : 12, sh_below = app_layer(w2.layer) ? 44 : 16;
                int ox0 = static_cast<int>((w2x - sh_side) * sx) - px, oy0 = static_cast<int>((w2y - sh_side) * sy) - py;
                int ox1 = static_cast<int>((w2x + w2w + sh_side) * sx) - px, oy1 = static_cast<int>((w2y + w2h + sh_below) * sy) - py;
                ox0 = std::max(ox0, 0); oy0 = std::max(oy0, 0); ox1 = std::min(ox1, pw); oy1 = std::min(oy1, ph);
                if (ox0 < ox1 && oy0 < oy1) cover.push_back({ox0, oy0, ox1, oy1});
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (auto wi = wins_.find(g.wid); wi != wins_.end()) wi->second.covered_rects = static_cast<int>(cover.size());
            }
            Out o{g.wid, pw, ph, 0, ph - 1, true, {}};
            o.scale = std::min(sx, sy);
            // #288's continuous-curve radii for app windows and menus, #291's for the menu bar;
            // the whole desktop (#223) is square.
            o.radius = full.count(g.wid) || g.wid == kDesktopWid ? 0.0
                     : (app_layer(g.layer) ? 28.0 : (g.menubar_child || g.layer == 101 ? 16.0 : 10.0)) * o.scale;
            o.px.resize(static_cast<size_t>(pw) * ph * 4);
            const size_t stride = static_cast<size_t>(pw) * 4;
            if (is_menubar) {
                // Pad menu items right of the rounded top-left corner and extend the bar's
                // background across the full app window width without pulling in status icons.
                const int bar_rows = std::clamp(mb_h > 0 ? static_cast<int>(std::lround(mb_h * sy)) : ph, 1, std::min(ph, fh - py));
                const int pad_l = std::min(pw, static_cast<int>(std::lround(kMenuBarPadL * sx)));
                const int items_w = std::clamp(static_cast<int>((mb_x1 - mb_x0) * sx), 0, std::min(pw - pad_l, fw - px));
                // Sample empty bar colour from screen centre so hovering the last menu item
                // ("Help") never streaks its highlight pill across the rest of the bar.
                const int bg_x = std::clamp(fw / 2, 0, fw - 1);
                for (int row = 0; row < bar_rows; ++row) {
                    const uint8_t* r = src + (static_cast<size_t>(py + row) * fw + px) * bpp;
                    uint8_t* d = &o.px[row * stride];
                    if (bpp == 4) {
                        const uint8_t* bgp = src + (static_cast<size_t>(py + row) * fw + bg_x) * 4;
                        for (int c = 0; c < pad_l; ++c) {
                            uint8_t* outp = d + static_cast<size_t>(c) * 4;
                            outp[0] = bgp[0]; outp[1] = bgp[1]; outp[2] = bgp[2]; outp[3] = 255;
                        }
                        if (items_w > 0) std::memcpy(d + static_cast<size_t>(pad_l) * 4, r, static_cast<size_t>(items_w) * 4);
                        for (int c = pad_l + items_w; c < pw; ++c) {
                            uint8_t* outp = d + static_cast<size_t>(c) * 4;
                            outp[0] = bgp[0]; outp[1] = bgp[1]; outp[2] = bgp[2]; outp[3] = 255;
                        }
                    } else {
                        const uint8_t* bgp = src + (static_cast<size_t>(py + row) * fw + bg_x) * 3;
                        for (int c = 0; c < pad_l; ++c, d += 4) { d[0] = bgp[2]; d[1] = bgp[1]; d[2] = bgp[0]; d[3] = 255; }
                        for (int c = 0; c < items_w; ++c, r += 3, d += 4) { d[0] = r[2]; d[1] = r[1]; d[2] = r[0]; d[3] = 255; }
                        for (int c = pad_l + items_w; c < pw; ++c, d += 4) { d[0] = bgp[2]; d[1] = bgp[1]; d[2] = bgp[0]; d[3] = 255; }
                    }
                }
                if (ph > bar_rows) {
                    o.bar_h_px = bar_rows;
                    const uint8_t* last_bg = &o.px[static_cast<size_t>(bar_rows - 1) * stride + static_cast<size_t>(pw - 1) * 4];
                    o.skirt_bg[0] = last_bg[0]; o.skirt_bg[1] = last_bg[1]; o.skirt_bg[2] = last_bg[2]; o.skirt_bg[3] = 255;
                }
            } else {
                for (int row = 0; row < ph; ++row) {
                    const uint8_t* r = src + (static_cast<size_t>(py + row) * fw + px) * bpp;
                    if (bpp == 4) { std::memcpy(&o.px[row * stride], r, stride); continue; }
                    uint8_t* d = &o.px[row * stride];
                    for (int c = 0; c < pw; ++c, r += 3, d += 4) { d[0] = r[2]; d[1] = r[1]; d[2] = r[0]; d[3] = 255; }
                }
            }
            // A menu from WSM's bar: find its panel inside its window once (see trim_l). The panel
            // is the one colour that fills most of the middle; columns and rows where that colour
            // is common are the panel's. Outside it lay whatever was behind (Terminal's text).
            if (g.lights_unchecked) {
                const bool window = has_traffic_lights(o.px, pw, ph, o.scale);
                std::lock_guard<std::mutex> lk(mu_);
                if (auto wi = wins_.find(g.wid); wi != wins_.end()) {
                    GuestWin& m = wi->second;
                    m.lights_unchecked = false;
                    if (window) {
                        m.toolbar_popup = m.popup_stays = false;
                        m.popup_parent = 0;
                        m.layer = 0;
                        m.created = false;
                        compositor_.destroy_window(kIdBase | g.wid);
                        sync_host_window(m);
                    }
                }
                if (window) continue;   // drawn as a window of its own from the next round on
            }
            if ((g.menubar_child || g.layer == 101) && !g.trim_known && pw > 40 && ph > 40) {
                std::map<uint32_t, int> hist;
                for (int row = ph * 3 / 10; row < ph * 7 / 10; row += 2)
                    for (int c = pw * 3 / 10; c < pw * 7 / 10; c += 2) {
                        const uint8_t* q = &o.px[(static_cast<size_t>(row) * pw + c) * 4];
                        hist[q[0] | (q[1] << 8) | (q[2] << 16)]++;
                    }
                uint32_t bg = 0; int best = 0;
                for (auto& [k, n] : hist) if (n > best) { best = n; bg = k; }
                // If macOS is still mid-switch and hasn't painted the menu yet (pure dark backdrop),
                // retry on the next frame instead of locking in bogus trim margins.
                const bool dark_bg = (bg & 255) < 28 && ((bg >> 8) & 255) < 28 && ((bg >> 16) & 255) < 28;
                if (dark_bg && now_ms() - g.changed_ms < 200) continue;
                auto panel_px = [&](int c, int row) {
                    const uint8_t* q = &o.px[(static_cast<size_t>(row) * pw + c) * 4];
                    return std::abs(q[0] - static_cast<int>(bg & 255)) <= 8 && std::abs(q[1] - static_cast<int>((bg >> 8) & 255)) <= 8 &&
                           std::abs(q[2] - static_cast<int>((bg >> 16) & 255)) <= 8;
                };
                std::vector<int> col(pw, 0), rowc(ph, 0);
                for (int row = 0; row < ph; ++row)
                    for (int c = 0; c < pw; ++c)
                        if (panel_px(c, row)) { col[c]++; rowc[row]++; }
                const int cmax = *std::max_element(col.begin(), col.end()), rmax = *std::max_element(rowc.begin(), rowc.end());
                int l = 0, r = pw - 1, t = 0, b = ph - 1;
                // Walk inward only through transparent shadow (< 15% panel background), so short
                // submenus with dense text (e.g. 2-item Services menus) are never cropped mid-label.
                while (l < r && col[l] * 100 < cmax * 15) ++l;
                while (r > l && col[r] * 100 < cmax * 15) --r;
                while (t < b && rowc[t] * 100 < rmax * 15) ++t;
                while (b > t && rowc[b] * 100 < rmax * 15) --b;
                std::lock_guard<std::mutex> lk(mu_);
                if (auto wi = wins_.find(g.wid); wi != wins_.end() && wi->second.raw_w == g.raw_w && wi->second.raw_h == g.raw_h) {
                    GuestWin& m = wi->second;
                    m.trim_known = true;
                    // Only a clear frame of see-through margin is cut (a menu over a page of
                    // its own colour shows as it was).
                    const int cx = static_cast<int>(-std::min(m.raw_x, 0) * sx);   // cols cut off left of the screen
                    const int cy = static_cast<int>(-std::min(m.raw_y, 0) * sy);   // rows cut off above the screen
                    int tl = static_cast<int>((l + cx) / sx), tr = static_cast<int>((pw - 1 - r) / sx);
                    int tt = static_cast<int>((t + cy) / sy), tb = static_cast<int>((ph - 1 - b) / sy);
                    // macOS 27 wraps menus in a ~75 pt transparent shadow border on all four sides
                    // (symmetric horizontally and vertically), whereas macOS 26 reports exact panel
                    // bounds. Only trim when all four sides show a clear symmetric shadow border so
                    // translucent Liquid Glass menus straddling dark desktop and light app windows
                    // are never cropped.
                    const bool has_shadow_frame = tl > 10 && tr > 10 && tt > 10 && tb > 10 &&
                                                  std::abs(tl - tr) <= 25 && std::abs(tt - tb) <= 35;
                    int trim_l = has_shadow_frame ? tl + 1 : 0;
                    int trim_r = has_shadow_frame ? tr + 1 : 0;
                    int trim_t = has_shadow_frame ? tt + 1 : 0;
                    int trim_b = has_shadow_frame ? tb + 1 : 0;
                    if (m.raw_w - trim_l - trim_r < 60 || m.raw_h - trim_t - trim_b < 24) {
                        trim_l = trim_r = trim_t = trim_b = 0;
                    }
                    if (trim_l > 0 || trim_r > 0 || trim_t > 0 || trim_b > 0) {
                        m.trim_l = trim_l; m.trim_r = trim_r; m.trim_t = trim_t; m.trim_b = trim_b;
                        m.x = m.raw_x + trim_l; m.y = m.raw_y + trim_t;
                        m.w = m.raw_w - trim_l - trim_r; m.h = m.raw_h - trim_t - trim_b;
                    }
                    m.changed_ms = 0;
                    sync_host_window(m);
                }
                continue;   // next round crops the panel alone
            }
            auto pit = clean.find(g.wid);
            const bool have_prev = pit != clean.end() && pit->second.size() == o.px.size();
            uint8_t fill[4] = {236, 236, 236, 255};
            if (!cover.empty() || (!own.empty() && !have_prev)) {
                // Keep this window's own last pixels there; never seen yet: its own background
                // (most common colour of a row through its uncovered content).
                if (!have_prev) {
                    std::map<uint32_t, int> hist;
                    for (int row = std::min(ph - 1, 60); row < ph; row += std::max(1, ph / 16))
                        for (int c = 0; c < pw; c += 3) {
                            bool hid = false;
                            for (auto& rc : cover) hid |= c >= rc.x0 && c < rc.x1 && row >= rc.y0 && row < rc.y1;
                            if (hid) continue;
                            const uint8_t* q = &o.px[(static_cast<size_t>(row) * pw + c) * 4];
                            hist[q[0] | (q[1] << 8) | (q[2] << 16)]++;
                        }
                    int best = 0;
                    for (auto& [k, n] : hist)
                        if (n > best) { best = n; fill[0] = k & 255; fill[1] = (k >> 8) & 255; fill[2] = (k >> 16) & 255; }
                }
            }
            if (!cover.empty()) {
                for (auto& rc : cover)
                    for (int row = rc.y0; row < rc.y1; ++row) {
                        uint8_t* d = &o.px[(static_cast<size_t>(row) * pw + rc.x0) * 4];
                        const size_t n = static_cast<size_t>(rc.x1 - rc.x0) * 4;
                        if (have_prev) std::memcpy(d, &pit->second[(static_cast<size_t>(row) * pw + rc.x0) * 4], n);
                        else for (size_t i = 0; i < n; i += 4) std::memcpy(d + i, fill, 4);
                    }
            }
            if (settled) {
                // The stack is settled: these pixels are its own, except where its own pop-ups,
                // menus and sheets sit. Those are kept as they were before, so a covered part
                // never shows one again after it closed: Safari's address suggestions came back
                // inside Safari wherever another app covered it (#248).
                std::vector<uint8_t> keep = o.px;
                for (auto& rc : own)
                    for (int row = rc.y0; row < rc.y1; ++row) {
                        uint8_t* d = &keep[(static_cast<size_t>(row) * pw + rc.x0) * 4];
                        const size_t n = static_cast<size_t>(rc.x1 - rc.x0) * 4;
                        if (have_prev) std::memcpy(d, &pit->second[(static_cast<size_t>(row) * pw + rc.x0) * 4], n);
                        else for (size_t i = 0; i < n; i += 4) std::memcpy(d + i, fill, 4);
                    }
                // Promote the frame saved earlier if a list read after it (two reads on: the one
                // running then may have begun before it) still shows this stack, then save this one.
                const uint64_t seq = list_seq_.load();
                auto pc = pending_clean.find(g.wid);
                if (pc != pending_clean.end() && pc->second.px.size() == keep.size() &&
                    seq >= pc->second.seq + 2 && stack_changed_ms_.load() < pc->second.at)
                    clean[g.wid] = std::move(pc->second.px);
                if (pc == pending_clean.end() || pc->second.px.empty() || pc->second.px.size() != keep.size() ||
                    stack_changed_ms_.load() >= pc->second.at)
                    pending_clean[g.wid] = Pending{std::move(keep), seq, now_ms()};
            } else {
                pending_clean.erase(g.wid);   // taken while the stack moved: may hold another app
                if (auto ci = clean.find(g.wid); ci != clean.end() && ci->second.size() != o.px.size()) clean.erase(ci);
            }
            prev_geom[g.wid] = geom;
            outs.push_back(std::move(o));
        }
        if (fb_lock.owns_lock()) fb_lock.unlock();  // the VNC thread may write again

        for (Out& o : outs) {
            const size_t stride = static_cast<size_t>(o.pw) * 4;
            if (o.wid == kMenuBarWid && o.bar_h_px > 0) {
                // Top bar: round only the top-left and top-right corners; leave the bottom flat
                // and extend two concave corner cusps downward that hug the app window's rounded
                // top corners while staying transparent (click-through) over the window itself.
                for (size_t i = 3; i < static_cast<size_t>(o.bar_h_px) * stride; i += 4) o.px[i] = 255;
                std::memset(o.px.data() + static_cast<size_t>(o.bar_h_px) * stride, 0,
                            static_cast<size_t>(o.ph - o.bar_h_px) * stride);
                auto eval_cubic = [](double a, double b, double c, double d, double t) {
                    const double u = 1.0 - t;
                    return u * u * u * a + 3.0 * u * u * t * b + 3.0 * u * t * t * c + t * t * t * d;
                };
                auto cont_x = [&](double y_norm) {
                    if (y_norm <= 0.0) return 1.52866483;
                    if (y_norm >= 1.52866483) return 0.0;
                    struct Seg { double x0, y0, x1, y1, x2, y2, x3, y3; };
                    static constexpr Seg kSegs[3] = {
                        {1.52866483, 0.0, 1.08849323, 0.0, 0.86840689, 0.0, 0.63149399, 0.07491100},
                        {0.63149399, 0.07491100, 0.37282392, 0.16906013, 0.16906013, 0.37282392, 0.07491100, 0.63149399},
                        {0.07491100, 0.63149399, 0.0, 0.86840689, 0.0, 1.08849323, 0.0, 1.52866483},
                    };
                    for (const auto& s : kSegs) {
                        if (y_norm >= s.y0 && y_norm <= s.y3) {
                            double lo = 0.0, hi = 1.0;
                            for (int k = 0; k < 16; ++k) {
                                const double mid = 0.5 * (lo + hi);
                                if (eval_cubic(s.y0, s.y1, s.y2, s.y3, mid) < y_norm) lo = mid; else hi = mid;
                            }
                            return eval_cubic(s.x0, s.x1, s.x2, s.x3, 0.5 * (lo + hi));
                        }
                    }
                    return 0.0;
                };
                // 1. Round top-left and top-right corners of the menu bar itself.
                const double r_top = std::min(18.0 * o.scale, std::min(o.bar_h_px, o.pw / 2) / 1.52866483);
                const int top_ext = std::min(static_cast<int>(std::ceil(r_top * 1.52866483)), std::min(o.bar_h_px, o.pw / 2));
                if (r_top >= 1.0 && top_ext > 0) {
                    std::vector<double> tb(static_cast<size_t>(top_ext) * 4);
                    for (int i = 0; i < top_ext * 4; ++i) tb[static_cast<size_t>(i)] = r_top * cont_x(((i + 0.5) / 4.0) / r_top);
                    for (int y = 0; y < top_ext; ++y) {
                        for (int x = 0; x < top_ext; ++x) {
                            double cov = 1.0;
                            if (y <= x) {
                                const double b0 = tb[static_cast<size_t>(x) * 4];
                                if (y >= b0) break;
                                cov = 0.25 * (std::clamp(y + 1.0 - b0, 0.0, 1.0) + std::clamp(y + 1.0 - tb[static_cast<size_t>(x) * 4 + 1], 0.0, 1.0) +
                                              std::clamp(y + 1.0 - tb[static_cast<size_t>(x) * 4 + 2], 0.0, 1.0) + std::clamp(y + 1.0 - tb[static_cast<size_t>(x) * 4 + 3], 0.0, 1.0));
                            } else {
                                const double b0 = tb[static_cast<size_t>(y) * 4];
                                if (x >= b0) continue;
                                cov = 0.25 * (std::clamp(x + 1.0 - b0, 0.0, 1.0) + std::clamp(x + 1.0 - tb[static_cast<size_t>(y) * 4 + 1], 0.0, 1.0) +
                                              std::clamp(x + 1.0 - tb[static_cast<size_t>(y) * 4 + 2], 0.0, 1.0) + std::clamp(x + 1.0 - tb[static_cast<size_t>(y) * 4 + 3], 0.0, 1.0));
                            }
                            if (cov >= 1.0) continue;
                            for (int xx : {x, o.pw - 1 - x}) {
                                auto* p = &o.px[(static_cast<size_t>(y) * o.pw + xx) * 4];
                                for (int c = 0; c < 4; ++c) p[c] = static_cast<uint8_t>(p[c] * cov + 0.5);
                            }
                        }
                    }
                }
                // 2. Concave skirt hugging the app window's 28 pt continuous rounded top corners.
                const int skirt_h = o.ph - o.bar_h_px;
                const double r_win = std::min(28.0 * o.scale, std::min(skirt_h, o.pw / 2) / 1.52866483);
                const int win_ext = std::min(static_cast<int>(std::ceil(r_win * 1.52866483)), std::min(skirt_h, o.pw / 2));
                if (r_win >= 1.0 && win_ext > 0) {
                    std::vector<double> wb(static_cast<size_t>(win_ext) * 4);
                    for (int i = 0; i < win_ext * 4; ++i) wb[static_cast<size_t>(i)] = r_win * cont_x(((i + 0.5) / 4.0) / r_win);
                    for (int sy_i = 0; sy_i < win_ext; ++sy_i) {
                        for (int x = 0; x < win_ext; ++x) {
                            double wcov = 1.0;
                            if (sy_i <= x) {
                                const double b0 = wb[static_cast<size_t>(x) * 4];
                                if (sy_i >= b0) break;
                                wcov = 0.25 * (std::clamp(sy_i + 1.0 - b0, 0.0, 1.0) + std::clamp(sy_i + 1.0 - wb[static_cast<size_t>(x) * 4 + 1], 0.0, 1.0) +
                                               std::clamp(sy_i + 1.0 - wb[static_cast<size_t>(x) * 4 + 2], 0.0, 1.0) + std::clamp(sy_i + 1.0 - wb[static_cast<size_t>(x) * 4 + 3], 0.0, 1.0));
                            } else {
                                const double b0 = wb[static_cast<size_t>(sy_i) * 4];
                                if (x >= b0) continue;
                                wcov = 0.25 * (std::clamp(x + 1.0 - b0, 0.0, 1.0) + std::clamp(x + 1.0 - wb[static_cast<size_t>(sy_i) * 4 + 1], 0.0, 1.0) +
                                               std::clamp(x + 1.0 - wb[static_cast<size_t>(sy_i) * 4 + 2], 0.0, 1.0) + std::clamp(x + 1.0 - wb[static_cast<size_t>(sy_i) * 4 + 3], 0.0, 1.0));
                            }
                            if (wcov >= 1.0) continue;
                            const double a = std::clamp((1.0 - wcov) * 1.15, 0.0, 1.0);
                            const int yy = o.bar_h_px + sy_i;
                            for (int xx : {x, o.pw - 1 - x}) {
                                auto* p = &o.px[(static_cast<size_t>(yy) * o.pw + xx) * 4];
                                for (int c = 0; c < 4; ++c) p[c] = static_cast<uint8_t>(o.skirt_bg[c] * a + 0.5);
                            }
                        }
                    }
                }
            } else {
                if (bpp == 4) for (size_t i = 3; i < o.px.size(); i += 4) o.px[i] = 255;
                round_window_pixels(o.px.data(), o.pw, o.ph, o.radius);
            }
            // Only upload the rows that changed since the last frame of this window.
            auto& last = prev[o.wid];
            o.full = last.size() != o.px.size();
            if (!o.full) {
                while (o.y0 < o.ph && std::memcmp(&last[o.y0 * stride], &o.px[o.y0 * stride], stride) == 0) ++o.y0;
                if (o.y0 == o.ph) continue;  // unchanged
                while (o.y1 > o.y0 && std::memcmp(&last[o.y1 * stride], &o.px[o.y1 * stride], stride) == 0) --o.y1;
            }
            bool ok = o.full ? compositor_.present_bgra_frame(kIdBase | o.wid, o.pw, o.ph, o.pw * 4, o.px.data())
                             : compositor_.present_bgra_frame(kIdBase | o.wid, o.pw, o.ph, o.pw * 4, o.px.data(),
                                                              0, o.y0, o.pw, o.y1 - o.y0 + 1);
            if (!ok) continue;
            frames_.fetch_add(1);
            if (diag_wait_.exchange(false)) diag_lat_ms_.store(now_ms() - last_input_ms_.load());
            // Find the yellow/green title-bar buttons (BGRA) in the top-left corner.
            if (o.full || o.y0 < 56) {
                long yx = 0, yy = 0, yn = 0, gx = 0, gy = 0, gn = 0;
                for (int ry = 0; ry < std::min(o.ph, 56); ++ry)
                    for (int rx = 0; rx < std::min(o.pw, 110); ++rx) {
                        const uint8_t* q = &o.px[(static_cast<size_t>(ry) * o.pw + rx) * 4];
                        if (q[3] < 200) continue;
                        if (q[2] > 220 && q[1] > 150 && q[1] < 215 && q[0] < 110) { yx += rx; yy += ry; ++yn; }
                        else if (q[1] > 160 && q[2] < 130 && q[0] < 130) { gx += rx; gy += ry; ++gn; }
                    }
                std::lock_guard<std::mutex> lk2(mu_);
                auto w = wins_.find(o.wid);
                if (w != wins_.end()) {
                    if (yn > 30) { w->second.min_x = static_cast<int>(yx / yn); w->second.min_y = static_cast<int>(yy / yn); }
                    if (gn > 30) { w->second.zoom_x = static_cast<int>(gx / gn); w->second.zoom_y = static_cast<int>(gy / gn); }
                }
            }
            {
                std::lock_guard<std::mutex> lk(frame_mu_);
                Frame& fr = frames_by_win_[o.wid];
                fr.w = o.pw; fr.h = o.ph; fr.px = o.px;
            }
            last = std::move(o.px);
        }

        if (vnc) {
            // Event driven: wake when QEMU sends changed pixels or the window list changes.
            std::unique_lock<std::mutex> lk(cap_mu_);
            cap_cv_.wait_for(lk, std::chrono::milliseconds(100), [&] { return cap_kick_.exchange(false); });
        } else {
            // Screendumps: as fast as they come while the user types or clicks; ~6 fps otherwise
            // (only when VNC isn't available).
            int64_t budget = typing ? 0 : 160;   // typing: dump_loop paces it
            int64_t spent = now_ms() - t0;
            if (typing) diag_cycle_ms_.store(spent);
            if (spent < budget) {
                std::unique_lock<std::mutex> lk(cap_mu_);
                cap_cv_.wait_for(lk, std::chrono::milliseconds(budget - spent), [&] { return cap_kick_.exchange(false); });
            }
        }
    }
}

void WindowStreamer::queue_events(const std::string& events_json, bool urgent) {
    const int64_t now = now_ms();
    last_activity_ms_.store(now);
    if (urgent) {
        last_input_ms_.store(now);
        if (events_json.find("\"down\":true") != std::string::npos) last_press_ms_.store(now);
    }
    {
        std::lock_guard<std::mutex> lk(in_mu_);
        in_q_.push_back(events_json);
    }
    in_cv_.notify_one();
}

void WindowStreamer::queue_abs(int gx, int gy, bool urgent) {
    int sw, sh;
    { std::lock_guard<std::mutex> lk(mu_); sw = screen_w_; sh = screen_h_; }
    if (gx < 0) gx = 0;
    if (gy < 0) gy = 0;
    if (gx >= sw) gx = sw - 1;
    if (gy >= sh) gy = sh - 1;
    long ax = static_cast<long>(gx) * 32767 / (sw - 1);
    long ay = static_cast<long>(gy) * 32767 / (sh - 1);
    queue_events("M{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + std::to_string(ax) +
                 "}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + std::to_string(ay) + "}}", urgent);
}

void WindowStreamer::input_loop() {
    raise_thread_priority();
    // Its own QMP connection, kept open: every key and click paid a connect and handshake.
    const std::string vmd = root_ + np("\\runtime\\reims-ctl\\vms\\wsm-default");
    wsm::core::QmpSession qmp(vmd + np("\\wsm-in.sock"), vmd + np("\\qmp.sock"));
    std::set<std::string> held_keys;
    [[maybe_unused]] bool button_held = false;
    InputCadence cadence;
#ifdef _WIN32
    HANDLE input_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!input_timer) input_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
#endif
    while (running_.load()) {
        std::deque<std::string> batch;
        {
            std::unique_lock<std::mutex> lk(in_mu_);
            in_cv_.wait_for(lk, std::chrono::milliseconds(200), [&] { return !in_q_.empty() || !running_.load(); });
            batch.swap(in_q_);
        }
        if (batch.empty()) continue;
        for (const auto& events : synchronized_input_batches(batch)) {
            const auto delay = cadence.wait_ms(events, now_ms());
            if (delay > 0) {
#ifdef _WIN32
                LARGE_INTEGER due{}; due.QuadPart = -delay * 10000;
                if (input_timer && SetWaitableTimer(input_timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(input_timer, static_cast<DWORD>(delay + 20));
                else sleep_ms(static_cast<uint64_t>(delay));
#else
                sleep_ms(static_cast<uint64_t>(delay));   // high-resolution already, no 15.6 ms tick
#endif
            }
            std::string resp;
            const auto key = input_key_code(events);
            if (!key.empty() && events.find("\"down\":true") != std::string::npos) held_keys.insert(key);
            if (key.empty() && !InputCadence::wheel(events) && events.find("\"btn\"") != std::string::npos)
                button_held = events.find("\"down\":true") != std::string::npos;
            // QEMU's main loop can stall for a moment (disk I/O on a slow drive, a busy guest):
            // wait longer for the acknowledgement and try again. The rest of the batch is never
            // dropped: it used to be (break), together with the key releases queued in it, so
            // letters went missing and keys stayed down in macOS ("the keyboard is stuck").
            const std::string cmd = "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[" + events + "]}}";
            bool delivered = qmp.execute(cmd, resp, 3000);
            for (int retry = 0; !delivered && retry < 2 && running_.load(); ++retry) {
                sleep_ms(50);
                delivered = qmp.execute(cmd, resp, 3000);
            }
            if (!delivered) {
                wsm::core::LogTo(root_, "window-stream.log")
                    << "input-send-event not acknowledged after retries: " << resp.substr(0, 200) << "\n";
                continue;   // a key release follows in the queue; nothing is thrown away
            }
            if (!key.empty() && events.find("\"down\":false") != std::string::npos) held_keys.erase(key);
            cadence.delivered(events, now_ms());
            if (events.find("\"down\"") != std::string::npos) {
                // Capture after delivery, not before QEMU receives the click/key.
                diag_wait_.store(true); cap_kick_.store(true); cap_cv_.notify_one();
            }
        }
    }
#ifdef _WIN32
    if (input_timer) CloseHandle(input_timer);
#else
    // WSM ends (or hands over to a new daemon) with a key or button down: its release would come
    // after the last event read here, and the next daemon knows nothing of it.
    if (!held_keys.empty() || button_held) {
        std::string resp;
        qmp.execute("{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[" + released_input_events(held_keys) + "]}}", resp, 500);
    }
#endif
}

bool WindowStreamer::on_mouse_move(const proto::InputMouseMoveEvent& ev) {
    GuestWin g;
#ifndef _WIN32
    if (ev.window_id & kIdBase) note_pointer(ev.window_id, ev.x, ev.y);
    if (ev.x == kPointerLeft && ev.y == kPointerLeft) return (ev.window_id & kIdBase) != 0;
    note_host_modifiers(ev.modifiers);
#endif
    if (!lookup(ev.window_id, g)) return false;
    int gx = g.x + ev.x;
    if (g.wid == kMenuBarWid) {
        std::lock_guard<std::mutex> lk(mu_);
        if (ev.y >= menubar_h_ || ev.x < kMenuBarPadL) return true;
        gx = g.x + ev.x - kMenuBarPadL;
        if (menubar_x1_ > menubar_x0_) gx = std::min(gx, menubar_x1_);
    }
    // Hover alone stays on VNC (no screendump churn), but right after a click, key or scroll
    // the pointer is usually walking through a menu or popover: keep frames fast meanwhile.
    queue_abs(gx, g.y + ev.y, now_ms() - last_press_ms_.load() < 2500);
    return true;
}

bool WindowStreamer::on_mouse_button(const proto::InputMouseButtonEvent& ev) {
    GuestWin g;
    if (!lookup(ev.window_id, g)) return false;
    if (ev.button > 2) return true;
    const uint32_t bit = 1u << ev.button;
#ifndef _WIN32
    note_host_button(ev);
#endif
    if (g.wid == kMenuBarWid && ev.pressed) menubar_click_ms_.store(now_ms());
    release_held_input(false, {}, static_cast<int>(ev.button));
    if (!ev.pressed && (suppressed_buttons_.fetch_and(~bit) & bit)) return true;
    int gx = g.x + ev.x;
    if (g.wid == kMenuBarWid) {
        std::lock_guard<std::mutex> lk(mu_);
        if (ev.y >= menubar_h_ || ev.x < kMenuBarPadL) return true;
        gx = g.x + ev.x - kMenuBarPadL;
        if (menubar_x1_ > menubar_x0_) gx = std::min(gx, menubar_x1_);
    }
    if (ev.pressed) suppressed_buttons_.fetch_and(~bit);   // of a press whose release never came
    if (ev.pressed && !focus_guest_window(g, true, gx, g.y + ev.y)) {
        suppressed_buttons_.fetch_or(bit); return true;
    }
    if (ev.pressed && ev.button == 0 && app_layer(g.layer) && ev.x >= 0 && ev.x < 90 && ev.y >= 0 && ev.y < 44) {
        std::lock_guard<std::mutex> lk(mu_);   // the red close button area of the title bar
        user_close_ms_[g.pid] = now_ms();
    }
    queue_abs(gx, g.y + ev.y);
    {
        std::lock_guard<std::mutex> lk(held_mu_);
        if (ev.pressed) held_buttons_ |= bit;
        else held_buttons_ &= ~bit;
    }
    const char* b = ev.button == 1 ? "right" : ev.button == 2 ? "middle" : "left";
    queue_events(std::string("E{\"type\":\"btn\",\"data\":{\"down\":") + (ev.pressed ? "true" : "false") +
                 ",\"button\":\"" + b + "\"}}");
    return true;
}

bool WindowStreamer::on_scroll(const proto::InputScrollEvent& ev) {
    GuestWin g;
    if (!lookup(ev.window_id, g)) return false;
#ifndef _WIN32
    note_host_modifiers(ev.modifiers);
#endif
    release_held_input(false);
    if (!focus_guest_window(g, true, g.x + ev.x, g.y + ev.y)) return true;
    queue_abs(g.x + ev.x, g.y + ev.y);
    // Sideways scrolling: QEMU's USB tablet has one wheel only (no AC Pan), and macOS scrolls
    // sideways for Shift + wheel. Windows' "right" is the wheel's "down" with Shift held.
    const bool sideways = ev.delta_x != 0.0f && ev.delta_y == 0.0f;
    float& remainder = sideways ? hwheel_remainder_ : wheel_remainder_;
    remainder += sideways ? -ev.delta_x : ev.delta_y;
    int steps = static_cast<int>(remainder);
    remainder -= steps;
    if (steps == 0) return true;
    bool add_shift = false;
    if (sideways) {
        std::lock_guard<std::mutex> lk(held_mu_);
        add_shift = !held_keys_.count("shift") && !held_keys_.count("shift_r");
    }
    // The input thread waits for the keyboard's report before the wheel's, and back (InputCadence).
    if (add_shift) queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"shift\"}}}");
    const char* b = steps > 0 ? "wheel-up" : "wheel-down";
    // One queued item, and one HID report, per notch: macOS barely scrolls for a report that
    // carries several (see synchronized_input_batches).
    for (int i = 0; i < std::abs(steps); ++i)
        queue_events(std::string("W{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"") + b +
                     "\"}},{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"" + b + "\"}}");
    if (add_shift) queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"shift\"}}}");
    return true;
}

// Releases in the runtime what it holds but Windows no longer does (all = everything held).
void WindowStreamer::release_held_input(bool all, const std::string& except_key, int except_button) {
#ifdef _WIN32
    auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
#endif
    std::vector<std::string> keys;
    std::vector<const char*> buttons;
    {
        std::lock_guard<std::mutex> lk(held_mu_);
#ifndef _WIN32
        if (all) { host_keys_.clear(); host_mods_seen_ = 0; host_buttons_ = 0; }
        auto down = [&](int code) { return host_keys_.count(static_cast<uint32_t>(code)) != 0; };
#endif
        for (auto it = held_keys_.begin(); it != held_keys_.end();) {
            if (it->first != except_key && (all || !down(static_cast<int>(it->second)))) {
                keys.push_back(it->first);
                it = held_keys_.erase(it);
            } else {
                ++it;
            }
        }
        const char* names[3] = {"left", "right", "middle"};
#ifdef _WIN32
        // GetAsyncKeyState reads the physical buttons; Windows' button swap maps them.
        const bool swap = GetSystemMetrics(SM_SWAPBUTTON) != 0;
        const int vks[3] = {swap ? VK_RBUTTON : VK_LBUTTON, swap ? VK_LBUTTON : VK_RBUTTON, VK_MBUTTON};
        auto button_down = [&](int b) { return down(vks[b]); };
#else
        auto button_down = [&](int b) { return (host_buttons_ & (1u << b)) != 0; };
#endif
        for (int b = 0; b < 3; ++b) {
            if (!(held_buttons_ & (1u << b)) || b == except_button || (!all && button_down(b))) continue;
            held_buttons_ &= ~(1u << b);
            buttons.push_back(names[b]);
        }
    }
    for (const auto& q : keys) {
        if (q == "meta_l" || q == "meta_r") command_down_.store(false);
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}");
    }
    for (const char* b : buttons)
        queue_events(std::string("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"") + b + "\"}}");
}

void WindowStreamer::on_focus_lost() {
    release_held_input(true);
    // Focus left WSM for another Windows app (WS_EX_NOACTIVATE menu/bar clicks never trigger
    // this): hide the hover bar immediately and dismiss any open macOS dropdown menu so it
    // does not stay floating topmost over other Windows apps.
    focused_host_id_.store(0);
    bool has_menu = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [wid, g] : wins_) {
            if (wid != kMenuBarWid && !app_layer(g.layer) && !g.popup_stays) { has_menu = true; break; }
        }
    }
    if (has_menu) {
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"esc\"}}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"esc\"}}}");
    }
}

bool WindowStreamer::on_key(const proto::InputKeyEvent& ev) {
    if ((ev.window_id & kIdBase) == 0) return false;
#ifndef _WIN32
    note_host_key(ev);
    if (ev.pressed) run_pending_focus();   // the app must be in front before it gets the key
#endif
    std::string q = vk_to_qcode(ev.vk_code);
    if (q.empty()) return true;
    // Windows' auto-repeat (another key-down ~30 times a second while held): macOS repeats keys
    // itself. Forwarding them queued a 10 ms keyboard slot each, so the release of a held arrow
    // or Backspace waited behind them and the cursor ran on after the key was let go.
    if (ev.pressed && ev.repeat) {
        std::lock_guard<std::mutex> lk(held_mu_);
        if (held_keys_.count(q)) return true;
    }
    release_held_input(false, q);
    {
        std::lock_guard<std::mutex> lk(held_mu_);
        if (ev.pressed) held_keys_[q] = ev.vk_code;
        else held_keys_.erase(q);
    }
    if (q == "meta_l" || q == "meta_r") command_down_.store(ev.pressed != 0);
    if (ev.pressed && command_down_.load() && (q == "w" || q == "q")) {
        // Command+W / Command+Q: the frontmost app (top normal window) is being closed.
        std::lock_guard<std::mutex> lk(mu_);
        const GuestWin* top = nullptr;
        for (const auto& [wid, w] : wins_) if (app_layer(w.layer) && (!top || w.z > top->z)) top = &w;
        if (top) user_close_ms_[top->pid] = now_ms();
    }
    queue_events(std::string("E{\"type\":\"key\",\"data\":{\"down\":") + (ev.pressed ? "true" : "false") +
                 ",\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}");
    return true;
}

void WindowStreamer::debug_key(const std::string& q) {
    for (char c : q) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return;
    queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}");
    queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}");
}

static constexpr int kHitTransparent = -1;   // HTTRANSPARENT: the point belongs to what is behind

int WindowStreamer::hit_caption(uint64_t window_id, int x, int y) {
#ifndef _WIN32
    // Asked for each point the pointer reaches, the title bar's too, which get no on_mouse_move.
    if (window_id & kIdBase) note_pointer(window_id, x, y);
#endif
    if (is_desktop(window_id)) return 0;   // all of it is the Mac screen: input for macOS
    GuestWin g;
    if (!lookup(window_id, g)) return 0;
    {
        std::lock_guard<std::mutex> lock(frame_mu_);
        if (auto it = frames_by_win_.find(g.wid); it != frames_by_win_.end() && g.w > 0 && g.h > 0 &&
            x >= 0 && y >= 0 && x < g.w && y < g.h && !it->second.px.empty()) {
            const auto& frame = it->second;
            const int px = std::clamp(x * frame.w / g.w, 0, frame.w - 1);
            const int py = std::clamp(y * frame.h / g.h, 0, frame.h - 1);
            if (frame.px[(static_cast<size_t>(py) * frame.w + px) * 4 + 3] < 16) return kHitTransparent;
        }
    }
    if (!app_layer(g.layer)) return 0;
    std::lock_guard<std::mutex> lk(frame_mu_);
    auto it = frames_by_win_.find(g.wid);
    if (it == frames_by_win_.end() || g.w <= 0 || g.h <= 0 || it->second.px.empty()) return 0;
    const Frame& f = it->second;
    const int px = std::clamp(x * f.w / g.w, 0, f.w - 1);
    const int py = std::clamp(y * f.h / g.h, 0, f.h - 1);
    // macOS's yellow button minimizes the Windows window (in the runtime it would hide the
    // window in the Dock, which nobody can see); green toggles host fullscreen without
    // creating a hidden macOS Space. Red goes to the app and closes its window properly.
    auto close_to = [&](int cx, int cy) { return (px - cx) * (px - cx) + (py - cy) * (py - cy) <= 81; };
    if (close_to(g.min_x, g.min_y)) return hit::MinButton;
    if (close_to(g.zoom_x, g.zoom_y)) return hit::MaxButton;  // host fullscreen
    if (y < 0 || y >= 52 || x < 80 || x >= g.w - 8) return 0;   // title band; traffic lights excluded
    // Top window-chrome strip: always draggable on Windows even over rich content such as
    // maps, photos or Tahoe Liquid Glass toolbars. Plain clicks still go to the app.
    if (y < 24) return hit::Caption;
    // Lower toolbar band (24..52): grab wherever nothing sharp is drawn (plain title bar,
    // glass toolbar or window title text) while leaving buttons and drag-able tabs to macOS.
    const uint8_t* c = &f.px[(static_cast<size_t>(py) * f.w + px) * 4];
    auto px_at = [&](int xx, int yy) { return &f.px[(static_cast<size_t>(yy) * f.w + xx) * 4]; };
    auto diff = [](const uint8_t* a, const uint8_t* b) {
        return std::max(std::abs(a[0] - b[0]), std::max(std::abs(a[1] - b[1]), std::abs(a[2] - b[2])));
    };
    // 1. Smooth: no edge between neighbouring pixels (icons, glyphs and outlines have edges).
    bool smooth = true;
    for (int dy = -5; dy <= 5 && smooth; ++dy) {
        int yy = py + dy;
        if (yy < 0 || yy + 1 >= f.h) continue;
        for (int dx = -7; dx <= 7; ++dx) {
            int xx = px + dx;
            if (xx < 0 || xx + 1 >= f.w) continue;
            const uint8_t* q = px_at(xx, yy);
            if (diff(q, px_at(xx + 1, yy)) > 8 || diff(q, px_at(xx, yy + 1)) > 8) { smooth = false; break; }
        }
    }
    if (smooth) return hit::Caption;
    // 2. The window's title: grey anti-aliased text on mostly plain bar.
    int plain = 0, total = 0;
    for (int dy = -5; dy <= 5; ++dy) {
        int yy = py + dy;
        if (yy < 0 || yy >= f.h) continue;
        for (int dx = -7; dx <= 7; ++dx) {
            int xx = px + dx;
            if (xx < 0 || xx >= f.w) continue;
            const uint8_t* q = px_at(xx, yy);
            ++total;
            if (diff(q, c) <= 6) { ++plain; continue; }
            bool grey = std::abs(q[0] - q[1]) <= 10 && std::abs(q[1] - q[2]) <= 10;
            if (!grey) return 0;
        }
    }
    if (total == 0 || plain * 2 < total) return 0;   // mostly bar, at most some text
    return hit::Caption;
}

void WindowStreamer::dump_loop() {
    raise_thread_priority();
    // Its own QMP connection, kept open (a new one per screendump cost a handshake per frame).
    const std::string vmd = root_ + np("\\runtime\\reims-ctl\\vms\\wsm-default");
    wsm::core::QmpSession qmp(vmd + np("\\wsm-cap.sock"), vmd + np("\\qmp.sock"));
    std::vector<uint8_t> px;
    while (running_.load()) {
        {
            // Only while the capture loop asked within the last half second.
            std::unique_lock<std::mutex> lk(dump_mu_);
            dump_cv_.wait_for(lk, std::chrono::milliseconds(100), [&] {
                return !running_.load() || (now_ms() - dump_wanted_ms_.load() < 500 && dump_seq_ == dump_taken_);
            });
            if (!running_.load()) break;
            if (now_ms() - dump_wanted_ms_.load() >= 500 || dump_seq_ != dump_taken_) continue;
        }
        std::string err;
        const int64_t td = now_ms();
        if (!qmp.capture_screendump_ppm(ppm_path_, err)) { sleep_ms(300); continue; }
        diag_dump_ms_.store(now_ms() - td);
        std::ifstream f(ppm_path_, std::ios::binary);
        if (!f) { sleep_ms(50); continue; }
        std::string magic; int w = 0, h = 0, maxv = 0;
        f >> magic >> w >> h >> maxv;
        f.get();
        if (magic != "P6" || w <= 0 || h <= 0) { sleep_ms(50); continue; }
        px.resize(static_cast<size_t>(w) * h * 3);
        f.read(reinterpret_cast<char*>(px.data()), static_cast<std::streamsize>(px.size()));
        if (!f) { sleep_ms(20); continue; }
        {
            std::lock_guard<std::mutex> lk(dump_mu_);
            dump_px_.swap(px);
            dump_w_ = w; dump_h_ = h;
            ++dump_seq_;
        }
        dump_cv_.notify_all();
    }
}

void WindowStreamer::fit_offscreen_windows() {
    struct Fit { uint32_t wid, pid; int x, y, w, h, z; };
    std::vector<Fit> todo;
    std::vector<FocusBounds> all;
    int sw = 0, sh = 0, top_limit = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        // Not while the user is busy in the runtime: the drag uses the same pointer.
        if (now_ms() - last_input_ms_.load() < 1500) return;
        {
            std::lock_guard<std::mutex> hk(held_mu_);
            if (held_buttons_) return;
        }
        sw = screen_w_; sh = screen_h_;
        top_limit = menubar_h_ > 0 ? menubar_h_ : 30;
        std::map<uint32_t, int> per_pid;
        for (const auto& [wid, w] : wins_) if (wid != kMenuBarWid && w.layer == 0) per_pid[w.pid]++;
        for (auto it = fitted_.begin(); it != fitted_.end();) it = wins_.count(*it) ? std::next(it) : fitted_.erase(it);
        for (const auto& [wid, w] : wins_) {
            if (wid == kMenuBarWid) continue;
            all.push_back({w.x, w.y, w.w, w.h, w.z});
            // One app window only: its Windows position is kept through the app's offset.
            if (w.layer != 0 || fitted_.count(wid) || per_pid[w.pid] != 1 || now_ms() - w.changed_ms < 800) continue;
            if (w.h > sh - top_limit || w.w > sw || w.y + w.h <= sh) continue;
            todo.push_back({wid, w.pid, w.x, w.y, w.w, w.h, w.z});
        }
        for (const auto& f : todo) fitted_.insert(f.wid);
    }
    for (const auto& f : todo) {
        const auto point = visible_title_point({f.x, f.y, f.w, f.h, f.z}, all, sw, sh);
        if (!point) continue;
        const int dy = std::max(top_limit, sh - f.h - 8) - f.y;   // up, fully on screen
        if (dy >= 0) continue;
        {
            std::lock_guard<std::mutex> lk(mu_);
            pid_offset_[f.pid].second -= dy;   // the Windows window doesn't move
        }
        queue_abs(point->first, point->second);
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"left\"}}");
        queue_abs(point->first, point->second + dy / 2);
        queue_abs(point->first, point->second + dy);
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}");
    }
}

void WindowStreamer::menubar_loop() {
    int64_t hover_until = 0;
    int64_t last_fit = 0;
    int64_t edge_since = 0, edge_last = 0;   // pointer resting against the top edge (no room above the window)
    while (running_.load()) {
        sleep_ms(40);
        if (whole_desktop()) continue;   // the desktop shows macOS's own menu bar
        if (now_ms() - last_fit > 1000) { last_fit = now_ms(); fit_offscreen_windows(); }
        const uint64_t fid = focused_host_id_.load();
        const float k = compositor_.ui_scale();
#ifdef _WIN32
        POINT cur{};
        GetCursorPos(&cur);
#else
        if (pending_focus_.load() && now_ms() - pending_focus_ms_.load() >= 80) run_pending_focus();
        // Wayland tells neither where the pointer is outside WSM's windows nor where a window lies
        // on the desktop: the pointer is the last one its events told, and windows are where WSM
        // last put them, which is what the compositor places a popup by.
        static const bool wayland = platform::display_server() == platform::DisplayServer::Wayland;
        const Pointer at = pointer();
#endif
        const WorkArea wa = work_area();
        // Before taking mu_: the compositor's lock is held while it moves windows, and a move
        // calls back into this class (mu_). Asking it under mu_ deadlocked both (wsmd hung).
        int left = 0, top = 0, right = 0, bottom = 0;
        bool have_rect = fid && compositor_.window_screen_rect(fid, left, top, right, bottom);
        std::lock_guard<std::mutex> lk(mu_);
        const bool shown = menubar_pid_ != 0;
        auto hide = [&]() {
            if (!shown) return;
            compositor_.destroy_window(kIdBase | kMenuBarWid);
            wins_.erase(kMenuBarWid);
            menubar_pid_ = 0;
        };
        auto it = fid ? wins_.find(static_cast<uint32_t>(fid & 0xFFFFFFFFu)) : wins_.end();
        if (it == wins_.end() || !app_layer(it->second.layer) || menubar_h_ <= 0 || menubar_x1_ <= menubar_x0_) { hide(); continue; }
        const GuestWin& g = it->second;
#ifndef _WIN32
        if (wayland || !have_rect) {
            const auto off = pid_offset_.count(g.pid) ? pid_offset_[g.pid] : std::make_pair(0, 0);
            const int w = have_rect ? right - left : static_cast<int>(std::lround(g.w * k));
            const int h = have_rect ? bottom - top : static_cast<int>(std::lround(g.h * k));
            left = static_cast<int>(std::lround((g.x + off.first) * k));
            top = static_cast<int>(std::lround((g.y + off.second) * k));
            right = left + w; bottom = top + h;
            have_rect = true;
        }
#endif
        // The app window as it is on the Windows desktop (wherever the user dragged it).
        if (!have_rect) { hide(); continue; }
        const int bar_h_px = static_cast<int>(std::lround(menubar_h_ * k));
        // Room above the window: the bar sits right above it and shows only while the pointer
        // is in that space, never over the window. No room (window at the top of the screen):
        // pushing the pointer against the top edge shows it, as macOS does in full screen.
#ifdef _WIN32
        const bool room = top - wa.top >= bar_h_px;
#else
        // A Wayland popup that doesn't fit above its window is slid into view by the desktop.
        const bool room = wayland || top - wa.top >= bar_h_px;
#endif
        const int strip_top = room ? top - bar_h_px : wa.top;
#ifdef _WIN32
        const int strip_bottom = strip_top + bar_h_px;
#endif
        const int bar_x = static_cast<int>(std::lround(left / k));
        const int bar_y = static_cast<int>(std::lround(strip_top / k));
        const int host_w = std::max(1, static_cast<int>(std::lround((right - left) / k)));
        const int width = std::min(g.w, host_w);
#ifdef _WIN32
        const int bar_right = left + static_cast<int>(std::lround(width * k));
        bool over_space = cur.x >= left && cur.x < right &&
                          (room ? (cur.y >= strip_top && cur.y < top) : (cur.y >= wa.top && cur.y <= wa.top + 1));
        // No room above (maximized window): the bar would cover the app's own toolbar, tabs and
        // address field, which sit at the very top. Show it only when the pointer rests against
        // the top edge, not every time it passes there on its way to the toolbar (#141).
        if (!room && over_space && !shown) {
            if (!edge_since || now_ms() - edge_last > 200) edge_since = now_ms();   // a new visit
            edge_last = now_ms();
            over_space = now_ms() - edge_since >= 450;
        }
        const bool over_bar = shown && cur.x >= left && cur.x < bar_right && cur.y >= strip_top && cur.y < strip_bottom;
#else
        // Nothing is heard from the strip above the window. The bar comes when the pointer rests
        // against the window's top edge, or has just left over it, which gives the time to reach
        // the bar. Whatever was last heard counts for 4 s only: without a "left" (kPointerLeft) a
        // pointer long gone elsewhere looks as if it were still there.
        const int64_t quiet = now_ms() - at.ms;
        const bool on_window = at.window == fid && at.y >= 0 && quiet < 4000;
        const bool went_up = on_window && at.left && at.up && at.y <= 24 && quiet < 1500;
        bool over_space = went_up || (on_window && !at.left && at.y <= 10);   // the first 5 px are the resize band: nothing is told there
        if (over_space && !went_up && !shown) {
            if (!edge_since || now_ms() - edge_last > 200) edge_since = now_ms();   // a new visit
            edge_last = now_ms();
            over_space = now_ms() - edge_since >= 300;
        }
        const bool over_bar = shown && at.window == (kIdBase | kMenuBarWid) && !at.left && quiet < 4000;
#endif
        const bool over_zone = over_space || over_bar;
        bool menus_open = false;
        for (const auto& [wid, w] : wins_) menus_open |= w.menubar_child;
        const int64_t t = now_ms();
        if (over_zone || menus_open || t - menubar_click_ms_.load() < 600) hover_until = t + 250;
        if (t > hover_until) { hide(); continue; }
        // Show, or follow the window / the app's menus.
#ifdef _WIN32
        const int skirt = (room && width >= 120) ? 44 : 0;
#else
        // No skirt over the app window's corners: a popup slid into view would lay it elsewhere,
        // and its see-through part would take the clicks meant for the window.
        const int skirt = 0;
#endif
        const int bar_total_h = menubar_h_ + skirt;
        const std::pair<int, int> want_off{bar_x - menubar_x0_, bar_y};
        auto bar = wins_.find(kMenuBarWid);
        const bool changed = bar == wins_.end() || menubar_pid_ != g.pid || menubar_off_ != want_off ||
                             bar->second.x != menubar_x0_ || bar->second.w != width || bar->second.h != bar_total_h;
        if (!changed) continue;
        if (menubar_pid_ != g.pid && shown) { compositor_.destroy_window(kIdBase | kMenuBarWid); wins_.erase(kMenuBarWid); }
        menubar_pid_ = g.pid;
        menubar_off_ = want_off;
        GuestWin& b = wins_[kMenuBarWid];
        b.wid = kMenuBarWid; b.pid = g.pid; b.layer = 25; b.owner = g.owner; b.bundle = g.bundle;
        b.x = menubar_x0_; b.y = 0; b.w = width; b.h = bar_total_h;
        b.z = 1 << 30;                    // in front of everything in the runtime, like the real bar
        b.changed_ms = 0; b.last_hash = 0;
        sync_host_window(b);
        for (auto& [wid, w] : wins_) if (w.menubar_child) sync_host_window(w);
    }
}

void WindowStreamer::on_resize_drag(uint64_t window_id, int phase, int side, int x, int y, int w, int h) {
    // macOS resizes its own window: the pointer presses on the window's edge, follows the
    // Windows edge, and releases with it. Live, native resizing with the app's own minimum and
    // fixed sizes; no Accessibility permission needed. Points are 1 pt inside the edge (macOS'
    // resize band straddles it), so a window that can't be resized only gets a click on its
    // border.
    GuestWin g;
    if (is_desktop(window_id) || !lookup(window_id, g) || !app_layer(g.layer) || g.w <= 2 || g.h <= 2) return;
    std::pair<int, int> off{0, 0};
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (auto it = pid_offset_.find(g.pid); it != pid_offset_.end()) off = it->second;
    }
    const bool left = side == edge::Left || side == edge::TopLeft || side == edge::BottomLeft;
    const bool right = side == edge::Right || side == edge::TopRight || side == edge::BottomRight;
    const bool top = side == edge::Top || side == edge::TopLeft || side == edge::TopRight;
    const bool bottom = side == edge::Bottom || side == edge::BottomLeft || side == edge::BottomRight;
    if (!left && !right && !top && !bottom) return;
    const bool corner = (left || right) && (top || bottom);
    auto grab = [&](int rx, int ry, int rw, int rh, int& px, int& py) {
        // On macOS Tahoe's continuous rounded corners (~26 pt radius), the outer square corner
        // of the bounding box lies outside the window; inset corner drags onto the curved edge.
        const int inset = corner ? std::min({7, rw / 4, rh / 4}) : 0;
        px = left ? rx + inset : right ? rx + rw - 1 - inset : rx + rw / 2;
        py = top ? ry + inset : bottom ? ry + rh - 1 - inset : ry + rh / 2;
    };
    int px = 0, py = 0;
    if (phase == 0) {
        grab(g.x, g.y, g.w, g.h, px, py);
        {
            std::lock_guard<std::mutex> lk(mu_);
            resize_anchor_ = {px, py};
            resize_window_ = window_id;
        }
        queue_abs(px, py);
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"left\"}}");
        // The first Windows step usually already moved the edge.
    } else {
        std::lock_guard<std::mutex> lk(mu_);
        if (resize_window_ != window_id) return;
    }
    // Target rectangle in runtime coordinates (the Windows window sits at runtime + offset).
    grab(x - off.first, y - off.second, w, h, px, py);
    queue_abs(px, py);
    if (phase == 2) {
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}");
        std::lock_guard<std::mutex> lk(mu_);
        resize_window_ = 0;
        resize_end_ms_ = now_ms();
        resize_resync_wid_ = g.wid;
        last_press_ms_ = now_ms();   // fast frames while the app redraws at its new size
    }
}

bool WindowStreamer::on_window_action(const proto::WindowActionEvent& ev) {
    if (is_desktop(ev.window_id)) {
        // Moving, sizing and fullscreen are Windows' own here; macOS keeps its screen as it is.
        if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Focus)) release_held_input(false);
        if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Close)) {
            // Closes the window only: the Mac apps keep running (the runtime pauses when idle).
            // Opening an app or "Open macOS desktop" brings it back.
            release_held_input(true);
            desktop_hidden_.store(true);
            std::lock_guard<std::mutex> lk(mu_);
            apply_desktop_window(true);
        }
        return true;
    }
    GuestWin g;
    if (!lookup(ev.window_id, g)) return (ev.window_id & kIdBase) != 0;
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Focus)) {
        release_held_input(false);
        if (app_layer(g.layer)) { focused_host_id_.store(ev.window_id); host_focus_ms_.store(now_ms()); }
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Focus) && app_layer(g.layer) && !g.bundle.empty()) {
        // A real pointer press can focus naturally; injecting another click first
        // would turn an ordinary title-bar click into a double-click.
#ifdef _WIN32
        if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000) && !(GetAsyncKeyState(VK_RBUTTON) & 0x8000)) focus_guest_window(g);
#else
        // Here the focus arrives before the press that caused it, and nothing says one is coming:
        // wait a moment for it (menubar_loop), or for a key.
        pending_focus_ms_.store(now_ms());
        pending_focus_.store(ev.window_id);
#endif
        return true;
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Move)) {
        // Moved natively on Windows: the runtime window stays put; remember the new offset
        // so later geometry updates from the runtime keep the Windows position.
        if (app_layer(g.layer)) {
            std::lock_guard<std::mutex> lk(mu_);
            if (!resize_window_) pid_offset_[g.pid] = {ev.arg1 - g.x, ev.arg2 - g.y};
        }
        return true;
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Maximize) ||
        ev.action == static_cast<uint32_t>(proto::WindowActionKind::Restore)) {
        // WSM's fullscreen (green button, F11) started or ended.
        if (app_layer(g.layer)) set_host_fullscreen(g, ev.action == static_cast<uint32_t>(proto::WindowActionKind::Maximize));
        return true;
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Resize)) {
        // Windows gave the window a new size itself (Snap, Maximize, Move and resize from the
        // window menu): the Mac window takes that size, staying on the runtime's screen. The
        // Windows window keeps its place (its WM_MOVE already set the offset).
        if (!app_layer(g.layer) || ev.arg1 < 40 || ev.arg2 < 40) return true;
        int sw = 0, sh = 0, top = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (resize_window_ || now_ms() - resize_end_ms_ < 1000 || host_fullscreen_.count(g.wid)) return true;
            sw = screen_w_; sh = screen_h_;
            top = menubar_h_ > 0 ? menubar_h_ : 30;
        }
        if (std::abs(ev.arg1 - g.w) <= 4 && std::abs(ev.arg2 - g.h) <= 4) return true;
        Place p;
        p.wid = g.wid;
        p.w = std::min(ev.arg1, sw);
        p.h = std::min(ev.arg2, sh - top);
        p.x = std::clamp(g.x, 0, std::max(0, sw - p.w));
        p.y = std::clamp(g.y, top, std::max(top, sh - p.h));
        request_place(p);
        return true;
    }
    if (ev.action == static_cast<uint32_t>(proto::WindowActionKind::Close)) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            user_close_ms_[g.pid] = now_ms();
        }
        // Focus the window in the runtime (click its title bar), then Command+W.
        queue_abs(g.x + g.w / 2, g.y + 8);
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"left\"}}");
        queue_events("E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"meta_l\"}}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"w\"}}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"w\"}}}");
        queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"meta_l\"}}}");
    }
    return true;
}

void WindowStreamer::set_host_fullscreen(const GuestWin& g, bool on) {
    const uint64_t id = kIdBase | g.wid;
    Place p;
    p.wid = g.wid;
    p.has_host = true;
    if (on) {
        // Fill the runtime's screen below its menu bar, shown 1:1 on the monitor. Menus and
        // sheets of the app then open where the monitor shows them.
        int l = 0, t = 0, r = 0, b = 0;
        const float k = compositor_.ui_scale();
        if (compositor_.window_screen_rect(id, l, t, r, b)) { p.host_x = std::lround(l / k); p.host_y = std::lround(t / k); }
        std::lock_guard<std::mutex> lk(mu_);
        if (host_fullscreen_.count(g.wid)) return;
        const auto off = pid_offset_.count(g.pid) ? pid_offset_[g.pid] : std::make_pair(0, 0);
        host_fullscreen_[g.wid] = {g.x, g.y, g.w, g.h, g.x + off.first, g.y + off.second};
        const int top = menubar_h_ > 0 ? menubar_h_ : 30;
        p.x = 0; p.y = top; p.w = screen_w_; p.h = screen_h_ - top;
    } else {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = host_fullscreen_.find(g.wid);
        if (it == host_fullscreen_.end()) return;
        const SavedFrame s = it->second;
        host_fullscreen_.erase(it);
        p.x = s.x; p.y = s.y; p.w = s.w; p.h = s.h;
        p.host_x = s.host_x; p.host_y = s.host_y;
    }
    request_place(p);
}

void WindowStreamer::request_place(const Place& p) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        place_req_[p.wid] = p;
        if (place_busy_) return;
        place_busy_ = true;
    }
    background([this] {
        for (;;) {
            // Windows sends a few sizes in a row (Snap animates): act on the last one.
            sleep_ms(150);
            Place next;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (place_req_.empty() || !running_.load()) { place_req_.clear(); place_busy_ = false; return; }
                next = place_req_.begin()->second;
                place_req_.erase(place_req_.begin());
            }
            drag_place(next);
        }
    });
}

void WindowStreamer::drag_place(const Place& p) {
    // No Accessibility permission in the runtime: the window is moved by its title bar and sized
    // by its bottom-right corner with the pointer, as a person would.
    for (int i = 0; i < 40; ++i) {
        {
            std::lock_guard<std::mutex> hk(held_mu_);
            if (!held_buttons_) break;
        }
        if (i == 39 || stopping_.load()) return;
        sleep_ms(50);   // not under the lock: the release waited for here needs it
    }
    GuestWin g;
    int sw = 0, sh = 0;
    std::pair<int, int> off{0, 0};
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = wins_.find(p.wid);
        if (it == wins_.end() || resize_window_) return;
        g = it->second;
        sw = screen_w_; sh = screen_h_;
        if (auto o = pid_offset_.find(g.pid); o != pid_offset_.end()) off = o->second;
    }
    const int hx = p.has_host ? p.host_x : g.x + off.first;
    const int hy = p.has_host ? p.host_y : g.y + off.second;
    auto current = [&](GuestWin& out) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = wins_.find(p.wid);
        if (it == wins_.end()) return false;
        out = it->second;
        return true;
    };
    auto wait_for = [&](auto done) {
        for (int i = 0; i < 30; ++i) {
            sleep_ms(50);
            GuestWin c;
            if (stopping_.load() || !current(c)) return false;
            g = c;
            if (done(c)) return true;
        }
        return true;
    };
    const std::string down = "E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"left\"}}";
    const std::string up = "E{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"left\"}}";
    constexpr int kSteps = 8;
    // Only the edges, 1 pt inside (as on_resize_drag). The title bar is no use: in apps with a
    // unified toolbar its middle is a search field or buttons (Music: the press went into its
    // search field and the window never moved), and Tahoe's rounded corners lie outside the
    // resize band (a corner press dragged the whole window).
    auto edge_drag = [&](int sx, int sy, int ex, int ey) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            resize_window_ = kIdBase | p.wid;   // live frames while it grows (capture_loop)
        }
        // The pointer rests on the edge before the press: a press sent right after a jump
        // landed where the previous drag had ended (the left edge was dragged twice, down to
        // the app's minimum size), and macOS picks the resize cursor on hover.
        queue_abs(sx + (sx > ex ? 1 : sx < ex ? -1 : 0), sy + (sy > ey ? 1 : sy < ey ? -1 : 0));
        sleep_ms(80);
        queue_abs(sx, sy);
        sleep_ms(60);
        queue_events(down);
        sleep_ms(30);
        for (int s = 1; s <= kSteps; ++s) {
            sleep_ms(16);
            queue_abs(sx + (ex - sx) * s / kSteps, sy + (ey - sy) * s / kSteps);
        }
        sleep_ms(60);
        queue_events(up);
        sleep_ms(60);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (resize_window_ == (kIdBase | p.wid)) resize_window_ = 0;
        }
    };
    {
        // The Windows window keeps its origin while the Mac window changes under it.
        std::lock_guard<std::mutex> lk(mu_);
        pid_offset_[g.pid] = {hx - p.x, hy - p.y};
    }
    const int tr = std::min(p.x + p.w, sw), tb = std::min(p.y + p.h, sh);
    // A point of the edge no other window covers (a press there would go to that window),
    // from the middle outwards, away from the rounded corners. x or y fixed (the other -1).
    auto free_on_edge = [&](int fx, int fy, int from, int to) -> std::optional<int> {
        std::vector<FocusBounds> stack;
        int z = g.z;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (const auto& [wid, w] : wins_) if (wid != kMenuBarWid) stack.push_back({w.x, w.y, w.w, w.h, w.z});
            if (auto it = wins_.find(p.wid); it != wins_.end()) z = it->second.z;
        }
        const int mid = (from + to) / 2, reach = (to - from) / 2 - 30;
        for (int d = 0; d <= reach; d += 12)
            for (int c : {mid - d, mid + d}) {
                const int x = fx >= 0 ? fx : c, y = fy >= 0 ? fy : c;
                if (x >= 0 && y >= 0 && x < sw && y < sh && !guest_point_covered(x, y, z, stack)) return c;
            }
        return std::nullopt;
    };
    // Edges that grow the window first, then those that shrink it: the app's minimum size is
    // never hit on the way, and the target lies on the screen.
    for (int pass = 0; pass < 2; ++pass) {
        const bool grow = pass == 0;
        if (stopping_.load()) return;
        if (g.x != p.x && (p.x < g.x) == grow) {
            if (auto y = free_on_edge(g.x, -1, g.y, g.y + g.h)) {
                edge_drag(g.x, *y, p.x, *y);
                wait_for([&](const GuestWin& c) { return std::abs(c.x - p.x) <= 2; });
            }
        }
        if (g.y != p.y && (p.y < g.y) == grow) {
            if (auto x = free_on_edge(-1, g.y, g.x, g.x + g.w)) {
                edge_drag(*x, g.y, *x, p.y);
                wait_for([&](const GuestWin& c) { return std::abs(c.y - p.y) <= 2; });
            }
        }
        if (std::abs(g.x + g.w - tr) > 2 && (tr > g.x + g.w) == grow) {
            if (auto y = free_on_edge(g.x + g.w - 1, -1, g.y, g.y + g.h)) {
                edge_drag(g.x + g.w - 1, *y, tr - 1, *y);
                wait_for([&](const GuestWin& c) { return std::abs(c.x + c.w - tr) <= 2; });
            }
        }
        if (std::abs(g.y + g.h - tb) > 2 && (tb > g.y + g.h) == grow) {
            if (auto x = free_on_edge(-1, g.y + g.h - 1, g.x, g.x + g.w)) {
                edge_drag(*x, g.y + g.h - 1, *x, tb - 1);
                wait_for([&](const GuestWin& c) { return std::abs(c.y + c.h - tb) <= 2; });
            }
        }
    }
    last_press_ms_ = now_ms();   // fast frames while the app redraws
    std::lock_guard<std::mutex> lk(mu_);
    auto it = wins_.find(p.wid);
    if (it == wins_.end()) return;
    // Wherever macOS let it go (minimum sizes, the screen's edge): the Windows window keeps its
    // origin and takes the size the app really has.
    pid_offset_[it->second.pid] = {hx - it->second.x, hy - it->second.y};
    it->second.last_hash = 0;
    sync_host_window(it->second);
}

// Caller holds mu_.
void WindowStreamer::leave_native_fullscreen() {
    // Per app: macOS shows a second full-screen window during the transition, and a second
    // Control+Command+F would put the app straight back.
    for (auto it = native_fs_.begin(); it != native_fs_.end();)
        it = now_ms() - it->second.first > 60000 ? native_fs_.erase(it) : std::next(it);
    for (const auto& [wid, g] : wins_) {
        if (wid == kMenuBarWid || g.layer != 0 || g.bundle.empty() || g.bundle == "com.apple.finder") continue;
        if (g.x != 0 || g.y != 0 || g.w < screen_w_ || g.h < screen_h_ || host_fullscreen_.count(wid)) continue;
        auto& [last, tries] = native_fs_[g.pid];
        if (tries >= 3 || now_ms() - last < 6000) continue;
        last = now_ms(); ++tries;
        const uint64_t id = kIdBase | wid;
        background([this, id] {
            // Control+Command+F: the app is frontmost in its full-screen Space.
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"ctrl\"}}}");
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"meta_l\"}}}");
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":true,\"key\":{\"type\":\"qcode\",\"data\":\"f\"}}}");
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"f\"}}}");
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"meta_l\"}}}");
            queue_events("E{\"type\":\"key\",\"data\":{\"down\":false,\"key\":{\"type\":\"qcode\",\"data\":\"ctrl\"}}}");
            // macOS animates out of the Space (~1 s); then the user still gets a fullscreen app,
            // WSM's own (the Mac window fills the screen, the Windows window the monitor).
            for (int i = 0; i < 40; ++i) {
                sleep_ms(100);
                GuestWin g;
                if (stopping_.load() || !lookup(id, g)) return;
                std::lock_guard<std::mutex> lk(mu_);
                if (g.x != 0 || g.y != 0 || g.w < screen_w_ || g.h < screen_h_) break;
                if (i == 39) return;
            }
            // Drags during the animation are ignored: wait until the frame has been still.
            GuestWin last;
            int64_t still_since = now_ms();
            for (int i = 0; i < 60 && now_ms() - still_since < 900; ++i) {
                sleep_ms(100);
                GuestWin g;
                if (stopping_.load() || !lookup(id, g)) return;
                if (g.x != last.x || g.y != last.y || g.w != last.w || g.h != last.h) { last = g; still_since = now_ms(); }
            }
            compositor_.set_fullscreen(id, true);
        });
    }
}

} // namespace wsm::runtime
