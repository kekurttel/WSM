// The Wayland desktop. Every window is a surface of the size the desktop knows (the root, one
// stretched pixel: transparent, or black behind a fitted picture) with the frame in a subsurface at
// its own size on top. So the window can run ahead of the runtime while it is resized or tiled,
// and the frame is never stretched to it.
#include "engine.hpp"
#include "keyboard.hpp"
#include "uri_list.hpp"
#include "wsm/platform/display.hpp"
#include "wsm/platform/keys.hpp"
#include "wsm/platform/system.hpp"

#include "cursor-shape-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "pointer-gestures-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "xdg-toplevel-icon-v1-client-protocol.h"

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <iostream>

namespace wsm::compositor::host {

namespace {

constexpr int kBarHeight = 30;             // logical pixels, WSM's own title bar
constexpr int kBarButton = 40;
constexpr int64_t kDragSilenceMs = 2000;
constexpr const char* kUriList = "text/uri-list";
// libinput reports 15 units for a wheel's notch, and a touchpad's fingers in the same unit.
constexpr double kAxisPerNotch = 15.0;

template<typename T> struct Deleter;
#define WSM_WL_DELETER(type, fn) template<> struct Deleter<type> { void operator()(type* p) const { fn(p); } }
WSM_WL_DELETER(wl_surface, wl_surface_destroy);
WSM_WL_DELETER(wl_subsurface, wl_subsurface_destroy);
WSM_WL_DELETER(wl_buffer, wl_buffer_destroy);
WSM_WL_DELETER(wp_viewport, wp_viewport_destroy);
WSM_WL_DELETER(wp_fractional_scale_v1, wp_fractional_scale_v1_destroy);
WSM_WL_DELETER(xdg_surface, xdg_surface_destroy);
WSM_WL_DELETER(xdg_toplevel, xdg_toplevel_destroy);
WSM_WL_DELETER(xdg_popup, xdg_popup_destroy);
WSM_WL_DELETER(xdg_positioner, xdg_positioner_destroy);
WSM_WL_DELETER(zxdg_toplevel_decoration_v1, zxdg_toplevel_decoration_v1_destroy);
WSM_WL_DELETER(wl_data_offer, wl_data_offer_destroy);
WSM_WL_DELETER(wl_callback, wl_callback_destroy);
#undef WSM_WL_DELETER
template<typename T> using Wl = std::unique_ptr<T, Deleter<T>>;

class WaylandBackend;

struct WlBuffer final : NativeBuffer {
    Wl<wl_buffer> handle;
    WaylandBackend* backend = nullptr;
    FrameQueue* queue = nullptr;
    FrameBuffer* buffer = nullptr;
    uint64_t window_id = 0;
};

// A surface showing the newest frame of a queue somewhere in the root.
struct Layer {
    Wl<wl_surface> surface;
    Wl<wl_subsurface> sub;
    Wl<wp_viewport> viewport;
    int x = 0, y = 0, w = 0, h = 0;                      // logical, in the root
    double src_w = 0, src_h = 0;
    int frame_w = 0, frame_h = 0;                        // of the attached buffer; 0 = none yet
};

struct WlWindow final : NativeWindow {
    ~WlWindow() override {
        // Roles before their surfaces, the frame's before the root it sits on.
        bar.sub.reset(); bar.viewport.reset(); bar.surface.reset();
        content.sub.reset(); content.viewport.reset(); content.surface.reset();
        decoration.reset(); popup.reset(); toplevel.reset(); xdg.reset();
        fractional.reset(); viewport.reset(); root.reset();
    }
    Window* window = nullptr;
    WaylandBackend* backend = nullptr;
    Wl<wl_surface> root;
    Wl<wp_viewport> viewport;
    Wl<wp_fractional_scale_v1> fractional;
    Wl<xdg_surface> xdg;
    Wl<xdg_toplevel> toplevel;
    Wl<xdg_popup> popup;
    Wl<zxdg_toplevel_decoration_v1> decoration;
    Layer content, bar;
    FrameQueue bar_frames;
    std::string bar_drawn;                               // what the bar shows now

    int scale120 = 120;                                  // the surface's scale in 1/120
    int width = 0, height = 0;                           // logical, the title bar included
    bool configured = false;                             // may be drawn
    bool black = false, background = false;              // the root's pixel
    int root_w = 0, root_h = 0;                          // last set on the root
    struct State {
        int width = 0, height = 0;
        bool maximized = false, fullscreen = false, resizing = false, tiled = false;
    } next;
    bool popup_moved = false;
    int popup_x = 0, popup_y = 0;                        // from the parent's corner, logical
    PixelRect placed;                                    // what the popup's positioner asked for
    uint32_t reposition_token = 0;
    int cfg_w = 0, cfg_h = 0;                            // the desktop's last size
    bool maximized = false, resizing = false;
    int before_fullscreen_w = 0, before_fullscreen_h = 0;
    int drag_x = 0, drag_y = 0, drag_w = 0, drag_h = 0;  // pixels, where an edge drag began

    double scale() const { return scale120 / 120.0; }
    // Whole logical pixels that cover `pixels`; the frame then has a transparent rest, no stretch.
    int logical_up(int pixels) const { return std::max(1, static_cast<int>(std::ceil(pixels * 120.0 / scale120 - 1e-6))); }
    int logical(double pixels) const { return static_cast<int>(std::lround(pixels * 120.0 / scale120)); }
    int pixels(int logical_size) const { return static_cast<int>(std::lround(logical_size * scale())); }
};

int create_memfd(size_t bytes, void*& data) {
    const int fd = memfd_create("wsm-shm", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, static_cast<off_t>(bytes)) == 0) {
        data = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data != MAP_FAILED) return fd;
    }
    close(fd);
    return -1;
}

class WaylandBackend final : public Backend {
public:
    explicit WaylandBackend(Engine& engine) : engine_(engine) {}
    ~WaylandBackend() override { disconnect(); }

    bool connect(std::string& err) override;
    std::string describe() const override { return "Wayland, shared memory"; }
    bool before_poll(std::vector<pollfd>& fds, int& timeout_ms) override;
    bool after_poll(const std::vector<pollfd>& fds) override;
    void sync(Window& w) override;
    void destroy(Window& w) override;
    void present(Window& w) override;
    void redraw(Window& w) override;
    void set_title(Window& w) override;
    void set_identity(Window& w) override;
    void set_fullscreen(Window& w, bool on) override;
    void minimize(Window& w) override;
    void begin_move(Window& w) override;
    void begin_resize(Window& w, int hit) override;
    void set_cursor(Window& w, Cursor cursor) override;
    void restack(const std::vector<Window*>& windows, bool activate) override;

    // From the listeners.
    void global(uint32_t name, const std::string& interface, uint32_t version);
    void global_removed(uint32_t name);
    void seat_capabilities(uint32_t caps);
    void configure_toplevel(WlWindow& n);
    void configure_popup(WlWindow& n);
    void popup_dismissed(WlWindow& n);
    void close_window(WlWindow& n);
    void scale_changed(WlWindow& n, int scale120);
    void output_scale(wl_output* output, int scale);
    void entered_output(WlWindow& n, wl_output* output);
    void pointer_enter(uint32_t serial, wl_surface* surface, double x, double y);
    void pointer_leave();
    void pointer_motion(double x, double y);
    void pointer_button(uint32_t serial, uint32_t button, bool pressed);
    void pointer_frame();
    void key_enter(wl_surface* surface, const std::vector<uint32_t>& keys);
    void key_leave();
    void layout_known() { engine_.keyboard_layout(keys_.layout_name()); }
    void key(uint32_t serial, uint32_t code, bool pressed);
    void drag_enter(uint32_t serial, wl_surface* surface, wl_data_offer* offer);
    void drag_leave();
    void drag_drop();
    void buffer_released(WlBuffer& b);

    KeyMapper keys_;
    int32_t repeat_rate_ = 25, repeat_delay_ = 600;
    // One pointer frame's scrolling: notches where the device has them, else distance.
    struct Axis { double distance = 0; int discrete = 0; int value120 = 0; bool any = false; } axis_[2];
    uint32_t seat_version_ = 0;
    std::map<wl_data_offer*, bool> offers_;              // -> has files
    bool grab_settled_ = false;

private:
    struct SurfaceRef { WlWindow* window = nullptr; bool bar = false; };
    struct Drop {
        uint64_t window_id = 0;
        int fd = -1;
        std::string data;
        Wl<wl_data_offer> offer;
        size_t poll_index = 0;
    };

    void disconnect();
    static WlWindow* native(const Window& w) { return static_cast<WlWindow*>(w.native.get()); }
    bool make_surface(Window& w, WlWindow& n);
    bool make_layer(WlWindow& n, Layer& layer, bool input);
    void open_toplevel(Window& w);
    bool open_popup(Window& w, Window& parent);
    Wl<xdg_positioner> position(WlWindow& n, Window& w, WlWindow& parent);
    void set_popup_place(WlWindow& n, int width, int height);
    void own_size(WlWindow& n, int& width, int& height);
    int bar_height(const WlWindow& n) const { return n.window->own_frame && !n.window->fullscreen ? kBarHeight : 0; }
    void set_size(WlWindow& n, int width, int height);
    PixelRect client_of(const WlWindow& n) const;
    void draw(WlWindow& n, bool force);
    bool attach(WlWindow& n, Layer& layer, FrameQueue& frames);
    bool place(WlWindow& n, Layer& layer, int x, int y, int w, int h, double src_w, double src_h);
    void draw_bar(WlWindow& n);
    void bar_button(WlWindow& n, uint32_t button, bool pressed);
    void apply_icon(Window& w);
    void end_grab();
    SurfaceRef ref(wl_surface* surface) const;
    void motion_to(double x, double y);
    void apply_cursor();
    int64_t next_repeat_ms_ = 0;
    uint32_t repeat_key_ = 0;

