#pragma once
// WindowStreamer — puts each macOS app window on the Windows desktop as its own window.
//
// macOS runs as a hidden runtime. Nothing is compiled or installed inside it for this:
//   - Window list: one long-lived SSH session runs a small JXA script in the runtime that
//     reports on-screen app windows (CGWindowListCopyWindowInfo: bounds need no TCC grant).
//   - Pixels: the runtime's framebuffer is read over QMP (screendump) and each window's
//     rectangle is cropped out and presented in its own DirectComposition window.
//   - Input: Windows mouse/keyboard events on those windows are mapped back to runtime
//     screen coordinates and injected over QMP (input-send-event), so the app receives them
//     as normal HID input. Windows Ctrl is sent as Command, so Ctrl+C/V/S work as expected.
// Limits (honest): frame rate is bounded by screendump (~5-10 fps); windows that overlap
// inside the runtime show whatever is on top there; the macOS menu bar is not mirrored yet.
#include "wsm/compositor.hpp"
#include "wsm/protocol.hpp"
#ifndef _WIN32
#include "wsm/platform/process.hpp"
#endif

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wsm::runtime {

class WindowStreamer {
public:
    WindowStreamer(compositor::RootlessCompositor& compositor, std::string wsm_root);
    ~WindowStreamer();

    void start();
    // On Linux also ends every command still running inside macOS; none starts after it.
    void stop();

    // Returns true when the event belonged to a streamed window (and was forwarded).
    bool on_mouse_move(const proto::InputMouseMoveEvent& ev);
    bool on_mouse_button(const proto::InputMouseButtonEvent& ev);
    bool on_scroll(const proto::InputScrollEvent& ev);
    bool on_key(const proto::InputKeyEvent& ev);
    void debug_key(const std::string& qcode);   // diagnostics: a key press through the real input path
    bool on_window_action(const proto::WindowActionEvent& ev);
    // Why an opened app shows no window (#155): "<reason> <detail>" from wsm-app-check.sh, or empty.
    std::string check_app(const std::string& bundle_path);
    // Empty title-bar area (uniform pixels near the top) drags natively on Windows.
    int hit_caption(uint64_t window_id, int x, int y);

    // Opens an app inside the runtime by bundle identifier (falls back to a path/name).
    bool launch_app(const std::string& bundle_id_or_path, std::string& err, const std::string& bundle_path = {});
    // Runs a shell command inside the runtime as the runtime user. Returns exit code.
    int guest_exec(const std::string& command, std::string* out = nullptr, uint32_t timeout_ms = 60000,
                   const std::function<void(const std::string&)>& on_line = {}) const;
    // Runs a short command over the persistent shell session (fast path). Returns exit code.
    int quick(const std::string& command, std::string* out = nullptr, uint32_t timeout_ms = 15000,
              bool counts_as_activity = true);
    // Copies a file into / out of the runtime user's home (remote paths relative to $HOME).
    bool copy_to_guest(const std::string& local, const std::string& remote_rel) const;
    bool copy_from_guest(const std::string& remote, const std::string& local) const;
    // Shared clipboard (text). on_guest_clipboard is called when a Mac app copies text;
    // set_guest_clipboard puts Windows' clipboard text on the Mac pasteboard.
    void set_on_guest_clipboard(std::function<void(const std::string&)> f) { on_guest_clipboard_ = std::move(f); }
    void set_guest_clipboard(const std::string& text);
    // The PC's keyboard layout by its xkb name: macOS gets the same one (host_keyboard.hpp).
    void set_host_keyboard(const std::string& name);
    // The Windows drives in macOS at ~/Windows (WebDavServer's URL; on a Linux host the user's home
    // folder and drives, at ~/Linux); mounted each time the runtime
    // comes up, unmounted when switched off. Safe to call any time.
    void set_share(const std::string& url, bool on);
    void mount_share();
    // Reconnects the window watcher now (after the runtime resumes).
    void kick();

    // Desktop mode: the whole macOS screen (menu bar, Dock, desktop and every app window) in one
    // resizable Windows window, instead of one Windows window per Mac window. Saved in
    // runtime\config\desktop-mode; switching applies at once, also inside macOS (Dock shown).
    bool desktop_mode() const noexcept { return desktop_mode_.load(); }
    void set_desktop_mode(bool on);
    // GPU desktop mode (RuntimeHost::gpu_desktop): the engine shows macOS in its own window. No WSM
    // window and no capture then; the clipboard, the shared folder and launching apps go on.
    bool gpu_desktop() const noexcept { return gpu_desktop_.load(); }
    void set_gpu_desktop(bool on);
    // Shows the desktop window again after the user closed it (opening an app does too).
    void show_desktop();
    // Desktop mode: the Mac apps with a window open (whose windows are all inside the one
    // desktop window), so the manager can show them as open.
    std::set<std::string> desktop_app_names() const;

    bool watching() const noexcept { return watching_.load(); }
    bool desktop_ready() const noexcept { return watching_ && setup_detection_known_ && !setup_active_; }
    bool launching() const { std::lock_guard<std::mutex> lock(mu_); return !pending_launches_.empty(); }
    bool setup_active() const noexcept { return setup_active_.load(); }
    bool setup_needs_attention() const noexcept { return setup_needs_attention_.load(); }
    // Monotonic ms (steady_clock) of the last command, copy or input sent to the runtime.
    int64_t last_activity_ms() const noexcept { return last_activity_ms_.load(); }
    size_t window_count() const;
    std::string debug_json() const;   // runtime windows as the streamer sees them (diagnostics)
    bool debug_dump_frame(uint32_t wid, const std::string& path);  // last presented frame, .bmp
    uint64_t frames_presented() const noexcept { return frames_.load(); }

    static constexpr uint64_t kIdBase = 1ull << 40;
    // QEMU's VNC server for the runtime's screen (localhost only): -vnc 127.0.0.1:15
    static constexpr uint16_t kVncPort = 5915;
    bool vnc_live() const noexcept { return vnc_live_.load(); }

private:
    // Window levels below the Dock's (20) are app windows: normal (0), floating panels (3),
    // modal panels (8, e.g. Xcode's component chooser, password sheets), utility (19). They get
    // native Windows behaviour. Menus (101), the status bar (25) and other system layers are
    // transient. Treating every non-zero level as a menu made panels undraggable on Windows
    // (dragged inside macOS instead, with the windows behind them flickering).
    static bool app_layer(int layer) { return layer >= 0 && layer < 20; }
    struct GuestWin {
        uint32_t wid = 0;
        uint32_t pid = 0;
        int layer = 0;
        int x = 0, y = 0, w = 0, h = 0;     // runtime screen points
        std::string owner, bundle;
        uint64_t last_hash = 0;
        int64_t changed_ms = 0;   // last geometry change in the runtime
        int z = 0;                // stacking order in the runtime (higher = in front)
        int min_x = 49, min_y = 26;   // macOS minimize ("yellow") button centre, client px
        int zoom_x = 72, zoom_y = 26; // zoom ("green") button centre
        bool created = false;
        int missing = 0;
        bool menubar_child = false;   // a menu opened from WSM's menu bar: placed under it
        bool toolbar_popup = false;   // a list or popover hanging from a window's toolbar (shown as a menu)
        uint32_t popup_parent = 0;    // the window it opened in
        bool popup_stays = false;     // a sheet or alert as well as a popover: no Esc when the focus leaves
        bool lights_unchecked = false;   // taken for a popover by its place alone: its first frame may show a title bar
        // A menu's own panel inside its window (points from each edge). macOS 27 draws menus in
        // a window far bigger than the menu, for its glass shadow; the rest is see-through.
        int trim_l = 0, trim_t = 0, trim_r = 0, trim_b = 0;
        bool trim_known = false;
        int raw_x = 0, raw_y = 0, raw_w = 0, raw_h = 0;   // bounds as macOS lists them
        int covered_rects = -1;   // diagnostics: rects masked in its last rendered frame          // consecutive window lists without it (activation blips)
    };

    void watch_loop();
    void setup_assistant_loop();
    void capture_loop();
    void menubar_loop();
    // Screendumps on their own thread while the user interacts: the next frame is captured
    // while the current one is cropped and presented (was strictly one after the other:
    // ~36 ms a round, ~28 fps). The capture loop takes the newest finished frame.
    void dump_loop();
    std::mutex dump_mu_;
    std::condition_variable dump_cv_;
    std::vector<uint8_t> dump_px_;                 // RGB, newest finished screendump
    int dump_w_ = 0, dump_h_ = 0;
    uint64_t dump_seq_ = 0;
    uint64_t dump_taken_ = 0;                      // last frame the capture loop took (one ahead at most)
    std::atomic<int64_t> dump_wanted_ms_{0};       // capture loop wants screendumps (last asked)
    // The app's menu bar (File, Edit, View ... without the Apple menu), shown above the focused
    // app window while the pointer is over the strip just above it. It is a window like the
    // others, cut from the runtime's own menu bar, so clicks open the real macOS menus.
    static constexpr uint32_t kMenuBarWid = 0xFFFFFF01u;
    // The layer a toolbar popup takes (GuestWin::toolbar_popup): macOS's pop-up menu layer, so every
    // !app_layer() path treats it as one.
    static constexpr int kPopupLayer = 101;
    // Desktop mode's one window: the runtime's whole screen.
    static constexpr uint32_t kDesktopWid = 0xFFFFFF02u;
    std::atomic<bool> desktop_mode_{false};
    std::atomic<bool> gpu_desktop_{false};
    bool whole_desktop() const noexcept { return desktop_mode_.load() || gpu_desktop_.load(); }
    std::atomic<bool> desktop_hidden_{false};   // closed by the user, until an app opens or show_desktop()
    std::set<std::string> desktop_apps_;         // owners of the app windows in the last list (mu_)
    void apply_desktop_window(bool disconnected);   // caller holds mu_
    void apply_guest_desktop_profile(bool on);      // Dock and desktop icons inside macOS
    bool is_desktop(uint64_t host_id) const noexcept { return (host_id & kIdBase) && static_cast<uint32_t>(host_id & 0xFFFFFFFFu) == kDesktopWid; }
    std::atomic<uint64_t> focused_host_id_{0};   // the app window Windows has focused
    std::atomic<int64_t> host_focus_ms_{0};       // when Windows last focused one
    int menubar_x0_ = 0, menubar_x1_ = 0, menubar_h_ = 0;   // app menus in the runtime, points (mu_)
    int reported_menubar_h_ = 0;                             // exact menu bar height from NSScreen (mu_)
    std::pair<int, int> menubar_off_{0, 0};       // host = runtime + this, for the bar and its menus (mu_)
    uint32_t menubar_pid_ = 0;                     // app whose bar is shown, 0 = hidden (mu_)
    std::atomic<int64_t> menubar_click_ms_{0};
    // Windows partly below the runtime's screen have no pixels there (Xcode came back at y 580,
    // 900 tall, on a 984-point screen: cut off). Each is moved up inside the runtime once, by
    // dragging its title bar there; its Windows window stays where it is.
    std::set<uint32_t> fitted_;   // (mu_)
    void fit_offscreen_windows();
    // Setup Assistant (MiniBuddy after an update) showing a screen WSM doesn't click through by
    // itself: its window and the app windows are shown instead of hidden, so the user can answer.
    std::atomic<bool> setup_unhandled_{false};
    void vnc_loop();
    void input_loop();
    void apply_window_list(const std::string& line);
    void sync_host_window(GuestWin& g);
    void restack_host_windows();   // (mu_ held)
    bool lookup(uint64_t host_id, GuestWin& out) const;
    bool focus_guest_window(const GuestWin& window, bool pointer_click = false, int x = 0, int y = 0);
    void queue_events(const std::string& events_json, bool urgent = true);
public:
    // Files dropped from File Explorer onto a Mac app's window open in that app. Files on a
    // shared Windows drive are opened in place (~/Windows/C/...), so saving writes the Windows
    // file; anything else (network shares, sharing off) is copied to ~/Downloads first.
    void open_dropped_files(uint64_t host_window_id, const std::vector<std::filesystem::path>& paths);
#ifndef _WIN32
    // Files of this PC in a Mac app (dropped on its window, or the file manager's "Open with"). In
    // place where macOS sees them, so saving writes this PC's file; others as a locked copy in
    // ~/FromLinux. "" = opened, else what to tell the user. Waits while macOS asks the user whether
    // WSM may use the shared folders, which it does once: not for the thread that serves requests.
    std::string open_files(const std::string& bundle, const std::vector<std::filesystem::path>& paths);
#endif
    // Files dropped on the GPU desktop's window, which is the engine's own (Linux): copied to
    // ~/FromLinux in macOS and shown in Finder; disk images and packages open.
    void drop_on_desktop(std::vector<std::filesystem::path> paths);
    // Finder at the Windows drives (Settings > Files).
    void reveal_windows_drives();
private:
    void queue_abs(int gx, int gy, bool urgent = true);
public:
    // Windows edge drag -> the same edge dragged in the runtime (see InputCallbacks::on_resize).
    void on_resize_drag(uint64_t window_id, int phase, int edge, int x, int y, int w, int h);
    // Keyboard focus left WSM's windows: release everything still held in the runtime.
    void on_focus_lost();
    // A test's own server instead of kVncPort. Before start().
    void set_vnc_port(uint16_t port) { vnc_port_ = port; }
    // x and y of an on_mouse_move that says "the pointer left this window". A Wayland client hears
    // nothing of a pointer outside its windows, so without it the menu bar strip goes by time.
    static constexpr int32_t kPointerLeft = INT32_MIN;
private:
    std::string ssh_base() const;
    // A job of the streamer's own beside its threads. On Linux stop() waits for them.
    void background(std::function<void()> job);
    std::atomic<bool> stopping_{false};
    uint16_t vnc_port_ = kVncPort;
    int scp(const std::string& from, const std::string& to, uint32_t timeout_ms) const;

    compositor::RootlessCompositor& compositor_;
    std::string root_;
    std::string ppm_path_;

    std::atomic<bool> running_{false};
    std::atomic<bool> watching_{false};
    std::atomic<bool> setup_active_{false};
    std::atomic<bool> setup_detection_known_{false};
    std::atomic<bool> setup_needs_attention_{false};
    std::atomic<uint64_t> frames_{0};
    std::atomic<int64_t> last_input_ms_{0};
    // Last click, key or scroll: pointer moves shortly after one (menus, popovers, hover
    // highlights) get fast frames too, instead of QEMU's slowed-down idle VNC refresh.
    std::atomic<int64_t> last_press_ms_{0};
    // Diagnostics (ms): last screendump's duration, and input -> first presented change.
    std::atomic<int64_t> diag_dump_ms_{0}, diag_lat_ms_{0}, diag_cycle_ms_{0};
    std::atomic<bool> diag_wait_{false};
public:
    std::string latency_json() const {
        return "{\"dump_ms\":" + std::to_string(diag_dump_ms_.load()) + ",\"input_to_frame_ms\":" + std::to_string(diag_lat_ms_.load()) + ",\"cycle_ms\":" + std::to_string(diag_cycle_ms_.load()) + "}";
    }
private:
    mutable std::atomic<int64_t> last_activity_ms_{0};

    mutable std::mutex mu_;
    std::map<uint32_t, GuestWin> wins_;
    std::map<std::string, int64_t> pending_launches_;
    std::map<uint32_t, std::pair<int, int>> pid_offset_;  // host = runtime + offset
    uint64_t resize_window_ = 0;                          // edge drag in progress (mu_)
    int64_t resize_end_ms_ = 0;                           // last edge drag ended (mu_)
    uint32_t resize_resync_wid_ = 0;                      // re-sync host bounds once after drag settles (mu_)
    // Windows sized the window itself (Snap, Maximize, the window menu; #154) or it went into
    // WSM's fullscreen (#150): the Mac window is dragged to the same size inside macOS, one
    // placement at a time, so the picture is the app's own and not a stretched or blank one.
    struct Place {
        uint32_t wid = 0;
        int x = 0, y = 0, w = 0, h = 0;      // target in runtime points
        bool has_host = false;               // Windows window origin to keep (points), else where it is now
        int host_x = 0, host_y = 0;
    };
    std::map<uint32_t, Place> place_req_;   // newest request per window (mu_)
    bool place_busy_ = false;              // (mu_)
    void request_place(const Place& p);
    void drag_place(const Place& p);
    struct SavedFrame { int x = 0, y = 0, w = 0, h = 0, host_x = 0, host_y = 0; };
    std::map<uint32_t, SavedFrame> host_fullscreen_;   // windows in WSM fullscreen: frame before (mu_)
    void set_host_fullscreen(const GuestWin& g, bool on);
    // macOS' own full screen (green button, Control+Command+F) puts the app in a Space of its own:
    // the Dock and macOS' menu bar slide in over it and every other window disappears (#156).
    // It is left again and WSM's fullscreen used instead. Caller holds mu_.
    std::map<uint32_t, std::pair<int64_t, int>> native_fs_;   // pid -> last attempt, attempts (mu_)
    void leave_native_fullscreen();
    std::pair<int, int> resize_anchor_{0, 0};
    std::map<uint32_t, int64_t> pid_empty_since_;         // app lost its last window at
    // When the user last asked an app to close a window (Windows close button, the red traffic
    // light, Command+W/Q). Only then does losing its last window quit the app: apps such as
    // Xcode close their welcome or progress window before the next one opens, and were killed
    // in that gap.
    std::map<uint32_t, int64_t> user_close_ms_;
    std::atomic<bool> command_down_{false};
    // Keys (qcode -> Windows VK) and mouse buttons (bit 0 left, 1 right, 2 middle) the runtime
    // has seen pressed and not released. A release that never arrives (focus moved to the Start
    // menu with the Windows key down) left Control held in macOS: left clicks became right
    // clicks and typing turned into Control shortcuts.
    std::mutex held_mu_;
    std::map<std::string, uint32_t> held_keys_;
    uint32_t held_buttons_ = 0;
    void release_held_input(bool all, const std::string& except_key = {}, int except_button = -1);
    std::atomic<bool> kick_watch_{false};
    std::atomic<int64_t> stack_changed_ms_{0};   // last change of which windows are where in the stack
    std::string stack_sig_;                       // (guarded by mu_)
    std::string guest_order_sig_;                 // app windows bottom to top, as last restacked (mu_)
    std::atomic<uint64_t> list_seq_{0};           // window lists read so far (each one after the last)
    std::string trim_report_;   // last output of the runtime profile script
    // Once, after setup: macOS is up and answering, so the installer is no longer needed.
    // Deletes its leftovers inside macOS and the installer images on Windows (~19 GB).
    void post_setup_cleanup();
    // Instant start: recently used apps are read into macOS's memory, and the most recent one
    // is started hidden, so opening it only has to show a window that already exists.
    void prewarm_apps();
    void fetch_system_icons();
    // iOS Simulator devices without Liquid Glass blurs and background indexing (wsm-sim-tune.sh).
    void tune_simulators();
    std::atomic<int64_t> sim_tune_ms_{0};
    void remember_recent(const std::string& bundle_id);
    std::mutex recent_mu_;
    std::string hidden_bundle_;        // started hidden by prewarm_apps; its windows stay
    int64_t hidden_until_ms_ = 0;      // off Windows until the user opens it (guarded by mu_)
    std::function<void(const std::string&)> on_guest_clipboard_;
    std::mutex share_mu_;
    std::string share_url_;
    bool share_on_ = false;
    std::mutex clip_mu_;
    std::string last_clip_;
    std::mutex keyboard_mu_;
    std::string host_keyboard_;
    std::mutex keyboard_sync_mu_;   // one change at a time
    void sync_guest_keyboard();
    void expect_app(const std::string& app);
#ifndef _WIN32
    std::string shared_file_problem(const std::string& file);   // "" = macOS reads it
#endif
    std::mutex sh_mu_;
#ifdef _WIN32
    void* sh_proc_ = nullptr;   // persistent ssh + zsh -s
    void* sh_in_ = nullptr;
    void* sh_out_ = nullptr;
#endif
    std::atomic<int64_t> last_raise_ms_{0};
    std::atomic<uint32_t> last_raise_pid_{0};
    std::atomic<uint32_t> suppressed_buttons_{0};
    float wheel_remainder_ = 0; // host UI thread; retain precise touchpad deltas
    float hwheel_remainder_ = 0;  // the same for sideways scrolling
    int screen_w_ = 1920, screen_h_ = 1080;               // runtime screen, points

    struct Frame { int w = 0, h = 0; std::vector<uint8_t> px; };
    std::mutex frame_mu_;
    std::map<uint32_t, Frame> frames_by_win_;   // last presented pixels (BGRA) per window

    // VNC framebuffer (BGRX) and the area changed since the capture loop last looked.
    std::atomic<bool> vnc_live_{false};
    uintptr_t vnc_sock_ = static_cast<uintptr_t>(~0ULL);
    std::mutex fb_mu_;
    // Writes to the VNC socket come from two threads (update requests, input pokes).
    std::mutex vnc_write_mu_;
    std::vector<uint8_t> fb_;
    int fb_w_ = 0, fb_h_ = 0;
    int dirty_x0_ = 0x7fffffff, dirty_y0_ = 0x7fffffff, dirty_x1_ = 0, dirty_y1_ = 0;
    std::thread vnc_thread_;

    std::mutex cap_mu_;
    std::condition_variable cap_cv_;
    std::atomic<bool> cap_kick_{false};

    std::mutex in_mu_;
    std::condition_variable in_cv_;
    std::deque<std::string> in_q_;

#ifdef _WIN32
    void* watch_proc_ = nullptr;  // HANDLE of the ssh process
#else
    // ssh children other threads may end (stop, kick), and the VNC socket stop() shuts down.
    using Child = std::shared_ptr<platform::Process>;
    std::mutex proc_mu_;
    Child sh_, watch_;            // persistent ssh + zsh -s; the window reporter (proc_mu_)
    std::vector<std::string> ssh_argv(const std::string& command) const;
    // Starts ssh with pipes and puts it in `slot`; null when it can't start or WSM is stopping.
    Child spawn_guest(const std::string& command, Child& slot);
    void end_child(Child& slot);  // kills and reaps it
    void end_commands();
    std::mutex jobs_mu_;
    std::condition_variable jobs_cv_;
    int jobs_ = 0;                // background() jobs still running (jobs_mu_)
    void wait_for_jobs();

    // Wayland tells a program only about keys, buttons and the pointer over its own windows, and
    // nothing can be asked (no GetAsyncKeyState, no GetCursorPos). The state here comes from the
    // events the compositor delivers. See window_streamer_linux.cpp.
    std::set<uint32_t> host_keys_;        // VKs down (held_mu_)
    uint32_t host_mods_seen_ = 0;         // modifier bits an event has confirmed since (held_mu_)
    uint32_t host_buttons_ = 0;           // buttons down, bits as in held_buttons_ (held_mu_)
    uint64_t button_window_[3]{};         // the window each went down in (held_mu_)
    void note_host_modifiers(uint32_t modifiers, uint32_t except_vk = 0);
    void note_host_key(const proto::InputKeyEvent& ev);
    void note_host_button(const proto::InputMouseButtonEvent& ev);
    void release_windows(const std::vector<uint32_t>& gone);   // these windows get no release any more
    void release_after_focus_gone();                           // (mu_ held)
    int64_t focus_gone_ms_ = 0;           // the focused window went at (mu_)
    std::atomic<uint64_t> pending_focus_{0};
    std::atomic<int64_t> pending_focus_ms_{0};
    void run_pending_focus();
    struct Pointer {
        uint64_t window = 0;              // the window it was last over, 0 = none yet
        int x = 0, y = 0;                 // points in it
        int64_t ms = 0;                   // last event
        bool up = false;                  // its last vertical movement went up
        bool left = false;                // it left that window
    };
    std::mutex pointer_mu_;
    Pointer pointer_;
    void note_pointer(uint64_t window, int x, int y);
    Pointer pointer() { std::lock_guard<std::mutex> lk(pointer_mu_); return pointer_; }
#endif
    std::thread watch_thread_, capture_thread_, input_thread_, setup_thread_, menubar_thread_, dump_thread_;
};

} // namespace wsm::runtime
