#pragma once
// The Linux compositor's own part: which windows there are, what the user's input means for them
// and what the runtime hears about it. The desktop itself is behind Backend (Wayland or X11).
//
// Threads: everything here runs on the event-loop thread, except the methods under "Any thread".
// Those only touch the command queue, the published copies and the frame queues, each under a
// lock of its own that is never held while a callback runs. A callback may call them: what it asks
// for is queued, so no window disappears under the code that called it.
#include "frames.hpp"
#include "icon.hpp"
#include "wsm/compositor.hpp"
#include "wsm/window_viewport.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct pollfd;

namespace wsm::compositor::host {

inline constexpr int kHitTransparent = -1;   // hit_caption: nothing drawn here (HTTRANSPARENT)

int64_t now_ms();

enum class Cursor { Arrow, SizeWE, SizeNS, SizeNWSE, SizeNESW };

// What a backend keeps for a window.
struct NativeWindow {
    virtual ~NativeWindow() = default;
};

struct Window {
    uint64_t id = 0;
    uint64_t parent_id = 0;
    uint32_t pid = 0;
    std::string title;
    proto::WindowRect bounds{};      // runtime points
    bool visible = true;
    bool popup = false;              // the guest draws its title bar and frame
    bool menu = false;               // transient, never takes the focus
    bool modal = false;
    bool scaled = false;             // desktop mode: the whole runtime screen, fitted to the window
    bool focused = false;
    bool fullscreen = false;
    bool suppress_escape_release = false;
    bool minimized = false;          // known on X11 only
    bool own_frame = false;          // no desktop title bar to be had: WSM draws one, edges included
    bool wants_fullscreen = false;   // asked for before it was on the desktop
    bool constrained = false;        // tiled or maximized: the desktop decides the size
    bool in_move = false;            // the user is dragging or sizing it
    int sizing_edge = 0;             // wsm::edge while the user drags an edge, else 0
    int grabbed_edge = 0;            // the edge a drag started on; becomes sizing_edge at its first step
    bool anchor_right = false;       // left-edge drag: content stays aligned to the right edge
    bool anchor_bottom = false;      // top-edge drag: content stays aligned to the bottom edge
    float scale = 1.0f;              // points -> pixels: the UI scale, or a fullscreen parent's
    int client_w = 0, client_h = 0;  // pixels, the area frames are drawn in; 0 = not shown yet
    int x = 0, y = 0;                // pixels: on the desktop (X11), or where the runtime put it (Wayland)
    int surface_w = 0, surface_h = 0; // the frame shown now
    int64_t show_by_ms = 0;          // see Engine::may_show
    bool waited = false;
    int64_t host_sized_ms = 0;       // the desktop chose the size and the runtime hasn't answered yet
    uint64_t attached_to = 0;        // menus: the app window they are placed by
    std::string app_id;
    std::vector<IconImage> icons;
    std::shared_ptr<FrameQueue> frames = std::make_shared<FrameQueue>();
    std::unique_ptr<NativeWindow> native;
};

struct PixelRect { int x = 0, y = 0, width = 0, height = 0; };

class Engine;

class Backend {
public:
    virtual ~Backend() = default;
    // In start(), on the caller's thread, before the event loop exists.
    virtual bool connect(std::string& err) = 0;
    virtual std::string describe() const = 0;   // "Wayland, shared memory"

    // The event loop: the descriptors to wait for, then the work. False: the connection is gone.
    virtual bool before_poll(std::vector<pollfd>& fds, int& timeout_ms) = 0;
    virtual bool after_poll(const std::vector<pollfd>& fds) = 0;