    Engine& engine_;
    wl_display* display_ = nullptr;
    bool reading_ = false;
    bool lost_ = false;
    wl_registry* registry_ = nullptr;
    wl_compositor* compositor_ = nullptr;
    wl_subcompositor* subcompositor_ = nullptr;
    wl_shm* shm_ = nullptr;
    wp_viewporter* viewporter_ = nullptr;
    xdg_wm_base* wm_base_ = nullptr;
    wp_fractional_scale_manager_v1* fractional_ = nullptr;
    zxdg_decoration_manager_v1* decorations_ = nullptr;
    xdg_activation_v1* activation_ = nullptr;
    wp_cursor_shape_manager_v1* shapes_ = nullptr;
    zwp_pointer_gestures_v1* gestures_ = nullptr;
    xdg_toplevel_icon_manager_v1* icons_ = nullptr;
    wl_data_device_manager* data_manager_ = nullptr;
    wl_data_device* data_device_ = nullptr;
    wl_seat* seat_ = nullptr;
    uint32_t seat_name_ = 0;
    wl_pointer* pointer_ = nullptr;
    wl_keyboard* keyboard_ = nullptr;
    wp_cursor_shape_device_v1* shape_device_ = nullptr;
    zwp_pointer_gesture_pinch_v1* pinch_ = nullptr;
    std::map<uint32_t, wl_output*> outputs_;
    std::map<wl_output*, int> output_scales_;
    Wl<wl_buffer> clear_, black_;                        // one pixel each
    int default_scale120_ = 120;

    std::map<wl_surface*, SurfaceRef> surfaces_;
    std::map<uint64_t, proto::WindowRect> dismissed_;    // menus the desktop closed, as they were

    SurfaceRef pointer_on_;
    double pointer_x_ = 0, pointer_y_ = 0;
    uint32_t enter_serial_ = 0, press_serial_ = 0, input_serial_ = 0;
    int64_t bar_click_ms_ = 0;
    Cursor cursor_ = Cursor::Arrow;
    uint32_t cursor_serial_ = 0;                         // the enter it was set for
    wl_cursor_theme* theme_ = nullptr;
    int theme_scale_ = 0;
    wl_surface* cursor_surface_ = nullptr;
    WlWindow* grab_ = nullptr;                           // the desktop resizes it by an edge
    int64_t grab_ms_ = 0;
    Wl<wl_callback> grab_sync_;
    // A window waiting for the desktop's leave to come to the front.
    struct Raise { WaylandBackend* backend; uint64_t window_id; xdg_activation_token_v1* token; };
    std::vector<std::unique_ptr<Raise>> raises_;
    WlWindow* keyboard_on_ = nullptr;
    WlWindow* drag_on_ = nullptr;
    wl_data_offer* drag_offer_ = nullptr;
    std::vector<std::unique_ptr<Drop>> drops_;
};

// ---------------------------------------------------------------- listeners

WaylandBackend& of(void* data) { return *static_cast<WaylandBackend*>(data); }
WlWindow& window_of(void* data) { return *static_cast<WlWindow*>(data); }

const wl_registry_listener kRegistry = {
    [](void* d, wl_registry*, uint32_t name, const char* interface, uint32_t version) { of(d).global(name, interface, version); },
    [](void* d, wl_registry*, uint32_t name) { of(d).global_removed(name); },
};

const xdg_wm_base_listener kWmBase = {
    [](void*, xdg_wm_base* base, uint32_t serial) { xdg_wm_base_pong(base, serial); },
};

const wl_seat_listener kSeat = {
    [](void* d, wl_seat*, uint32_t caps) { of(d).seat_capabilities(caps); },
    [](void*, wl_seat*, const char*) {},
};

const wl_output_listener kOutput = {
    [](void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, int32_t) {},
    [](void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {},
    [](void*, wl_output*) {},
    [](void* d, wl_output* o, int32_t scale) { of(d).output_scale(o, scale); },
    [](void*, wl_output*, const char*) {},
    [](void*, wl_output*, const char*) {},
};

const wl_surface_listener kSurface = {
    [](void* d, wl_surface*, wl_output* o) { auto& n = window_of(d); n.backend->entered_output(n, o); },
    [](void*, wl_surface*, wl_output*) {},
    [](void* d, wl_surface*, int32_t factor) { auto& n = window_of(d); if (!n.fractional) n.backend->scale_changed(n, factor * 120); },
    [](void*, wl_surface*, uint32_t) {},
};

const wp_fractional_scale_v1_listener kFractional = {
    [](void* d, wp_fractional_scale_v1*, uint32_t scale) { auto& n = window_of(d); n.backend->scale_changed(n, static_cast<int>(scale)); },
};

const xdg_surface_listener kXdgSurface = {
    [](void* d, xdg_surface* s, uint32_t serial) {
        auto& n = window_of(d);
        xdg_surface_ack_configure(s, serial);
        if (n.popup) n.backend->configure_popup(n);
        else n.backend->configure_toplevel(n);
    },
};

const xdg_toplevel_listener kToplevel = {
    [](void* d, xdg_toplevel*, int32_t width, int32_t height, wl_array* states) {
        WlWindow::State s;
        s.width = width;
        s.height = height;
        const auto* list = static_cast<const uint32_t*>(states->data);
        for (size_t i = 0; i < states->size / sizeof(uint32_t); ++i) {
            switch (list[i]) {
                case XDG_TOPLEVEL_STATE_MAXIMIZED:    s.maximized = true; break;
                case XDG_TOPLEVEL_STATE_FULLSCREEN:   s.fullscreen = true; break;
                case XDG_TOPLEVEL_STATE_RESIZING:     s.resizing = true; break;
                case XDG_TOPLEVEL_STATE_TILED_LEFT:
                case XDG_TOPLEVEL_STATE_TILED_RIGHT:
                case XDG_TOPLEVEL_STATE_TILED_TOP:
                case XDG_TOPLEVEL_STATE_TILED_BOTTOM: s.tiled = true; break;
                default: break;
            }
        }
        window_of(d).next = s;
    },
    [](void* d, xdg_toplevel*) { auto& n = window_of(d); n.backend->close_window(n); },
    [](void*, xdg_toplevel*, int32_t, int32_t) {},
    [](void*, xdg_toplevel*, wl_array*) {},
};

const zxdg_toplevel_decoration_v1_listener kDecoration = {
    [](void* d, zxdg_toplevel_decoration_v1*, uint32_t mode) {
        // No title bar from the desktop for a window that needs one: draw it here.
        auto& n = window_of(d);
        n.window->own_frame = !n.window->popup && mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    },
};

const xdg_popup_listener kPopup = {
    [](void* d, xdg_popup*, int32_t x, int32_t y, int32_t width, int32_t height) {
        auto& n = window_of(d);
        n.popup_x = x;
        n.popup_y = y;
        n.next.width = width;
        n.next.height = height;
    },
    [](void* d, xdg_popup*) { auto& n = window_of(d); n.backend->popup_dismissed(n); },
    [](void*, xdg_popup*, uint32_t) {},
};

const wl_buffer_listener kBuffer = {
    [](void* d, wl_buffer*) { auto& b = *static_cast<WlBuffer*>(d); b.backend->buffer_released(b); },
};

// By name: newer libwayland versions add events at the end that this version never binds.
const wl_pointer_listener kPointer = [] {
    wl_pointer_listener l{};
    l.enter = [](void* d, wl_pointer*, uint32_t serial, wl_surface* s, wl_fixed_t x, wl_fixed_t y) {
        of(d).pointer_enter(serial, s, wl_fixed_to_double(x), wl_fixed_to_double(y));
    };
    l.leave = [](void* d, wl_pointer*, uint32_t, wl_surface*) { of(d).pointer_leave(); };
    l.motion = [](void* d, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) { of(d).pointer_motion(wl_fixed_to_double(x), wl_fixed_to_double(y)); };
    l.button = [](void* d, wl_pointer*, uint32_t serial, uint32_t, uint32_t button, uint32_t state) {
        of(d).pointer_button(serial, button, state == WL_POINTER_BUTTON_STATE_PRESSED);
    };
    l.axis = [](void* d, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
        if (axis > 1) return;
        auto& b = of(d);
        b.axis_[axis].distance += wl_fixed_to_double(value);
        b.axis_[axis].any = true;
        if (b.seat_version_ < WL_POINTER_FRAME_SINCE_VERSION) b.pointer_frame();
    };
    l.frame = [](void* d, wl_pointer*) { of(d).pointer_frame(); };
    l.axis_source = [](void*, wl_pointer*, uint32_t) {};
    l.axis_stop = [](void*, wl_pointer*, uint32_t, uint32_t) {};
    l.axis_discrete = [](void* d, wl_pointer*, uint32_t axis, int32_t steps) { if (axis <= 1) { of(d).axis_[axis].discrete += steps; of(d).axis_[axis].any = true; } };
    l.axis_value120 = [](void* d, wl_pointer*, uint32_t axis, int32_t v) { if (axis <= 1) { of(d).axis_[axis].value120 += v; of(d).axis_[axis].any = true; } };
    l.axis_relative_direction = [](void*, wl_pointer*, uint32_t, uint32_t) {};
    return l;
}();

const wl_keyboard_listener kKeyboard = {
    [](void* d, wl_keyboard*, uint32_t format, int32_t fd, uint32_t size) {
        if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 0) {
            void* text = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (text != MAP_FAILED) {
                of(d).keys_.load(std::string(static_cast<const char*>(text), strnlen(static_cast<const char*>(text), size)).c_str());
                munmap(text, size);
            }
        }
        close(fd);
    },
    [](void* d, wl_keyboard*, uint32_t, wl_surface* s, wl_array* keys) {
        const auto* list = static_cast<const uint32_t*>(keys->data);
        of(d).key_enter(s, std::vector<uint32_t>(list, list + keys->size / sizeof(uint32_t)));
    },
    [](void* d, wl_keyboard*, uint32_t, wl_surface*) { of(d).key_leave(); },
    [](void* d, wl_keyboard*, uint32_t serial, uint32_t, uint32_t key, uint32_t state) {
        of(d).key(serial, key, state == WL_KEYBOARD_KEY_STATE_PRESSED);
    },
    [](void* d, wl_keyboard*, uint32_t, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
        of(d).keys_.modifiers(depressed, latched, locked, 0, 0, group);
        of(d).layout_known();
    },
    [](void* d, wl_keyboard*, int32_t rate, int32_t delay) { of(d).repeat_rate_ = rate; of(d).repeat_delay_ = delay; },
};

const wl_data_offer_listener kOffer = {
    [](void* d, wl_data_offer* o, const char* type) { if (std::strcmp(type, kUriList) == 0) of(d).offers_[o] = true; },
    [](void*, wl_data_offer*, uint32_t) {},
    [](void*, wl_data_offer*, uint32_t) {},
};

const wl_data_device_listener kDataDevice = {
    [](void* d, wl_data_device*, wl_data_offer* o) { of(d).offers_[o] = false; wl_data_offer_add_listener(o, &kOffer, d); },
    [](void* d, wl_data_device*, uint32_t serial, wl_surface* s, wl_fixed_t, wl_fixed_t, wl_data_offer* o) { of(d).drag_enter(serial, s, o); },
    [](void* d, wl_data_device*) { of(d).drag_leave(); },
    [](void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {},
    [](void* d, wl_data_device*) { of(d).drag_drop(); },
    // The clipboard is the clipboard bridge's business, not a window's.
    [](void* d, wl_data_device*, wl_data_offer* o) { if (o) { of(d).offers_.erase(o); wl_data_offer_destroy(o); } },
};

// ---------------------------------------------------------------- the connection

template<typename T> T* bind(wl_registry* r, uint32_t name, const wl_interface& i, uint32_t have, uint32_t want) {
    return static_cast<T*>(wl_registry_bind(r, name, &i, std::min(have, want)));
}

void WaylandBackend::global(uint32_t name, const std::string& interface, uint32_t version) {
    auto is = [&](const wl_interface& i) { return interface == i.name; };
    if (is(wl_compositor_interface)) compositor_ = bind<wl_compositor>(registry_, name, wl_compositor_interface, version, 6);
    else if (is(wl_subcompositor_interface)) subcompositor_ = bind<wl_subcompositor>(registry_, name, wl_subcompositor_interface, version, 1);
    else if (is(wl_shm_interface)) shm_ = bind<wl_shm>(registry_, name, wl_shm_interface, version, 1);
    else if (is(wp_viewporter_interface)) viewporter_ = bind<wp_viewporter>(registry_, name, wp_viewporter_interface, version, 1);
    else if (is(wp_fractional_scale_manager_v1_interface))
        fractional_ = bind<wp_fractional_scale_manager_v1>(registry_, name, wp_fractional_scale_manager_v1_interface, version, 1);
    else if (is(zxdg_decoration_manager_v1_interface))
        decorations_ = bind<zxdg_decoration_manager_v1>(registry_, name, zxdg_decoration_manager_v1_interface, version, 1);
    else if (is(xdg_activation_v1_interface)) activation_ = bind<xdg_activation_v1>(registry_, name, xdg_activation_v1_interface, version, 1);
    else if (is(zwp_pointer_gestures_v1_interface))
        gestures_ = bind<zwp_pointer_gestures_v1>(registry_, name, zwp_pointer_gestures_v1_interface, version, 1);
    else if (is(wp_cursor_shape_manager_v1_interface))
        shapes_ = bind<wp_cursor_shape_manager_v1>(registry_, name, wp_cursor_shape_manager_v1_interface, version, 1);
    else if (is(xdg_toplevel_icon_manager_v1_interface))
        icons_ = bind<xdg_toplevel_icon_manager_v1>(registry_, name, xdg_toplevel_icon_manager_v1_interface, version, 1);
    else if (is(wl_data_device_manager_interface))
        data_manager_ = bind<wl_data_device_manager>(registry_, name, wl_data_device_manager_interface, version, 3);
    else if (is(xdg_wm_base_interface)) {
        wm_base_ = bind<xdg_wm_base>(registry_, name, xdg_wm_base_interface, version, 5);
        xdg_wm_base_add_listener(wm_base_, &kWmBase, this);
    } else if (is(wl_output_interface)) {
        auto* o = bind<wl_output>(registry_, name, wl_output_interface, version, 4);
        outputs_[name] = o;
        output_scales_[o] = 1;
        wl_output_add_listener(o, &kOutput, this);
    } else if (is(wl_seat_interface) && !seat_) {   // the first seat: WSM has one keyboard focus
        seat_version_ = std::min(version, 9u);
        seat_name_ = name;
        seat_ = bind<wl_seat>(registry_, name, wl_seat_interface, version, 9);
        wl_seat_add_listener(seat_, &kSeat, this);
    }
}

void WaylandBackend::global_removed(uint32_t name) {
    if (auto it = outputs_.find(name); it != outputs_.end()) {
        output_scales_.erase(it->second);
        if (wl_output_get_version(it->second) >= WL_OUTPUT_RELEASE_SINCE_VERSION) wl_output_release(it->second);
        else wl_output_destroy(it->second);
        outputs_.erase(it);
    } else if (seat_ && name == seat_name_) {
        seat_capabilities(0);
        if (data_device_) { wl_data_device_destroy(data_device_); data_device_ = nullptr; }
        wl_seat_destroy(seat_);
        seat_ = nullptr;
    }
}

bool WaylandBackend::connect(std::string& err) {
    display_ = wl_display_connect(nullptr);
    if (!display_) {
        err = "Could not connect to the Wayland compositor (" + platform::env("WAYLAND_DISPLAY") + "): " + std::strerror(errno);
        return false;
    }
    registry_ = wl_display_get_registry(display_);
    wl_registry_add_listener(registry_, &kRegistry, this);
    // Twice: the globals, then what those say about themselves.
    if (wl_display_roundtrip(display_) < 0 || wl_display_roundtrip(display_) < 0) {
        err = "The Wayland compositor closed the connection";
        return false;
    }
    const char* missing = !compositor_ ? "wl_compositor" : !subcompositor_ ? "wl_subcompositor" : !shm_ ? "wl_shm"
                        : !wm_base_ ? "xdg_wm_base" : !viewporter_ ? "wp_viewporter" : nullptr;
    if (missing) {
        err = std::string("The Wayland compositor does not offer ") + missing;
        return false;
    }
    void* data = nullptr;
    const int fd = create_memfd(8, data);
    if (fd < 0) { err = "Shared memory is not available"; return false; }
    static_cast<uint32_t*>(data)[0] = 0;
    static_cast<uint32_t*>(data)[1] = 0xff000000u;
    wl_shm_pool* pool = wl_shm_create_pool(shm_, fd, 8);
    clear_.reset(wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888));
    black_.reset(wl_shm_pool_create_buffer(pool, 4, 1, 1, 4, WL_SHM_FORMAT_ARGB8888));
    wl_shm_pool_destroy(pool);
    munmap(data, 8);
    close(fd);
    // The scale of a window's monitor is only known once the window is there; start from the
    // primary one's, which is right for most windows from their first pixel.
    for (const auto& m : platform::monitors())
        if (m.primary && m.scale > 0) default_scale120_ = static_cast<int>(std::lround(m.scale * 120));
    return true;
}

void WaylandBackend::disconnect() {
    if (!display_) return;
    if (reading_) { wl_display_cancel_read(display_); reading_ = false; }
    drops_.clear();
    for (auto& [offer, files] : offers_) wl_data_offer_destroy(offer);
    offers_.clear();
    for (auto& raise : raises_) xdg_activation_token_v1_destroy(raise->token);
    raises_.clear();
    grab_sync_.reset();
    clear_.reset();
    black_.reset();
    if (cursor_surface_) wl_surface_destroy(cursor_surface_);
    if (theme_) wl_cursor_theme_destroy(theme_);
    if (shape_device_) wp_cursor_shape_device_v1_destroy(shape_device_);
    if (pinch_) zwp_pointer_gesture_pinch_v1_destroy(pinch_);
    if (gestures_) zwp_pointer_gestures_v1_destroy(gestures_);
    if (pointer_) wl_pointer_destroy(pointer_);
    if (keyboard_) wl_keyboard_destroy(keyboard_);
    if (data_device_) wl_data_device_destroy(data_device_);
    if (data_manager_) wl_data_device_manager_destroy(data_manager_);
    if (seat_) wl_seat_destroy(seat_);
    for (auto& [name, o] : outputs_) wl_output_destroy(o);
    if (icons_) xdg_toplevel_icon_manager_v1_destroy(icons_);
    if (shapes_) wp_cursor_shape_manager_v1_destroy(shapes_);
    if (activation_) xdg_activation_v1_destroy(activation_);
    if (decorations_) zxdg_decoration_manager_v1_destroy(decorations_);
    if (fractional_) wp_fractional_scale_manager_v1_destroy(fractional_);
    if (wm_base_) xdg_wm_base_destroy(wm_base_);
    if (viewporter_) wp_viewporter_destroy(viewporter_);
    if (shm_) wl_shm_destroy(shm_);
    if (subcompositor_) wl_subcompositor_destroy(subcompositor_);
    if (compositor_) wl_compositor_destroy(compositor_);
    if (registry_) wl_registry_destroy(registry_);
    wl_display_disconnect(display_);
    display_ = nullptr;
}