    // Makes the desktop window match: shows, hides, sizes and places it. Called for every change.
    virtual void sync(Window& w) = 0;
    virtual void destroy(Window& w) = 0;
    virtual void present(Window& w) = 0;        // a new frame is in w.frames
    virtual void redraw(Window& w) = 0;         // same frame, other place or scale
    virtual void set_title(Window& w) = 0;
    virtual void set_identity(Window& w) = 0;
    virtual void set_fullscreen(Window& w, bool on) = 0;
    virtual void minimize(Window& w) = 0;
    // From a press the backend reported just now; the desktop then follows the pointer itself.
    virtual void begin_move(Window& w) = 0;
    virtual void begin_resize(Window& w, int hit) = 0;
    virtual void set_cursor(Window& w, Cursor cursor) = 0;
    // Bottom first; all are app windows that are shown. The last one is of another app than the
    // front WSM window.
    virtual void restack(const std::vector<Window*>& windows, bool activate) = 0;
};

std::unique_ptr<Backend> make_wayland_backend(Engine& engine);
std::unique_ptr<Backend> make_x11_backend(Engine& engine);

class Engine {
public:
    ~Engine();

    // ---- Any thread ----
    bool start(InputCallbacks callbacks, std::string& err);
    void stop();
    bool running() const { return running_.load(); }
    std::string adapter_name() const;
    bool post(std::function<void()> command);
    bool present(uint64_t id, int width, int height, size_t stride, const uint8_t* bgra, const Rect* dirty);
    bool exists(uint64_t id) const;
    std::vector<WindowSummary> list() const;
    bool screen_rect(uint64_t id, PixelRect& out) const;
    void set_ui_scale(float scale);
    float ui_scale() const { return drawn_scale_.load(); }
    void set_density(float density) { density_.store(density); }

    // ---- Commands, on the event-loop thread ----
    void create_or_update(const proto::WindowDescriptor& desc, const std::string& title);
    void remove(uint64_t id);
    void set_identity(uint64_t id, const std::string& app_id, std::vector<IconImage> icons);
    void request_fullscreen(uint64_t id, bool on);
    void restack(const std::vector<uint64_t>& ids, bool activate);
    void rescale();

    // ---- For the backends, on the event-loop thread ----
    Window* find(uint64_t id);
    std::map<uint64_t, std::unique_ptr<Window>>& windows() { return windows_; }
    // The app window a menu belongs to: the one it names, else one of its app (the runtime's menus
    // name none), else the one last used. Null when there is no app window at all.
    Window* menu_parent(Window& w);
    // Whether size and place come from the runtime now, not from the desktop or the user's drag.
    bool follows_runtime(const Window& w) const;
    PixelRect wanted_rect(Window& w);               // where the runtime wants it; updates w.scale
    WindowViewport view(const Window& w) const;     // where the frame is drawn in the client area
    // Whether to put the window on the desktop now. The first frame and the app's name arrive a
    // moment after the window: shown without them it would flash empty and be taken for an unknown
    // program by the desktop's window rules. sync() is called again when they are in, or after a
    // short wait. Menus don't wait.
    bool may_show(Window& w);
    void publish(Window& w);
    void release_menus_of(uint64_t id);             // before its app window leaves the desktop
    void shown(Window& w);                          // now on the desktop: its waiting menus follow