bool WaylandBackend::before_poll(std::vector<pollfd>& fds, int& timeout_ms) {
    auto wait_at_most = [&](int64_t ms) {
        const int t = static_cast<int>(std::max<int64_t>(0, ms));
        timeout_ms = timeout_ms < 0 ? t : std::min(timeout_ms, t);
    };
    const int64_t now = now_ms();
    if (repeat_key_ && repeat_rate_ > 0) {
        if (now >= next_repeat_ms_) {
            engine_.key(repeat_key_, keys_.vk(repeat_key_), true, true);
            next_repeat_ms_ = std::max(next_repeat_ms_ + 1000 / repeat_rate_, now);
        }
        wait_at_most(next_repeat_ms_ - now);
    }
    if (grab_ && !grab_->resizing) {
        // Some desktops don't say when a resize is over; without a step for a while it is.
        if (now - grab_ms_ >= kDragSilenceMs) end_grab();
        else wait_at_most(grab_ms_ + kDragSilenceMs - now);
    }

    while (wl_display_prepare_read(display_) != 0) {
        if (wl_display_dispatch_pending(display_) < 0) { lost_ = true; break; }
        timeout_ms = 0;   // what came in may have changed the timers: come round again
    }
    if (!lost_) {
        reading_ = true;
        short events = POLLIN;
        if (wl_display_flush(display_) < 0) {
            if (errno == EAGAIN) events |= POLLOUT;
            else if (errno != EPIPE) lost_ = true;   // EPIPE: read first, the reason is in there
        }
        fds.push_back({wl_display_get_fd(display_), events, 0});
        for (auto& drop : drops_) {
            drop->poll_index = fds.size();
            fds.push_back({drop->fd, POLLIN, 0});
        }
    }
    if (lost_) std::cerr << "[compositor] Wayland connection lost: " << std::strerror(wl_display_get_error(display_)) << "\n";
    return !lost_;
}

bool WaylandBackend::after_poll(const std::vector<pollfd>& fds) {
    const short got = fds[1].revents;
    reading_ = false;
    bool ok = true;
    if (got & (POLLIN | POLLHUP | POLLERR)) ok = wl_display_read_events(display_) == 0;
    else wl_display_cancel_read(display_);
    if (ok) ok = wl_display_dispatch_pending(display_) >= 0;
    if (!ok) {
        const int error = wl_display_get_error(display_);
        std::cerr << "[compositor] Wayland connection lost: " << std::strerror(error);
        if (error == EPROTO) {
            const wl_interface* interface = nullptr;
            uint32_t id = 0;
            const uint32_t code = wl_display_get_protocol_error(display_, &interface, &id);
            std::cerr << " (" << (interface ? interface->name : "?") << "#" << id << " error " << code << ")";
        }
        std::cerr << "\n";
        lost_ = true;
        return false;
    }
    // Dropped files: the list comes through a pipe, at the pace of the program they come from.
    for (size_t i = 0; i < drops_.size();) {
        Drop& drop = *drops_[i];
        bool done = false;
        if (drop.poll_index < fds.size() && drop.poll_index > 0 && fds[drop.poll_index].revents) {
            char chunk[4096];
            const ssize_t n = read(drop.fd, chunk, sizeof(chunk));
            if (n > 0 && drop.data.size() < kMaxUriList) drop.data.append(chunk, static_cast<size_t>(n));
            else if (n >= 0 || (errno != EAGAIN && errno != EINTR)) done = true;
        }
        if (!done) { ++i; continue; }
        close(drop.fd);
        if (wl_data_offer_get_version(drop.offer.get()) >= WL_DATA_OFFER_FINISH_SINCE_VERSION) wl_data_offer_finish(drop.offer.get());
        const auto files = files_of_uri_list(drop.data);
        const uint64_t id = drop.window_id;
        drops_.erase(drops_.begin() + static_cast<ptrdiff_t>(i));
        if (Window* w = engine_.find(id)) engine_.dropped(*w, files);
    }
    return true;
}

// ---------------------------------------------------------------- surfaces

bool WaylandBackend::make_layer(WlWindow& n, Layer& layer, bool input) {
    layer.surface.reset(wl_compositor_create_surface(compositor_));
    layer.sub.reset(wl_subcompositor_get_subsurface(subcompositor_, layer.surface.get(), n.root.get()));
    layer.viewport.reset(wp_viewporter_get_viewport(viewporter_, layer.surface.get()));
    if (!input) {
        // The root gets all the input: it covers the window whatever the frame does.
        wl_region* none = wl_compositor_create_region(compositor_);
        wl_surface_set_input_region(layer.surface.get(), none);
        wl_region_destroy(none);
    }
    return true;
}

bool WaylandBackend::make_surface(Window& w, WlWindow& n) {
    n.window = &w;
    n.backend = this;
    n.scale120 = default_scale120_;
    n.root.reset(wl_compositor_create_surface(compositor_));
    if (!n.root) return false;
    wl_surface_add_listener(n.root.get(), &kSurface, &n);
    surfaces_[n.root.get()] = {&n, false};
    n.viewport.reset(wp_viewporter_get_viewport(viewporter_, n.root.get()));
    if (fractional_) {
        n.fractional.reset(wp_fractional_scale_manager_v1_get_fractional_scale(fractional_, n.root.get()));
        wp_fractional_scale_v1_add_listener(n.fractional.get(), &kFractional, &n);
    }
    make_layer(n, n.content, false);
    n.xdg.reset(xdg_wm_base_get_xdg_surface(wm_base_, n.root.get()));
    xdg_surface_add_listener(n.xdg.get(), &kXdgSurface, &n);
    return true;
}

void WaylandBackend::open_toplevel(Window& w) {
    auto fresh = std::make_unique<WlWindow>();
    WlWindow& n = *fresh;
    if (!make_surface(w, n)) return;
    w.native = std::move(fresh);
    n.toplevel.reset(xdg_surface_get_toplevel(n.xdg.get()));
    xdg_toplevel_add_listener(n.toplevel.get(), &kToplevel, &n);
    w.own_frame = false;
    if (decorations_) {
        // App windows bring macOS's title bar in their frame; the others get the desktop's.
        n.decoration.reset(zxdg_decoration_manager_v1_get_toplevel_decoration(decorations_, n.toplevel.get()));
        zxdg_toplevel_decoration_v1_add_listener(n.decoration.get(), &kDecoration, &n);
        zxdg_toplevel_decoration_v1_set_mode(n.decoration.get(), w.popup ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                                                                         : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    } else {
        w.own_frame = !w.popup;
    }
    set_title(w);
    set_identity(w);
    if (w.modal)
        if (Window* p = engine_.find(w.parent_id); p && p->native && native(*p)->toplevel)
            xdg_toplevel_set_parent(n.toplevel.get(), native(*p)->toplevel.get());
    if (w.wants_fullscreen) xdg_toplevel_set_fullscreen(n.toplevel.get(), nullptr);
    w.wants_fullscreen = false;
    wl_surface_commit(n.root.get());
}

// Menus sit where the runtime has them relative to their app window: a popup is the one kind of
// Wayland window that is placed by its parent, and it takes no keyboard focus.
Wl<xdg_positioner> WaylandBackend::position(WlWindow& n, Window& w, WlWindow& parent) {
    const PixelRect r = engine_.wanted_rect(w);
    const int px = r.x - parent.window->x, py = r.y - parent.window->y;
    n.placed = {px, py, r.width, r.height};
    const int x = parent.logical(px), y = parent.logical(py) + bar_height(parent);
    Wl<xdg_positioner> p(xdg_wm_base_create_positioner(wm_base_));
    xdg_positioner_set_size(p.get(), n.logical_up(r.width), n.logical_up(r.height));
    // The anchor has to be inside the parent; the offset takes the menu out of it.
    const int ax = std::clamp(x, 0, std::max(0, parent.width - 1)), ay = std::clamp(y, 0, std::max(0, parent.height - 1));
    xdg_positioner_set_anchor_rect(p.get(), ax, ay, 1, 1);
    xdg_positioner_set_anchor(p.get(), XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(p.get(), XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_offset(p.get(), x - ax, y - ay);
    // macOS kept the menu on its own screen, which says nothing about this one.
    xdg_positioner_set_constraint_adjustment(p.get(), XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
                                                      XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
    return p;
}

bool WaylandBackend::open_popup(Window& w, Window& parent) {
    WlWindow* on = native(parent);
    auto fresh = std::make_unique<WlWindow>();
    WlWindow& n = *fresh;
    if (!make_surface(w, n)) return false;
    n.scale120 = on->scale120;
    w.attached_to = parent.id;
    w.native = std::move(fresh);
    const auto place = position(n, w, *on);
    n.popup.reset(xdg_surface_get_popup(n.xdg.get(), on->xdg.get(), place.get()));
    xdg_popup_add_listener(n.popup.get(), &kPopup, &n);
    wl_surface_commit(n.root.get());
    return true;
}

void WaylandBackend::sync(Window& w) {
    if (!w.visible) {
        dismissed_.erase(w.id);
        if (w.native) {
            engine_.release_menus_of(w.id);
            destroy(w);
        }
        return;
    }
    if (WlWindow* n = native(w)) {
        if (n->popup) {
            Window* p = engine_.find(w.attached_to);
            if (!p || !p->native || !n->configured) return;
            const PixelRect before = n->placed;
            const auto place = position(*n, w, *native(*p));
            const PixelRect& now = n->placed;
            if (before.x == now.x && before.y == now.y && before.width == now.width && before.height == now.height) return;
            if (xdg_popup_get_version(n->popup.get()) >= XDG_POPUP_REPOSITION_SINCE_VERSION) {
                xdg_popup_reposition(n->popup.get(), place.get(), ++n->reposition_token);
            } else {
                destroy(w);
                open_popup(w, *p);
            }
            return;
        }
        if (!w.fullscreen && !w.in_move) {
            const PixelRect r = engine_.wanted_rect(w);
            w.x = r.x;
            w.y = r.y;
        }
        if (!n->configured) return;
        if (engine_.follows_runtime(w)) {
            int width = 0, height = 0;
            own_size(*n, width, height);
            if (width != n->width || height != n->height) {
                set_size(*n, width, height);
                const PixelRect c = client_of(*n);
                engine_.sized(w, c.width, c.height, Engine::Sized::Own);
            }
        }
        draw(*n, false);
        return;
    }
    if (w.menu) {
        if (auto it = dismissed_.find(w.id); it != dismissed_.end()) {
            const auto& b = it->second;
            if (b.x == w.bounds.x && b.y == w.bounds.y && b.width == w.bounds.width && b.height == w.bounds.height) return;
            dismissed_.erase(it);
        }
        if (Window* p = engine_.menu_parent(w)) {
            if (p->native && native(*p)->configured) open_popup(w, *p);
            return;   // else as soon as its window is shown
        }
        // No app window at all (Spotlight over nothing): a window of its own.
    }
    if (engine_.may_show(w)) open_toplevel(w);
}

void WaylandBackend::destroy(Window& w) {
    dismissed_.erase(w.id);
    WlWindow* n = native(w);
    if (n) {
        surfaces_.erase(n->root.get());
        if (n->bar.surface) surfaces_.erase(n->bar.surface.get());
        if (pointer_on_.window == n) pointer_on_ = {};
        if (grab_ == n) { grab_ = nullptr; grab_sync_.reset(); }
        if (keyboard_on_ == n) {
            keyboard_on_ = nullptr;
            repeat_key_ = 0;
            engine_.focus_out(w);
        }
        if (drag_on_ == n) drag_on_ = nullptr;
        n->bar_frames.close();
        w.native.reset();
        w.frames->recall();
    }
    w.client_w = w.client_h = 0;
    w.surface_w = w.surface_h = 0;
    w.fullscreen = w.constrained = w.in_move = false;
    w.sizing_edge = w.grabbed_edge = 0;
}

// The size the runtime's window has on this desktop, in logical pixels, the title bar included.
void WaylandBackend::own_size(WlWindow& n, int& width, int& height) {
    const PixelRect r = engine_.wanted_rect(*n.window);
    width = n.logical_up(r.width);
    height = n.logical_up(r.height) + (n.window->own_frame ? kBarHeight : 0);
}

void WaylandBackend::set_size(WlWindow& n, int width, int height) {
    n.width = std::max(1, width);
    n.height = std::max(1 + bar_height(n), height);
}

PixelRect WaylandBackend::client_of(const WlWindow& n) const {
    return {n.window->x, n.window->y, std::max(1, n.pixels(n.width)), std::max(1, n.pixels(n.height - bar_height(n)))};
}

void WaylandBackend::configure_toplevel(WlWindow& n) {
    Window& w = *n.window;
    const WlWindow::State s = n.next;
    const bool first = !n.configured;
    const bool was_fullscreen = w.fullscreen, was_constrained = w.constrained, was_resizing = n.resizing;
    n.configured = true;
    n.maximized = s.maximized;
    n.resizing = s.resizing;
    w.constrained = s.maximized || s.tiled;
    if (first) w.scale = engine_.ui_scale();

    int own_w = 0, own_h = 0;
    own_size(n, own_w, own_h);
    const bool given = s.width > 0 && s.height > 0;
    // A desktop repeats its last size with every change of state (focus, say). For a floating
    // window that has resized since, that is old news, not a wish.
    const bool news = s.width != n.cfg_w || s.height != n.cfg_h;
    n.cfg_w = s.width;
    n.cfg_h = s.height;
    const int before_w = n.width, before_h = n.height;
    if (s.fullscreen && !was_fullscreen) { n.before_fullscreen_w = n.width; n.before_fullscreen_h = n.height; }
    if (given && (first || news || w.constrained || s.fullscreen || s.resizing || was_fullscreen)) {
        n.width = s.width;
        n.height = s.height;
    } else if (first || was_fullscreen || (was_constrained && !w.constrained)) {
        n.width = w.scaled && n.before_fullscreen_w ? n.before_fullscreen_w : own_w;
        n.height = w.scaled && n.before_fullscreen_h ? n.before_fullscreen_h : own_h;
    }
    auto near = [](int aw, int ah, int bw, int bh) { return std::abs(aw - bw) <= 1 && std::abs(ah - bh) <= 1; };
    const PixelRect virtual_place = engine_.wanted_rect(w);

    if (s.fullscreen != was_fullscreen) {
        w.x = s.fullscreen ? 0 : virtual_place.x;
        w.y = s.fullscreen ? 0 : virtual_place.y;
        const bool own_frame = w.own_frame;
        if (s.fullscreen) w.own_frame = false;   // no title bar in the size below
        PixelRect c = client_of(n);
        if (!s.fullscreen && own_frame) c.height = std::max(1, n.pixels(n.height - kBarHeight));
        w.own_frame = own_frame;
        engine_.sized(w, c.width, c.height, Engine::Sized::Own);
        engine_.fullscreen_changed(w, s.fullscreen);
        if (!s.fullscreen && given && !near(n.width, n.height, n.before_fullscreen_w, n.before_fullscreen_h) &&
            !near(n.width, n.height, own_w, own_h))
            engine_.sized(w, c.width, c.height, Engine::Sized::Host);
    } else if ((s.resizing || grab_ == &n) && !w.fullscreen && !first) {
        if (!w.sizing_edge) {
            n.drag_x = w.x; n.drag_y = w.y;
            n.drag_w = w.client_w; n.drag_h = w.client_h;
        }
        const PixelRect c = client_of(n);
        const int e = w.sizing_edge ? w.sizing_edge : w.grabbed_edge;
        if (e == edge::Left || e == edge::TopLeft || e == edge::BottomLeft) w.x = n.drag_x + n.drag_w - c.width;
        if (e == edge::Top || e == edge::TopLeft || e == edge::TopRight) w.y = n.drag_y + n.drag_h - c.height;
        grab_ms_ = now_ms();
        engine_.sized(w, c.width, c.height, Engine::Sized::Drag);
    } else {
        if (!w.fullscreen) { w.x = virtual_place.x; w.y = virtual_place.y; }
        const PixelRect c = client_of(n);
        const bool same = !first && n.width == before_w && n.height == before_h;
        // Tiled, snapped, maximized: the Mac window has to follow.
        const bool hosts = !same && !near(n.width, n.height, own_w, own_h);
        engine_.sized(w, c.width, c.height, hosts ? Engine::Sized::Host : Engine::Sized::Own);
    }
    draw(n, true);
    if (was_resizing && !s.resizing) {
        if (grab_ == &n) end_grab();
        else engine_.drag_ended(w);
    }
    if (first) engine_.shown(w);
}

void WaylandBackend::set_popup_place(WlWindow& n, int width, int height) {
    Window& w = *n.window;
    const Window* p = engine_.find(w.attached_to);
    if (!p || !p->native) return;
    const WlWindow& on = *native(*p);
    n.width = std::max(1, width);
    n.height = std::max(1, height);
    // Where the desktop really put it (it may have slid it back onto the monitor).
    w.x = p->x + on.pixels(n.popup_x);
    w.y = p->y + on.pixels(n.popup_y - bar_height(on));
    const PixelRect c = client_of(n);
    engine_.sized(w, c.width, c.height, Engine::Sized::Own);
}

void WaylandBackend::configure_popup(WlWindow& n) {
    n.configured = true;
    set_popup_place(n, n.next.width, n.next.height);
    draw(n, true);
}

void WaylandBackend::popup_dismissed(WlWindow& n) {
    Window& w = *n.window;
    const auto bounds = w.bounds;
    const uint64_t id = w.id;
    destroy(w);   // n is gone
    dismissed_[id] = bounds;   // stays closed until the runtime moves it or shows it anew
    w.attached_to = 0;
    engine_.publish(w);
}

void WaylandBackend::close_window(WlWindow& n) { engine_.close_requested(*n.window); }

void WaylandBackend::output_scale(wl_output* output, int scale) { output_scales_[output] = scale; }

void WaylandBackend::entered_output(WlWindow& n, wl_output* output) {
    // Older desktops say the scale no other way.
    if (n.fractional || wl_surface_get_version(n.root.get()) >= WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION) return;
    if (auto it = output_scales_.find(output); it != output_scales_.end()) scale_changed(n, it->second * 120);
}

// Physical size is points x UI scale on every monitor: another scale means other logical sizes.
void WaylandBackend::scale_changed(WlWindow& n, int scale120) {
    if (scale120 <= 0 || n.scale120 == scale120) return;
    n.scale120 = scale120;
    default_scale120_ = scale120;
    if (!n.configured) return;
    Window& w = *n.window;
    if (n.popup) {
        const PixelRect r = engine_.wanted_rect(w);
        set_popup_place(n, n.logical_up(r.width), n.logical_up(r.height));
        n.placed = {};   // the positioner's size changed with it
        sync(w);
    } else {
        const bool follows = engine_.follows_runtime(w);
        if (follows) own_size(n, n.width, n.height);
        const PixelRect c = client_of(n);
        const bool other = c.width != w.client_w || c.height != w.client_h;
        if (other) engine_.sized(w, c.width, c.height, follows || w.scaled ? Engine::Sized::Own : Engine::Sized::Host);
    }
    draw(n, true);
}

// ---------------------------------------------------------------- drawing

void WaylandBackend::buffer_released(WlBuffer& b) {
    FrameQueue* queue = b.queue;
    const uint64_t id = b.window_id;
    if (!queue->released(b.buffer)) return;   // b may be gone
    if (Window* w = engine_.find(id); w && w->native) draw(*native(*w), false);
}

// Attaches the queue's newest frame, if there is one that isn't shown.
bool WaylandBackend::attach(WlWindow& n, Layer& layer, FrameQueue& frames) {
    Rect damage;
    FrameBuffer* f = frames.take(damage);
    if (!f) return false;
    if (!f->native) {
        auto b = std::make_unique<WlBuffer>();
        wl_shm_pool* pool = wl_shm_create_pool(shm_, f->fd, static_cast<int32_t>(f->bytes));
        b->handle.reset(wl_shm_pool_create_buffer(pool, 0, f->buffer_w, f->buffer_h, f->stride, WL_SHM_FORMAT_ARGB8888));
        wl_shm_pool_destroy(pool);
        b->backend = this;
        b->queue = &frames;
        b->buffer = f;
        b->window_id = n.window->id;
        wl_buffer_add_listener(b->handle.get(), &kBuffer, b.get());
        f->native = std::move(b);
    }
    const bool whole = layer.frame_w != f->width || layer.frame_h != f->height;
    layer.frame_w = f->width;
    layer.frame_h = f->height;
    wl_surface* s = layer.surface.get();
    wl_surface_attach(s, static_cast<WlBuffer*>(f->native.get())->handle.get(), 0, 0);
    if (whole || damage.empty()) damage = {0, 0, f->buffer_w, f->buffer_h};
    if (wl_surface_get_version(s) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION)
        wl_surface_damage_buffer(s, damage.x0, damage.y0, damage.width(), damage.height());
    else
        wl_surface_damage(s, 0, 0, INT32_MAX, INT32_MAX);
    return true;
}

bool WaylandBackend::place(WlWindow&, Layer& layer, int x, int y, int w, int h, double src_w, double src_h) {
    bool changed = false;
    if (layer.x != x || layer.y != y) {
        wl_subsurface_set_position(layer.sub.get(), x, y);
        changed = true;
    }
    if (layer.src_w != src_w || layer.src_h != src_h) {
        wp_viewport_set_source(layer.viewport.get(), 0, 0, wl_fixed_from_double(src_w), wl_fixed_from_double(src_h));
        changed = true;
    }
    if (layer.w != w || layer.h != h) {
        wp_viewport_set_destination(layer.viewport.get(), w, h);
        changed = true;
    }
    layer.x = x; layer.y = y; layer.w = w; layer.h = h;
    layer.src_w = src_w; layer.src_h = src_h;
    return changed;
}

// Commits what changed: the frame, its place, the root. A subsurface's state waits for its
// parent's commit, so all of it appears at once.
void WaylandBackend::draw(WlWindow& n, bool force) {
    if (!n.configured) return;
    Window& w = *n.window;
    const int bar = bar_height(n);
    bool changed = attach(n, n.content, *w.frames);
    if (n.content.frame_w) {
        w.surface_w = n.content.frame_w;
        w.surface_h = n.content.frame_h;
        const auto v = engine_.view(w);
        const int fw = n.content.frame_w, fh = n.content.frame_h;
        int dw = 0, dh = 0, x = 0, y = 0;
        double sw = fw, sh = fh;
        if (std::fabs(v.width - fw) < 0.75f && std::fabs(v.height - fh) < 0.75f) {
            // Pixel for pixel: whole logical pixels, and as many buffer pixels as those cover.
            dw = n.logical_up(fw);
            dh = n.logical_up(fh);
            sw = std::clamp(n.pixels(dw), 1, fw + FrameBuffer::kPad);
            sh = std::clamp(n.pixels(dh), 1, fh + FrameBuffer::kPad);
        } else {
            dw = std::max(1, n.logical(v.width));
            dh = std::max(1, n.logical(v.height));
        }
        x = w.anchor_right ? n.width - dw : n.logical(v.x);
        y = w.anchor_bottom ? n.height - bar - dh : n.logical(v.y);
        changed |= place(n, n.content, std::max(0, x), std::max(0, y) + bar, dw, dh, sw, sh);
    }
    if (changed) wl_surface_commit(n.content.surface.get());
    if (n.toplevel && (w.own_frame || n.bar.surface)) draw_bar(n);

    const bool black = w.fullscreen || w.scaled;
    if (!n.background || n.black != black || n.root_w != n.width || n.root_h != n.height) {
        wl_surface_attach(n.root.get(), black ? black_.get() : clear_.get(), 0, 0);
        wl_surface_damage(n.root.get(), 0, 0, INT32_MAX, INT32_MAX);
        wp_viewport_set_destination(n.viewport.get(), n.width, n.height);
        xdg_surface_set_window_geometry(n.xdg.get(), 0, 0, n.width, n.height);
        n.background = true;
        n.black = black;
        n.root_w = n.width;
        n.root_h = n.height;
        changed = true;
    }
    if (changed || force) wl_surface_commit(n.root.get());
}

void WaylandBackend::present(Window& w) {
    if (WlWindow* n = native(w)) draw(*n, false);
}

void WaylandBackend::redraw(Window& w) {
    if (WlWindow* n = native(w)) draw(*n, false);
}

// A plain title bar for the desktop-mode window where the desktop has none to give (GNOME):
// close, maximize and minimize on the right, the rest drags. No text: that is in the task switcher.
void WaylandBackend::draw_bar(WlWindow& n) {
    if (!bar_height(n)) {
        if (n.bar.surface) {   // fullscreen
            surfaces_.erase(n.bar.surface.get());
            if (pointer_on_.window == &n && pointer_on_.bar) pointer_on_ = {};
            n.bar.sub.reset(); n.bar.viewport.reset(); n.bar.surface.reset();
            n.bar = {};
            n.bar_frames.recall();
            n.bar_drawn.clear();
        }
        return;
    }
    if (!n.bar.surface) {
        make_layer(n, n.bar, true);
        surfaces_[n.bar.surface.get()] = {&n, true};
    }
    const int width = n.pixels(n.width), height = n.pixels(kBarHeight);
    const std::string key = std::to_string(width) + "x" + std::to_string(height) + (n.maximized ? "m" : "");
    if (key != n.bar_drawn) {
        n.bar_drawn = key;
        std::vector<uint32_t> px(static_cast<size_t>(width) * height, 0xff2b2b2b);
        auto dot = [&](double x, double y) {
            const int t = std::max(1, static_cast<int>(std::lround(n.scale())));
            for (int j = 0; j < t; ++j)
                for (int i = 0; i < t; ++i) {
                    const int xx = static_cast<int>(x) + i, yy = static_cast<int>(y) + j;
                    if (xx >= 0 && yy >= 0 && xx < width && yy < height) px[static_cast<size_t>(yy) * width + xx] = 0xffe6e6e6;
                }
        };
        const double s = n.scale(), r = 5 * s, cy = height / 2.0;
        auto centre = [&](int nth) { return width - (nth + 0.5) * kBarButton * s; };
        for (double i = -r; i <= r; i += 0.5) {
            dot(centre(0) + i, cy + i);
            dot(centre(0) + i, cy - i);
            for (double e : {-r, r}) { dot(centre(1) + i, cy + e); dot(centre(1) + e, cy + i); }
            dot(centre(2) + i, cy + r);
        }
        n.bar_frames.push(width, height, static_cast<size_t>(width) * 4, reinterpret_cast<const uint8_t*>(px.data()), nullptr);
    }
    bool changed = attach(n, n.bar, n.bar_frames);
    if (n.bar.frame_w)
        changed |= place(n, n.bar, 0, 0, n.width, kBarHeight, std::min(n.pixels(n.width), n.bar.frame_w + FrameBuffer::kPad),
                         std::min(n.pixels(kBarHeight), n.bar.frame_h + FrameBuffer::kPad));
    if (changed) {
        wl_surface_commit(n.bar.surface.get());
        wl_surface_commit(n.root.get());
    }
}

// ---------------------------------------------------------------- what the engine asks

void WaylandBackend::set_title(Window& w) {
    WlWindow* n = native(w);
    if (!n || !n->toplevel) return;
    std::string title = w.title.empty() ? "macOS Application (WSM)" : w.title;
    // One request holds 4 KB at most, and a title that long says nothing anyway.
    if (title.size() > 1024) {
        size_t end = 1024;
        while (end > 0 && (static_cast<unsigned char>(title[end]) & 0xC0) == 0x80) --end;   // not inside a letter
        title.resize(end);
    }
    xdg_toplevel_set_title(n->toplevel.get(), title.c_str());
}

void WaylandBackend::set_identity(Window& w) {
    WlWindow* n = native(w);
    if (!n || !n->toplevel) return;
    const std::string id = w.app_id.empty() ? std::string("wsm") : w.app_id.substr(0, 1024);
    xdg_toplevel_set_app_id(n->toplevel.get(), id.c_str());
    apply_icon(w);
}

void WaylandBackend::apply_icon(Window& w) {
    if (!icons_ || w.icons.empty()) return;
    xdg_toplevel_icon_v1* icon = xdg_toplevel_icon_manager_v1_create_icon(icons_);
    std::vector<Wl<wl_buffer>> buffers;   // alive until the icon is destroyed
    for (const auto& image : w.icons) {
        const size_t bytes = image.argb.size() * 4;
        void* data = nullptr;
        const int fd = create_memfd(bytes, data);
        if (fd < 0) continue;
        auto* out = static_cast<uint32_t*>(data);
        for (size_t i = 0; i < image.argb.size(); ++i) {
            const uint32_t p = image.argb[i], a = p >> 24;
            auto mul = [&](int shift) { return (((p >> shift) & 0xff) * a + 127) / 255 << shift; };
            out[i] = (a << 24) | mul(16) | mul(8) | mul(0);
        }
        munmap(data, bytes);
        wl_shm_pool* pool = wl_shm_create_pool(shm_, fd, static_cast<int32_t>(bytes));
        buffers.emplace_back(wl_shm_pool_create_buffer(pool, 0, image.size, image.size, image.size * 4, WL_SHM_FORMAT_ARGB8888));
        wl_shm_pool_destroy(pool);
        close(fd);
        xdg_toplevel_icon_v1_add_buffer(icon, buffers.back().get(), 1);
    }
    if (!buffers.empty()) xdg_toplevel_icon_manager_v1_set_icon(icons_, native(w)->toplevel.get(), icon);
    xdg_toplevel_icon_v1_destroy(icon);
}

void WaylandBackend::set_fullscreen(Window& w, bool on) {
    WlWindow* n = native(w);
    if (!n) { w.wants_fullscreen = on; return; }
    if (!n->toplevel) return;
    if (on) xdg_toplevel_set_fullscreen(n->toplevel.get(), nullptr);   // on the monitor it is on
    else xdg_toplevel_unset_fullscreen(n->toplevel.get());
}

void WaylandBackend::minimize(Window& w) {
    if (WlWindow* n = native(w); n && n->toplevel) xdg_toplevel_set_minimized(n->toplevel.get());
}

void WaylandBackend::begin_move(Window& w) {
    WlWindow* n = native(w);
    w.in_move = false;   // the place is the desktop's alone here, so there is nothing to hold off
    if (n && n->toplevel && seat_) xdg_toplevel_move(n->toplevel.get(), seat_, press_serial_);
}

void WaylandBackend::begin_resize(Window& w, int h) {
    WlWindow* n = native(w);
    if (!n || !n->toplevel || !seat_) { engine_.drag_ended(w); return; }
    uint32_t e = XDG_TOPLEVEL_RESIZE_EDGE_NONE;
    if (h == hit::Top || h == hit::TopLeft || h == hit::TopRight) e |= XDG_TOPLEVEL_RESIZE_EDGE_TOP;
    if (h == hit::Bottom || h == hit::BottomLeft || h == hit::BottomRight) e |= XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
    if (h == hit::Left || h == hit::TopLeft || h == hit::BottomLeft) e |= XDG_TOPLEVEL_RESIZE_EDGE_LEFT;
    if (h == hit::Right || h == hit::TopRight || h == hit::BottomRight) e |= XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    xdg_toplevel_resize(n->toplevel.get(), seat_, press_serial_, e);
    grab_ = n;
    grab_ms_ = now_ms();
    // The pointer is the desktop's until the button is up; the next pointer event here means
    // that is over. Not the ones already on their way when it got the request, though.
    grab_settled_ = false;
    static const wl_callback_listener settled = {[](void* d, wl_callback*, uint32_t) { of(d).grab_settled_ = true; }};
    grab_sync_.reset(wl_display_sync(display_));
    wl_callback_add_listener(grab_sync_.get(), &settled, this);
}

void WaylandBackend::end_grab() {
    WlWindow* n = grab_;
    grab_ = nullptr;
    grab_sync_.reset();
    if (n) engine_.drag_ended(*n->window);
}

void WaylandBackend::restack(const std::vector<Window*>& windows, bool activate) {
    // Wayland has no request for the stacking; the window macOS has in front can be activated,
    // which every desktop answers by raising it. Never without the focus being ours to give.
    WlWindow* n = native(*windows.back());
    if (!activate || !activation_ || !seat_ || !keyboard_on_ || !n || !n->toplevel) return;
    static const xdg_activation_token_v1_listener done = {
        [](void* d, xdg_activation_token_v1*, const char* text) {
            auto* raise = static_cast<Raise*>(d);
            auto& b = *raise->backend;
            if (Window* w = b.engine_.find(raise->window_id); w && w->native)
                xdg_activation_v1_activate(b.activation_, text, native(*w)->root.get());
            xdg_activation_token_v1_destroy(raise->token);
            std::erase_if(b.raises_, [&](const auto& r) { return r.get() == raise; });
        },
    };
    xdg_activation_token_v1* token = xdg_activation_v1_get_activation_token(activation_);
    raises_.push_back(std::make_unique<Raise>(this, windows.back()->id, token));
    xdg_activation_token_v1_add_listener(token, &done, raises_.back().get());
    xdg_activation_token_v1_set_serial(token, input_serial_, seat_);
    xdg_activation_token_v1_set_surface(token, keyboard_on_->root.get());
    if (!windows.back()->app_id.empty()) xdg_activation_token_v1_set_app_id(token, windows.back()->app_id.c_str());
    xdg_activation_token_v1_commit(token);
}

// ---------------------------------------------------------------- pointer

void WaylandBackend::seat_capabilities(uint32_t caps) {
    const bool pointer = (caps & WL_SEAT_CAPABILITY_POINTER) != 0, keyboard = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    if (pointer && !pointer_) {
        pointer_ = wl_seat_get_pointer(seat_);
        wl_pointer_add_listener(pointer_, &kPointer, this);
        if (shapes_) shape_device_ = wp_cursor_shape_manager_v1_get_pointer(shapes_, pointer_);
        if (gestures_) {
            static constexpr zwp_pointer_gesture_pinch_v1_listener kPinch = {
                [](void* d, zwp_pointer_gesture_pinch_v1*, uint32_t, uint32_t, wl_surface*, uint32_t) { of(d).engine_.pinched(0); },
                [](void* d, zwp_pointer_gesture_pinch_v1*, uint32_t, wl_fixed_t, wl_fixed_t, wl_fixed_t scale, wl_fixed_t) {
                    of(d).engine_.pinched(wl_fixed_to_double(scale));
                },
                [](void*, zwp_pointer_gesture_pinch_v1*, uint32_t, uint32_t, int32_t) {}};
            pinch_ = zwp_pointer_gestures_v1_get_pinch_gesture(gestures_, pointer_);
            zwp_pointer_gesture_pinch_v1_add_listener(pinch_, &kPinch, this);
        }
    } else if (!pointer && pointer_) {
        pointer_leave();
        if (pinch_) { zwp_pointer_gesture_pinch_v1_destroy(pinch_); pinch_ = nullptr; }
        if (shape_device_) { wp_cursor_shape_device_v1_destroy(shape_device_); shape_device_ = nullptr; }
        if (seat_version_ >= WL_POINTER_RELEASE_SINCE_VERSION) wl_pointer_release(pointer_);
        else wl_pointer_destroy(pointer_);
        pointer_ = nullptr;
    }
    if (keyboard && !keyboard_) {
        keyboard_ = wl_seat_get_keyboard(seat_);
        wl_keyboard_add_listener(keyboard_, &kKeyboard, this);
    } else if (!keyboard && keyboard_) {
        key_leave();
        if (seat_version_ >= WL_KEYBOARD_RELEASE_SINCE_VERSION) wl_keyboard_release(keyboard_);
        else wl_keyboard_destroy(keyboard_);
        keyboard_ = nullptr;
    }
    if (caps && data_manager_ && !data_device_) {
        data_device_ = wl_data_device_manager_get_data_device(data_manager_, seat_);
        wl_data_device_add_listener(data_device_, &kDataDevice, this);
    }
}

WaylandBackend::SurfaceRef WaylandBackend::ref(wl_surface* surface) const {
    auto it = surfaces_.find(surface);   // null for a surface that is gone
    return it == surfaces_.end() ? SurfaceRef{} : it->second;
}

void WaylandBackend::pointer_enter(uint32_t serial, wl_surface* surface, double x, double y) {
    enter_serial_ = input_serial_ = serial;
    pointer_on_ = ref(surface);
    if (grab_ && grab_settled_) end_grab();
    cursor_ = Cursor::Arrow;
    apply_cursor();
    motion_to(x, y);
}

void WaylandBackend::pointer_leave() {
    WlWindow* n = pointer_on_.window;
    pointer_on_ = {};
    if (n) engine_.pointer_left(*n->window);
}

void WaylandBackend::pointer_motion(double x, double y) {
    if (grab_ && grab_settled_) end_grab();
    motion_to(x, y);
}

void WaylandBackend::motion_to(double x, double y) {
    pointer_x_ = x;
    pointer_y_ = y;
    WlWindow* n = pointer_on_.window;
    if (!n) return;
    if (pointer_on_.bar) { set_cursor(*n->window, Cursor::Arrow); return; }
    if (grab_ == n) return;
    engine_.pointer_moved(*n->window, static_cast<int>(std::floor(x * n->scale())),
                          static_cast<int>(std::floor((y - bar_height(*n)) * n->scale())));
}

void WaylandBackend::pointer_button(uint32_t serial, uint32_t button, bool pressed) {
    input_serial_ = serial;
    if (pressed) press_serial_ = serial;
    if (grab_ && grab_settled_) end_grab();
    WlWindow* n = pointer_on_.window;
    if (!n) return;
    if (pointer_on_.bar) { bar_button(*n, button, pressed); return; }
    int b = -1;
    switch (button) {
        case BTN_LEFT:    b = 0; break;
        case BTN_RIGHT:   b = 1; break;
        case BTN_MIDDLE:  b = 2; break;
        case BTN_SIDE:
        case BTN_BACK:    b = 3; break;
        case BTN_EXTRA:
        case BTN_FORWARD: b = 4; break;
        default: return;
    }
    engine_.pointer_button(*n->window, b, pressed, static_cast<int>(std::floor(pointer_x_ * n->scale())),
                           static_cast<int>(std::floor((pointer_y_ - bar_height(*n)) * n->scale())));
}

void WaylandBackend::bar_button(WlWindow& n, uint32_t button, bool pressed) {
    if (!pressed || !seat_) return;
    if (button == BTN_RIGHT) {
        xdg_toplevel_show_window_menu(n.toplevel.get(), seat_, press_serial_, static_cast<int>(pointer_x_), static_cast<int>(pointer_y_));
        return;
    }
    if (button != BTN_LEFT) return;
    auto toggle_maximized = [&] {
        if (n.maximized) xdg_toplevel_unset_maximized(n.toplevel.get());
        else xdg_toplevel_set_maximized(n.toplevel.get());
    };
    const int nth = static_cast<int>((n.width - pointer_x_) / kBarButton);
    if (nth == 0) { engine_.close_requested(*n.window); return; }
    if (nth == 1) { toggle_maximized(); return; }
    if (nth == 2) { minimize(*n.window); return; }
    const int64_t now = now_ms();
    const bool twice = now - bar_click_ms_ < 500;
    bar_click_ms_ = twice ? 0 : now;
    if (twice) toggle_maximized();
    else xdg_toplevel_move(n.toplevel.get(), seat_, press_serial_);
}

// All scrolling of one moment. Up and right are positive for the runtime, as on Windows; Wayland
// counts down as positive.
void WaylandBackend::pointer_frame() {
    float notches[2] = {0, 0};
    for (int i = 0; i < 2; ++i) {
        Axis& a = axis_[i];
        if (!a.any) continue;
        const double v = a.value120 ? a.value120 / 120.0 : a.discrete ? a.discrete : a.distance / kAxisPerNotch;
        notches[i] = static_cast<float>(i == 0 ? -v : v);
        a = {};
    }
    WlWindow* n = pointer_on_.window;
    if (!n || pointer_on_.bar || (notches[0] == 0.0f && notches[1] == 0.0f)) return;
    engine_.scrolled(*n->window, static_cast<int>(std::floor(pointer_x_ * n->scale())),
                     static_cast<int>(std::floor((pointer_y_ - bar_height(*n)) * n->scale())), notches[1], notches[0]);
}

void WaylandBackend::set_cursor(Window&, Cursor cursor) {
    if (cursor == cursor_ && cursor_serial_ == enter_serial_) return;
    cursor_ = cursor;
    apply_cursor();
}

void WaylandBackend::apply_cursor() {
    cursor_serial_ = enter_serial_;
    if (!pointer_) return;
    if (shape_device_) {
        uint32_t shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
        if (cursor_ == Cursor::SizeWE) shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE;
        else if (cursor_ == Cursor::SizeNS) shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE;
        else if (cursor_ == Cursor::SizeNWSE) shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE;
        else if (cursor_ == Cursor::SizeNESW) shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE;
        wp_cursor_shape_device_v1_set_shape(shape_device_, enter_serial_, shape);
        return;
    }
    // Without cursor-shape the picture comes from the user's cursor theme.
    const int scale = pointer_on_.window ? std::max(1, static_cast<int>(std::ceil(pointer_on_.window->scale()))) : 1;
    if (!theme_ || theme_scale_ != scale) {
        if (theme_) wl_cursor_theme_destroy(theme_);
        const std::string name = platform::env("XCURSOR_THEME");
        const int size = std::atoi(platform::env("XCURSOR_SIZE").c_str());
        theme_ = wl_cursor_theme_load(name.empty() ? nullptr : name.c_str(), (size > 0 && size <= 256 ? size : 24) * scale, shm_);
        theme_scale_ = scale;
    }
    if (!theme_) return;
    std::vector<const char*> names;
    switch (cursor_) {
        case Cursor::SizeWE:   names = {"ew-resize", "sb_h_double_arrow", "size_hor"}; break;
        case Cursor::SizeNS:   names = {"ns-resize", "sb_v_double_arrow", "size_ver"}; break;
        case Cursor::SizeNWSE: names = {"nwse-resize", "bottom_right_corner", "size_fdiag"}; break;
        case Cursor::SizeNESW: names = {"nesw-resize", "bottom_left_corner", "size_bdiag"}; break;
        case Cursor::Arrow:    break;
    }
    names.insert(names.end(), {"default", "left_ptr"});
    wl_cursor* picture = nullptr;
    for (const char* name : names) if ((picture = wl_cursor_theme_get_cursor(theme_, name))) break;
    if (!picture || picture->image_count == 0) return;
    wl_cursor_image* image = picture->images[0];
    if (!cursor_surface_) cursor_surface_ = wl_compositor_create_surface(compositor_);
    // A buffer scale only takes sizes it divides.
    const int buffer_scale = image->width % scale == 0 && image->height % scale == 0 ? scale : 1;
    if (wl_surface_get_version(cursor_surface_) >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION)
        wl_surface_set_buffer_scale(cursor_surface_, buffer_scale);
    wl_surface_attach(cursor_surface_, wl_cursor_image_get_buffer(image), 0, 0);
    wl_surface_damage(cursor_surface_, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(cursor_surface_);
    wl_pointer_set_cursor(pointer_, enter_serial_, cursor_surface_, static_cast<int>(image->hotspot_x) / buffer_scale,
                          static_cast<int>(image->hotspot_y) / buffer_scale);
}

// ---------------------------------------------------------------- keyboard
//
// No text-input-v3 here, on purpose: it is what switches the desktop's input method on for a
// window. Its text would have nowhere to go (macOS gets keys, not text), and while composing it
// keeps the keys to itself, so nothing could be typed. Left out, every key arrives as it is and
// macOS's own input method does the composing, as on Windows (ImmAssociateContext(hwnd, nullptr)).

void WaylandBackend::key_enter(wl_surface* surface, const std::vector<uint32_t>& keys) {
    keyboard_on_ = ref(surface).window;
    repeat_key_ = 0;
    if (!keyboard_on_) return;
    std::map<uint32_t, uint32_t> held;
    for (uint32_t k : keys) if (const uint32_t code = keys_.vk(k)) held[k] = code;
    engine_.focus_in(*keyboard_on_->window, std::move(held));
    // Desktops close popups when the focus goes to another window; the runtime still has them open.
    // With one of the app's windows in front again they are back.
    std::vector<Window*> again;
    for (const auto& [id, bounds] : dismissed_)
        if (Window* m = engine_.find(id); m && engine_.menu_parent(*m) == keyboard_on_->window) again.push_back(m);
    for (Window* m : again) {
        dismissed_.erase(m->id);
        sync(*m);
    }
}

void WaylandBackend::key_leave() {
    WlWindow* n = keyboard_on_;
    keyboard_on_ = nullptr;
    repeat_key_ = 0;
    if (n) engine_.focus_out(*n->window);
}

void WaylandBackend::key(uint32_t serial, uint32_t code, bool pressed) {
    input_serial_ = serial;
    if (!keyboard_on_) return;
    if (pressed && keys_.repeats(code)) {
        repeat_key_ = code;
        next_repeat_ms_ = now_ms() + std::max(1, repeat_delay_);
    } else if (!pressed && repeat_key_ == code) {
        repeat_key_ = 0;
    }
    engine_.key(code, keys_.vk(code), pressed, false);
}

// ---------------------------------------------------------------- dropped files

void WaylandBackend::drag_enter(uint32_t serial, wl_surface* surface, wl_data_offer* offer) {
    drag_on_ = ref(surface).window;
    drag_offer_ = offer;
    if (!offer) return;
    const bool files = drag_on_ && offers_[offer];
    wl_data_offer_accept(offer, serial, files ? kUriList : nullptr);
    if (wl_data_offer_get_version(offer) >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION)
        wl_data_offer_set_actions(offer, files ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE,
                                  files ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
}

void WaylandBackend::drag_leave() {
    if (drag_offer_) {
        offers_.erase(drag_offer_);
        wl_data_offer_destroy(drag_offer_);
    }
    drag_offer_ = nullptr;
    drag_on_ = nullptr;
}

void WaylandBackend::drag_drop() {
    if (!drag_offer_ || !drag_on_ || !offers_[drag_offer_]) { drag_leave(); return; }
    int ends[2];
    if (pipe2(ends, O_CLOEXEC | O_NONBLOCK) != 0) { drag_leave(); return; }
    wl_data_offer_receive(drag_offer_, kUriList, ends[1]);
    close(ends[1]);
    auto drop = std::make_unique<Drop>();
    drop->window_id = drag_on_->window->id;
    drop->fd = ends[0];
    drop->offer.reset(drag_offer_);
    offers_.erase(drag_offer_);
    drops_.push_back(std::move(drop));
    drag_offer_ = nullptr;
    drag_on_ = nullptr;
}

} // namespace

std::unique_ptr<Backend> make_wayland_backend(Engine& engine) { return std::make_unique<WaylandBackend>(engine); }

} // namespace wsm::compositor::host