    // The desktop gave the window this client size. Own: the size asked for; Host: another one,
    // which the runtime hears about; Drag: a step of the user's edge drag (w.x/w.y set before).
    enum class Sized { Own, Host, Drag };
    void sized(Window& w, int width, int height, Sized why);
    void moved(Window& w, int x, int y, bool tell_runtime);
    void drag_ended(Window& w);
    void fullscreen_changed(Window& w, bool on);
    void close_requested(Window& w);
    // `held`: evdev key -> virtual key of the keys already down when the window got the focus.
    void focus_in(Window& w, std::map<uint32_t, uint32_t> held);
    void focus_out(Window& w);
    void key(uint32_t evdev, uint32_t vk, bool pressed, bool repeat);
    void release_keys();                            // the desktop took the keyboard for a while
    void keyboard_layout(const std::string& name);  // the layout in use, whenever it may have changed
    uint64_t last_focused() const { return last_focused_; }   // the app window used last
    bool key_down(uint32_t evdev) const { return keys_.count(evdev) != 0; }
    // Client-area pixels. Buttons: 0 left, 1 right, 2 middle, 3 and 4 the side buttons.
    void pointer_moved(Window& w, int x, int y);
    void pointer_button(Window& w, int button, bool pressed, int x, int y);
    void pointer_left(Window& w);
    void pointer_grabbed();                         // the desktop took the pointer: no releases follow
    void scrolled(Window& w, int x, int y, float notches_x, float notches_y);
    // A touchpad's pinch: `scale` is the fingers' distance over what it was at the start, 0 = it starts.
    void pinched(double scale);
    void dropped(Window& w, const std::vector<std::filesystem::path>& paths);

private:
    struct Published {
        WindowSummary summary;
        PixelRect rect;
        bool on_desktop = false;
        std::shared_ptr<FrameQueue> frames;
    };
    struct Click { uint64_t id = 0; int button = -1; int x = 0, y = 0; int64_t ms = 0; };

    void loop();
    void run_commands();
    void run_timers(int& timeout_ms);
    void wake();
    void drop_window(uint64_t id);
    void sync_menus();
    FrameLayout layout_of(const Window& w) const;
    bool point(const Window& w, int& x, int& y) const;
    int hit(Window& w, int x, int y);
    Window* under(Window& w, int& x, int& y, int& hit);
    void action(const Window& w, proto::WindowActionKind kind, int a = 0, int b = 0);
    void resize_step(Window& w, int phase, int edge);
    void toggle_fullscreen(Window& w);
    double pinch_step_ = 1.0;   // the scale of the pinch's last zoom step
    void send_key(const Window& w, uint32_t vk, bool pressed, bool repeat);
    void send_button(const Window& w, int button, bool pressed, int x, int y, int clicks);
    void release_buttons();
    uint32_t modifiers() const;
    bool vk_down(uint32_t vk) const;

    // Any thread.
    mutable std::mutex published_mu_;
    std::unordered_map<uint64_t, Published> published_;
    mutable std::mutex commands_mu_;
    std::vector<std::function<void()>> commands_;
    bool accepting_ = false;
    std::mutex start_stop_mu_;
    std::thread thread_;
    std::atomic<std::thread::id> loop_thread_{};
    int wake_fd_ = -1;
    std::atomic<bool> running_{false};
    std::atomic<bool> quit_{false};
    std::atomic<float> ui_scale_{1.0f};      // requested
    std::atomic<float> drawn_scale_{1.0f};   // what the open windows are laid out with
    std::atomic<float> density_{1.0f};
    std::string adapter_;                    // written before the thread starts

    // Event-loop thread.
    InputCallbacks callbacks_;
    std::string keyboard_layout_;
    std::unique_ptr<Backend> backend_;
    std::map<uint64_t, std::unique_ptr<Window>> windows_;
    uint64_t focused_ = 0;                   // has the keyboard
    uint64_t last_focused_ = 0;              // the last app window that had it
    uint64_t lost_focus_ = 0;                // left a moment ago, maybe for another WSM window
    int64_t lost_focus_ms_ = 0;
    std::map<uint32_t, uint32_t> keys_;      // evdev key -> virtual key, held down
    uint32_t buttons_ = 0;                   // held down and told to the runtime
    uint64_t button_window_ = 0;
    int button_x_ = 0, button_y_ = 0;
    bool caption_pressed_ = false;           // a title-bar press: a drag or a click?
    uint64_t caption_window_ = 0;
    int caption_x_ = 0, caption_y_ = 0;
    Click last_click_;
    uint32_t swallowed_ = 0;                 // buttons whose release the runtime must not see
    std::set<uint32_t> swallowed_keys_;      // and keys (F11, Alt+Enter)
};

} // namespace wsm::compositor::host
