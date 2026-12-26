// The X11 desktop: the fallback where there is no Wayland compositor (or one that lacks what WSM
// needs, through XWayland). Windows are placed on the real desktop here. XCB rather than Xlib: a
// lost server is a return value, where Xlib ends the process.
//
// The essentials only: windows, frames, menus, keyboard, mouse, wheel, moving, sizing, fullscreen.
// Not here: dropped files (Xdnd), window icons, resize cursors, scrolling finer than a wheel notch.
#include "engine.hpp"
#include "keyboard.hpp"
#include "wsm/platform/keys.hpp"
#include "wsm/platform/system.hpp"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <xcb/randr.h>
#include <xcb/render.h>
#include <xcb/shm.h>
#include <xcb/xcb.h>
#define explicit explicit_   // a field name in this C header
#include <xcb/xkb.h>
#undef explicit
#include <xkbcommon/xkbcommon-x11.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>

namespace wsm::compositor::host {

namespace {

constexpr int64_t kGrabCheckMs = 60;

struct Free { void operator()(void* p) const { std::free(p); } };
template<typename T> using Reply = std::unique_ptr<T, Free>;

enum AtomId {
    UTF8_STRING, WM_PROTOCOLS, WM_DELETE_WINDOW, WM_CHANGE_STATE, NET_SUPPORTED, NET_SUPPORTING_WM_CHECK, NET_WM_NAME,
    NET_WM_PID, NET_WM_STATE, NET_WM_STATE_FULLSCREEN, NET_WM_STATE_MAXIMIZED_VERT, NET_WM_STATE_MAXIMIZED_HORZ,
    NET_WM_STATE_HIDDEN, NET_WM_WINDOW_TYPE, NET_WM_WINDOW_TYPE_NORMAL, NET_WM_WINDOW_TYPE_DIALOG,
    NET_WM_WINDOW_TYPE_POPUP_MENU, NET_WM_MOVERESIZE, NET_ACTIVE_WINDOW, NET_RESTACK_WINDOW, MOTIF_WM_HINTS, ATOM_COUNT
};
constexpr const char* kAtomNames[ATOM_COUNT] = {
    "UTF8_STRING", "WM_PROTOCOLS", "WM_DELETE_WINDOW", "WM_CHANGE_STATE", "_NET_SUPPORTED", "_NET_SUPPORTING_WM_CHECK",
    "_NET_WM_NAME", "_NET_WM_PID", "_NET_WM_STATE", "_NET_WM_STATE_FULLSCREEN", "_NET_WM_STATE_MAXIMIZED_VERT",
    "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_HIDDEN", "_NET_WM_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_NORMAL",
    "_NET_WM_WINDOW_TYPE_DIALOG", "_NET_WM_WINDOW_TYPE_POPUP_MENU", "_NET_WM_MOVERESIZE", "_NET_ACTIVE_WINDOW",
    "_NET_RESTACK_WINDOW", "_MOTIF_WM_HINTS",
};

bool same(const PixelRect& a, const PixelRect& b) { return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height; }

struct ShmBuffer final : NativeBuffer {
    ~ShmBuffer() override { if (seg) xcb_shm_detach(connection, seg); }
    xcb_connection_t* connection = nullptr;
    xcb_shm_seg_t seg = 0;
};

struct XWindow final : NativeWindow {
    xcb_window_t id = 0;
    xcb_render_picture_t picture = 0;
    xcb_pixmap_t pixmap = 0;                  // the frame, on the server's side
    xcb_render_picture_t frame = 0;
    int frame_w = 0, frame_h = 0;
    PixelRect asked;                          // the last geometry requested
    PixelRect actual;                         // as the server has it
    PixelRect before_fullscreen;
    bool dirty = false;                       // its place or state may have changed
    bool own_fullscreen = false;              // without a window manager the state is ours
};

class X11Backend final : public Backend {
public:
    explicit X11Backend(Engine& engine) : engine_(engine) {}
    ~X11Backend() override { if (c_) xcb_disconnect(c_); }

    bool connect(std::string& err) override;
    std::string describe() const override { return has_shm_ ? "X11, shared memory" : "X11"; }
    bool before_poll(std::vector<pollfd>& fds, int& timeout_ms) override;
    bool after_poll(const std::vector<pollfd>& fds) override;
    void sync(Window& w) override;
    void destroy(Window& w) override;
    void present(Window& w) override;
    void redraw(Window& w) override { paint(w, {}); }
    void set_title(Window& w) override;
    void set_identity(Window& w) override;
    void set_fullscreen(Window& w, bool on) override;
    void minimize(Window& w) override;
    void begin_move(Window& w) override { grab(w, 8); }
    void begin_resize(Window& w, int hit) override;
    void set_cursor(Window&, Cursor) override {}
    void restack(const std::vector<Window*>& windows, bool activate) override;

private:
    static XWindow* native(const Window& w) { return static_cast<XWindow*>(w.native.get()); }
    Window* of(xcb_window_t id) {
        auto it = by_id_.find(id);
        return it == by_id_.end() ? nullptr : engine_.find(it->second);
    }
    bool load_keymap();
    void open(Window& w);
    void configure(XWindow& n, const PixelRect& r);
    void raise(const XWindow& n);
    void refresh(Window& w);
    PixelRect monitor_at(const PixelRect& r);
    void paint(Window& w, Rect damage);
    void handle(const xcb_generic_event_t* e);
    void handle_button(const xcb_button_press_event_t* e, bool pressed);
    void focus_in(Window& w);
    void grab(Window& w, uint32_t direction);
    void end_grab();
    bool window_manager();
    std::vector<uint32_t> property(xcb_window_t window, AtomId name, xcb_atom_t type);
    void set(xcb_window_t window, xcb_atom_t name, xcb_atom_t type, const std::vector<uint32_t>& values) {
        xcb_change_property(c_, XCB_PROP_MODE_REPLACE, window, name, type, 32, static_cast<uint32_t>(values.size()), values.data());
    }
    void set(xcb_window_t window, xcb_atom_t name, xcb_atom_t type, const std::string& text) {
        xcb_change_property(c_, XCB_PROP_MODE_REPLACE, window, name, type, 8, static_cast<uint32_t>(text.size()), text.data());
    }
    void tell_manager(xcb_window_t about, AtomId type, std::array<uint32_t, 5> data);

    Engine& engine_;
    KeyMapper keys_;
    xcb_connection_t* c_ = nullptr;
    xcb_screen_t* screen_ = nullptr;
    xcb_atom_t atoms_[ATOM_COUNT] = {};
    xcb_visualid_t visual_ = 0;
    uint8_t depth_ = 0;
    xcb_colormap_t colormap_ = 0;
    xcb_render_pictformat_t window_format_ = 0, frame_format_ = 0;
    xcb_gcontext_t gc_ = 0;                    // for 32-bit drawables
    bool has_shm_ = false;
    uint8_t shm_event_ = 0, xkb_event_ = 0;
    int32_t xkb_device_ = 0;
    xcb_timestamp_t time_ = 0;                 // of the last input
    std::map<xcb_window_t, uint64_t> by_id_;
    std::map<xcb_shm_seg_t, std::pair<uint64_t, FrameBuffer*>> segments_;   // the server reads these
    uint64_t grabbed_ = 0;                     // the window manager moves or sizes this one
    int64_t grab_check_ms_ = 0;
};

// ---------------------------------------------------------------- the connection

bool X11Backend::connect(std::string& err) {
    int number = 0;
    c_ = xcb_connect(nullptr, &number);
    if (xcb_connection_has_error(c_)) {
        err = "Could not connect to the X server (" + platform::env("DISPLAY") + ")";
        return false;
    }
    auto screens = xcb_setup_roots_iterator(xcb_get_setup(c_));
    for (; number > 0 && screens.rem > 1; --number) xcb_screen_next(&screens);
    screen_ = screens.data;
    xcb_intern_atom_cookie_t cookies[ATOM_COUNT];
    for (int i = 0; i < ATOM_COUNT; ++i)
        cookies[i] = xcb_intern_atom(c_, 0, static_cast<uint16_t>(std::strlen(kAtomNames[i])), kAtomNames[i]);
    for (int i = 0; i < ATOM_COUNT; ++i) {
        const Reply<xcb_intern_atom_reply_t> r(xcb_intern_atom_reply(c_, cookies[i], nullptr));
        if (r) atoms_[i] = r->atom;
    }

    // Alpha for macOS's rounded corners; the screen's own visual where there is none.
    visual_ = screen_->root_visual;
    depth_ = screen_->root_depth;
    for (auto d = xcb_screen_allowed_depths_iterator(screen_); d.rem; xcb_depth_next(&d))
        for (auto v = xcb_depth_visuals_iterator(d.data); d.data->depth == 32 && v.rem; xcb_visualtype_next(&v))
            if (v.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR && v.data->red_mask == 0xff0000) { visual_ = v.data->visual_id; depth_ = 32; }
    colormap_ = xcb_generate_id(c_);
    xcb_create_colormap(c_, XCB_COLORMAP_ALLOC_NONE, colormap_, screen_->root, visual_);

    if (const auto* render = xcb_get_extension_data(c_, &xcb_render_id); render && render->present) {
        xcb_discard_reply(c_, xcb_render_query_version(c_, 0, 11).sequence);
        const Reply<xcb_render_query_pict_formats_reply_t> r(
            xcb_render_query_pict_formats_reply(c_, xcb_render_query_pict_formats(c_), nullptr));
        if (r) {
            for (auto f = xcb_render_query_pict_formats_formats_iterator(r.get()); f.rem; xcb_render_pictforminfo_next(&f))
                if (f.data->depth == 32 && f.data->direct.alpha_mask == 0xff && f.data->direct.alpha_shift == 24 && f.data->direct.red_shift == 16)
                    frame_format_ = f.data->id;
            for (auto s = xcb_render_query_pict_formats_screens_iterator(r.get()); s.rem; xcb_render_pictscreen_next(&s))
                for (auto d = xcb_render_pictscreen_depths_iterator(s.data); d.rem; xcb_render_pictdepth_next(&d))
                    for (auto v = xcb_render_pictdepth_visuals_iterator(d.data); v.rem; xcb_render_pictvisual_next(&v))
                        if (v.data->visual == visual_) window_format_ = v.data->format;
        }
    }
    if (!frame_format_ || !window_format_) { err = "The X server has no usable RENDER extension"; return false; }

    if (const auto* shm = xcb_get_extension_data(c_, &xcb_shm_id); shm && shm->present) {
        const Reply<xcb_shm_query_version_reply_t> v(xcb_shm_query_version_reply(c_, xcb_shm_query_version(c_), nullptr));
        has_shm_ = v && (v->major_version > 1 || v->minor_version >= 2);   // 1.2: segments by descriptor
        shm_event_ = shm->first_event;
    }
    if (!xkb_x11_setup_xkb_extension(c_, XKB_X11_MIN_MAJOR_XKB_VERSION, XKB_X11_MIN_MINOR_XKB_VERSION,
                                     XKB_X11_SETUP_XKB_EXTENSION_NO_FLAGS, nullptr, nullptr, &xkb_event_, nullptr) ||
        !load_keymap()) {
        err = "The X server has no keyboard map (XKB)";
        return false;
    }
    const uint16_t events = XCB_XKB_EVENT_TYPE_NEW_KEYBOARD_NOTIFY | XCB_XKB_EVENT_TYPE_MAP_NOTIFY | XCB_XKB_EVENT_TYPE_STATE_NOTIFY;
    const uint16_t parts = XCB_XKB_MAP_PART_KEY_TYPES | XCB_XKB_MAP_PART_KEY_SYMS | XCB_XKB_MAP_PART_MODIFIER_MAP;
    const auto device = static_cast<uint16_t>(xkb_device_);
    xcb_xkb_select_events(c_, device, events, 0, events, parts, parts, nullptr);
    // Without this a held key looks like it is let go and pressed again many times a second.
    const uint32_t detectable = XCB_XKB_PER_CLIENT_FLAG_DETECTABLE_AUTO_REPEAT;
    xcb_discard_reply(c_, xcb_xkb_per_client_flags(c_, device, detectable, detectable, 0, 0, 0).sequence);

    const xcb_pixmap_t any = xcb_generate_id(c_);
    xcb_create_pixmap(c_, 32, any, screen_->root, 1, 1);
    gc_ = xcb_generate_id(c_);
    xcb_create_gc(c_, gc_, any, 0, nullptr);
    xcb_free_pixmap(c_, any);
    xcb_flush(c_);
    if (xcb_connection_has_error(c_)) { err = "The X server closed the connection"; return false; }
    return true;
}

bool X11Backend::load_keymap() {
    xkb_device_ = xkb_x11_get_core_keyboard_device_id(c_);
    if (xkb_device_ < 0) return false;
    xkb_keymap* map = xkb_x11_keymap_new_from_device(keys_.context(), c_, xkb_device_, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!map) return false;
    xkb_state* state = xkb_x11_state_new_from_device(map, c_, xkb_device_);
    if (!state) { xkb_keymap_unref(map); return false; }
    keys_.adopt(map, state);
    return true;
}

std::vector<uint32_t> X11Backend::property(xcb_window_t window, AtomId name, xcb_atom_t type) {
    const Reply<xcb_get_property_reply_t> r(
        xcb_get_property_reply(c_, xcb_get_property(c_, 0, window, atoms_[name], type, 0, 4096), nullptr));
    if (!r || r->format != 32) return {};
    const auto* v = static_cast<const uint32_t*>(xcb_get_property_value(r.get()));
    return std::vector<uint32_t>(v, v + r->value_len);
}

void X11Backend::tell_manager(xcb_window_t about, AtomId type, std::array<uint32_t, 5> data) {
    xcb_client_message_event_t e{};
    e.response_type = XCB_CLIENT_MESSAGE;
    e.format = 32;
    e.window = about;
    e.type = atoms_[type];
    std::copy(data.begin(), data.end(), e.data.data32);
    xcb_send_event(c_, 0, screen_->root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   reinterpret_cast<const char*>(&e));
}

// Asked when it matters: a window manager can be started or replaced at any time.
bool X11Backend::window_manager() {
    const auto check = property(screen_->root, NET_SUPPORTING_WM_CHECK, XCB_ATOM_WINDOW);
    if (check.empty()) return false;
    const auto self = property(check[0], NET_SUPPORTING_WM_CHECK, XCB_ATOM_WINDOW);
    return !self.empty() && self[0] == check[0];   // not one that died
}

bool X11Backend::before_poll(std::vector<pollfd>& fds, int& timeout_ms) {
    if (grabbed_) {
        const int64_t now = now_ms();
        if (now >= grab_check_ms_) {
            // The window manager doesn't say when it is done; the button says it.
            grab_check_ms_ = now + kGrabCheckMs;
            const Reply<xcb_query_pointer_reply_t> p(xcb_query_pointer_reply(c_, xcb_query_pointer(c_, screen_->root), nullptr));
            if (!p || !(p->mask & XCB_BUTTON_MASK_1)) end_grab();
        }
        if (grabbed_) timeout_ms = timeout_ms < 0 ? static_cast<int>(kGrabCheckMs) : std::min(timeout_ms, static_cast<int>(kGrabCheckMs));
    }
    for (auto& [id, w] : engine_.windows()) if (w->native && native(*w)->dirty) refresh(*w);
    xcb_flush(c_);
    // Events that came in during a flush or while waiting for a reply don't make the socket
    // readable again. What handling them asks for is flushed in the next round, at once.
    while (const Reply<xcb_generic_event_t> e{xcb_poll_for_queued_event(c_)}) {
        handle(e.get());
        timeout_ms = 0;
    }
    fds.push_back({xcb_get_file_descriptor(c_), POLLIN, 0});
    return true;
}

bool X11Backend::after_poll(const std::vector<pollfd>&) {
    while (const Reply<xcb_generic_event_t> e{xcb_poll_for_event(c_)}) handle(e.get());
    if (!xcb_connection_has_error(c_)) return true;
    std::cerr << "[compositor] X server connection lost\n";
    return false;
}

// ---------------------------------------------------------------- windows

void X11Backend::open(Window& w) {
    auto fresh = std::make_unique<XWindow>();
    XWindow& n = *fresh;
    const PixelRect r = engine_.wanted_rect(w);
    n.id = xcb_generate_id(c_);
    n.asked = n.actual = r;
    // Values in the order of their mask bits.
    const uint32_t values[] = {
        XCB_BACK_PIXMAP_NONE, 0, XCB_GRAVITY_NORTH_WEST, w.menu ? 1u : 0u,
        XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE | XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
            XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_LEAVE_WINDOW | XCB_EVENT_MASK_EXPOSURE |
            XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_FOCUS_CHANGE | XCB_EVENT_MASK_PROPERTY_CHANGE,
        colormap_};
    xcb_create_window(c_, depth_, n.id, screen_->root, static_cast<int16_t>(r.x), static_cast<int16_t>(r.y),
                      static_cast<uint16_t>(r.width), static_cast<uint16_t>(r.height), 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, visual_,
                      XCB_CW_BACK_PIXMAP | XCB_CW_BORDER_PIXEL | XCB_CW_BIT_GRAVITY | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP,
                      values);
    n.picture = xcb_generate_id(c_);
    xcb_render_create_picture(c_, n.picture, n.id, window_format_, 0, nullptr);
    w.native = std::move(fresh);
    by_id_[n.id] = w.id;
    set_title(w);
    set_identity(w);
    set(n.id, atoms_[WM_PROTOCOLS], XCB_ATOM_ATOM, std::vector<uint32_t>{atoms_[WM_DELETE_WINDOW]});
    set(n.id, atoms_[NET_WM_PID], XCB_ATOM_CARDINAL, std::vector<uint32_t>{static_cast<uint32_t>(getpid())});
    set(n.id, atoms_[NET_WM_WINDOW_TYPE], XCB_ATOM_ATOM,
        std::vector<uint32_t>{atoms_[w.menu ? NET_WM_WINDOW_TYPE_POPUP_MENU : w.modal ? NET_WM_WINDOW_TYPE_DIALOG : NET_WM_WINDOW_TYPE_NORMAL]});
    if (w.popup)   // the guest draws the frame: decorations = 0
        set(n.id, atoms_[MOTIF_WM_HINTS], atoms_[MOTIF_WM_HINTS], std::vector<uint32_t>{2, 0, 0, 0, 0});
    std::vector<uint32_t> size_hints(18, 0);
    size_hints[0] = 3;   // USPosition | USSize: the place counts, the window manager doesn't pick one
    set(n.id, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, size_hints);
    set(n.id, XCB_ATOM_WM_HINTS, XCB_ATOM_WM_HINTS, std::vector<uint32_t>{1, 1, 0, 0, 0, 0, 0, 0, 0});   // takes the keyboard
    const Window* parent = w.menu ? engine_.menu_parent(w) : w.modal ? engine_.find(w.parent_id) : nullptr;
    if (parent && parent->native) set(n.id, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, std::vector<uint32_t>{native(*parent)->id});
    const bool fullscreen = w.wants_fullscreen;
    w.wants_fullscreen = false;
    w.x = r.x;
    w.y = r.y;
    engine_.sized(w, r.width, r.height, Engine::Sized::Own);
    xcb_map_window(c_, n.id);
    if (w.menu) raise(n);
    present(w);
    engine_.shown(w);
    if (fullscreen) set_fullscreen(w, true);
}

void X11Backend::configure(XWindow& n, const PixelRect& r) {
    n.asked = r;
    const uint32_t v[] = {static_cast<uint32_t>(r.x), static_cast<uint32_t>(r.y), static_cast<uint32_t>(r.width), static_cast<uint32_t>(r.height)};
    xcb_configure_window(c_, n.id, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, v);
}

void X11Backend::raise(const XWindow& n) {
    const uint32_t above = XCB_STACK_MODE_ABOVE;
    xcb_configure_window(c_, n.id, XCB_CONFIG_WINDOW_STACK_MODE, &above);
}

void X11Backend::sync(Window& w) {
    XWindow* n = native(w);
    if (!n) {
        if (engine_.may_show(w)) open(w);
        return;
    }
    if (!w.visible) { destroy(w); return; }
    if (engine_.follows_runtime(w)) {
        const PixelRect r = engine_.wanted_rect(w);
        if (same(r, n->actual)) n->asked = r;
        // Asked once: a window manager that places windows its own way isn't argued with.
        if (!same(r, n->asked)) configure(*n, r);
    }
    paint(w, {});
}

void X11Backend::destroy(Window& w) {
    if (XWindow* n = native(w)) {
        if (grabbed_ == w.id) grabbed_ = 0;
        std::erase_if(segments_, [&](const auto& s) { return s.second.first == w.id; });
        if (n->frame) xcb_render_free_picture(c_, n->frame);
        if (n->pixmap) xcb_free_pixmap(c_, n->pixmap);
        xcb_render_free_picture(c_, n->picture);
        xcb_destroy_window(c_, n->id);
        by_id_.erase(n->id);
        if (w.focused) engine_.focus_out(w);
        w.native.reset();
        w.frames->recall();
    }
    w.client_w = w.client_h = w.surface_w = w.surface_h = 0;
    w.fullscreen = w.constrained = w.in_move = w.minimized = false;
    w.sizing_edge = w.grabbed_edge = 0;
}

// The window's state and place after the server or the window manager changed something.
void X11Backend::refresh(Window& w) {
    XWindow& n = *native(w);
    n.dirty = false;
    const Reply<xcb_get_geometry_reply_t> g(xcb_get_geometry_reply(c_, xcb_get_geometry(c_, n.id), nullptr));
    const Reply<xcb_translate_coordinates_reply_t> p(
        xcb_translate_coordinates_reply(c_, xcb_translate_coordinates(c_, n.id, screen_->root, 0, 0), nullptr));
    if (!g || !p) return;
    bool full = n.own_fullscreen, maximized = false, hidden = false;
    for (uint32_t a : property(n.id, NET_WM_STATE, XCB_ATOM_ATOM)) {
        full |= a == atoms_[NET_WM_STATE_FULLSCREEN];
        maximized |= a == atoms_[NET_WM_STATE_MAXIMIZED_HORZ] || a == atoms_[NET_WM_STATE_MAXIMIZED_VERT];
        hidden |= a == atoms_[NET_WM_STATE_HIDDEN];
    }
    const PixelRect now{p->dst_x, p->dst_y, g->width, g->height};
    const bool sized = now.width != w.client_w || now.height != w.client_h;
    const bool ours = now.width == n.asked.width && now.height == n.asked.height;
    const bool dragged = grabbed_ == w.id && w.grabbed_edge;
    n.actual = now;
    w.constrained = maximized;
    w.minimized = hidden;
    if (!dragged && !full && !w.fullscreen) {
        engine_.moved(w, now.x, now.y, now.x != n.asked.x || now.y != n.asked.y);
        if (sized) engine_.sized(w, now.width, now.height, ours ? Engine::Sized::Own : Engine::Sized::Host);
        if (sized && !ours) n.asked = now;
    } else {
        w.x = now.x;
        w.y = now.y;
        if (sized) engine_.sized(w, now.width, now.height, dragged ? Engine::Sized::Drag : Engine::Sized::Own);
        if (full != w.fullscreen) engine_.fullscreen_changed(w, full);
        n.asked = now;
    }
    engine_.publish(w);
    paint(w, {});
}

PixelRect X11Backend::monitor_at(const PixelRect& r) {
    const int cx = r.x + r.width / 2, cy = r.y + r.height / 2;
    const Reply<xcb_randr_get_monitors_reply_t> m(
        xcb_randr_get_monitors_reply(c_, xcb_randr_get_monitors(c_, screen_->root, 1), nullptr));
    if (m) for (auto i = xcb_randr_get_monitors_monitors_iterator(m.get()); i.rem; xcb_randr_monitor_info_next(&i))
        if (cx >= i.data->x && cy >= i.data->y && cx < i.data->x + i.data->width && cy < i.data->y + i.data->height)
            return {i.data->x, i.data->y, i.data->width, i.data->height};
    return {0, 0, screen_->width_in_pixels, screen_->height_in_pixels};
}

// ---------------------------------------------------------------- drawing

void X11Backend::present(Window& w) {
    XWindow* n = native(w);
    Rect damage;
    FrameBuffer* f = n ? w.frames->take(damage) : nullptr;
    if (!f) return;
    const bool resized = !n->pixmap || n->frame_w != f->width || n->frame_h != f->height;
    if (resized) {
        if (n->frame) xcb_render_free_picture(c_, n->frame);
        if (n->pixmap) xcb_free_pixmap(c_, n->pixmap);
        n->pixmap = xcb_generate_id(c_);
        n->frame = xcb_generate_id(c_);
        n->frame_w = f->width;
        n->frame_h = f->height;
        xcb_create_pixmap(c_, 32, n->pixmap, screen_->root, static_cast<uint16_t>(f->width), static_cast<uint16_t>(f->height));
        const uint32_t pad = XCB_RENDER_REPEAT_PAD;   // smooth scaling reads past the edge
        xcb_render_create_picture(c_, n->frame, n->pixmap, frame_format_, XCB_RENDER_CP_REPEAT, &pad);
    }
    if (resized || damage.empty()) damage = {0, 0, f->width, f->height};
    if (has_shm_ && !f->native) {
        const int fd = fcntl(f->fd, F_DUPFD_CLOEXEC, 0);   // xcb closes the one it sends
        const xcb_shm_seg_t seg = xcb_generate_id(c_);
        const bool attached = fd >= 0 &&
            !Reply<xcb_generic_error_t>(xcb_request_check(c_, xcb_shm_attach_fd_checked(c_, seg, fd, 0)));
        if (attached) {
            auto b = std::make_unique<ShmBuffer>();
            b->connection = c_;
            b->seg = seg;
            f->native = std::move(b);
        } else {
            has_shm_ = false;   // the server is on another machine
        }
    }
    const auto x0 = static_cast<uint16_t>(damage.x0), y0 = static_cast<uint16_t>(damage.y0), dw = static_cast<uint16_t>(damage.width());
    if (f->native) {
        const xcb_shm_seg_t seg = static_cast<ShmBuffer*>(f->native.get())->seg;
        segments_[seg] = {w.id, f};
        xcb_shm_put_image(c_, n->pixmap, gc_, static_cast<uint16_t>(f->buffer_w), static_cast<uint16_t>(f->buffer_h), x0, y0, dw,
                          static_cast<uint16_t>(damage.height()), static_cast<int16_t>(x0), static_cast<int16_t>(y0), 32,
                          XCB_IMAGE_FORMAT_Z_PIXMAP, 1, seg, 0);
    } else {
        // Through the socket, in strips that fit a request.
        const size_t row = static_cast<size_t>(dw) * 4;
        const int rows = static_cast<int>(std::clamp<size_t>((static_cast<size_t>(xcb_get_maximum_request_length(c_)) * 4 - 64) / row, 1, 32000));
        std::vector<uint8_t> strip;
        for (int y = damage.y0; y < damage.y1; y += rows) {
            const int h = std::min(rows, damage.y1 - y);
            strip.resize(row * static_cast<size_t>(h));
            for (int i = 0; i < h; ++i)
                std::memcpy(&strip[row * static_cast<size_t>(i)], f->data + static_cast<size_t>(y + i) * f->stride + x0 * 4u, row);
            xcb_put_image(c_, XCB_IMAGE_FORMAT_Z_PIXMAP, n->pixmap, gc_, dw, static_cast<uint16_t>(h), static_cast<int16_t>(x0),
                          static_cast<int16_t>(y), 0, 32, static_cast<uint32_t>(strip.size()), strip.data());
        }
    }
    w.surface_w = f->width;
    w.surface_h = f->height;
    paint(w, resized ? Rect{} : damage);
    if (!f->native && w.frames->released(f)) present(w);
}

// The frame's pixmap onto the window; an empty damage means all of it, and what lies around it.
void X11Backend::paint(Window& w, Rect damage) {
    const XWindow* n = native(w);
    if (!n || w.client_w <= 0) return;
    const auto v = engine_.view(w);
    const int x = static_cast<int>(std::lround(v.x)), y = static_cast<int>(std::lround(v.y));
    const int vw = n->frame ? static_cast<int>(std::lround(v.width)) : 0, vh = n->frame ? static_cast<int>(std::lround(v.height)) : 0;
    const bool one_to_one = vw == n->frame_w && vh == n->frame_h;
    if (vw > 0 && vh > 0) {
        // The transform goes from the window back to the frame, in 16.16 fixed point.
        auto ratio = [](int a, int b) { return static_cast<xcb_render_fixed_t>(std::lround(65536.0 * a / b)); };
        xcb_render_set_picture_transform(c_, n->frame, {ratio(n->frame_w, vw), 0, 0, 0, ratio(n->frame_h, vh), 0, 0, 0, 65536});
        const std::string filter = one_to_one ? "nearest" : "bilinear";
        xcb_render_set_picture_filter(c_, n->frame, static_cast<uint16_t>(filter.size()), filter.c_str(), 0, nullptr);
        const Rect r = one_to_one && !damage.empty() ? damage : Rect{0, 0, vw, vh};
        xcb_render_composite(c_, XCB_RENDER_PICT_OP_SRC, n->frame, 0, n->picture, static_cast<int16_t>(r.x0), static_cast<int16_t>(r.y0),
                             0, 0, static_cast<int16_t>(x + r.x0), static_cast<int16_t>(y + r.y0),
                             static_cast<uint16_t>(r.width()), static_cast<uint16_t>(r.height()));
    }
    if (!damage.empty()) return;
    std::vector<xcb_rectangle_t> rest;
    auto add = [&](int rx, int ry, int rw, int rh) {
        if (rw > 0 && rh > 0) rest.push_back({static_cast<int16_t>(rx), static_cast<int16_t>(ry), static_cast<uint16_t>(rw), static_cast<uint16_t>(rh)});
    };
    add(0, 0, w.client_w, y);
    add(0, y + vh, w.client_w, w.client_h - y - vh);
    add(0, y, x, vh);
    add(x + vw, y, w.client_w - x - vw, vh);
    if (!rest.empty())
        xcb_render_fill_rectangles(c_, XCB_RENDER_PICT_OP_SRC, n->picture, {0, 0, 0, static_cast<uint16_t>(w.fullscreen || w.scaled ? 0xffff : 0)},
                                   static_cast<uint32_t>(rest.size()), rest.data());
}

// ---------------------------------------------------------------- what the engine asks

void X11Backend::set_title(Window& w) {
    if (!w.native) return;
    const std::string title = (w.title.empty() ? "macOS Application (WSM)" : w.title).substr(0, 4096);
    set(native(w)->id, atoms_[NET_WM_NAME], atoms_[UTF8_STRING], title);
    set(native(w)->id, XCB_ATOM_WM_NAME, atoms_[UTF8_STRING], title);
}

void X11Backend::set_identity(Window& w) {
    const std::string id = w.app_id.empty() ? std::string("wsm") : w.app_id;
    if (w.native) set(native(w)->id, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, id + '\0' + id + '\0');   // instance, class
}

void X11Backend::set_fullscreen(Window& w, bool on) {
    XWindow* n = native(w);
    if (!n) { w.wants_fullscreen = on; return; }
    if (window_manager()) {
        tell_manager(n->id, NET_WM_STATE, {on ? 1u : 0u, atoms_[NET_WM_STATE_FULLSCREEN], 0, 1, 0});
        return;
    }
    if (on) n->before_fullscreen = n->actual;
    n->own_fullscreen = on;
    configure(*n, on ? monitor_at(n->actual) : n->before_fullscreen);
    raise(*n);
    n->dirty = true;
}

void X11Backend::minimize(Window& w) {
    if (w.native) tell_manager(native(w)->id, WM_CHANGE_STATE, {3 /* IconicState */, 0, 0, 0, 0});
}

void X11Backend::begin_resize(Window& w, int h) {
    static constexpr uint32_t kDirections[] = {7, 3, 1, 0, 2, 5, 6, 4};   // for hit::Left ... hit::BottomRight
    grab(w, kDirections[h - hit::Left]);
}

void X11Backend::grab(Window& w, uint32_t direction) {
    const Reply<xcb_query_pointer_reply_t> p(xcb_query_pointer_reply(c_, xcb_query_pointer(c_, screen_->root), nullptr));
    if (!w.native || !p || !window_manager()) { engine_.drag_ended(w); return; }
    xcb_ungrab_pointer(c_, XCB_CURRENT_TIME);   // the press gave it to this window; the window manager needs it
    tell_manager(native(w)->id, NET_WM_MOVERESIZE, {static_cast<uint32_t>(p->root_x), static_cast<uint32_t>(p->root_y), direction, 1, 1});
    grabbed_ = w.id;
    grab_check_ms_ = now_ms() + kGrabCheckMs;
}

void X11Backend::end_grab() {
    Window* w = engine_.find(grabbed_);
    if (w && w->native) refresh(*w);   // its last step
    grabbed_ = 0;
    if (w) engine_.drag_ended(*w);
}

void X11Backend::restack(const std::vector<Window*>& windows, bool activate) {
    const auto supported = property(screen_->root, NET_SUPPORTED, XCB_ATOM_ATOM);
    auto has = [&](AtomId a) { return std::find(supported.begin(), supported.end(), atoms_[a]) != supported.end(); };
    // Right above WSM's top window (the one last used): below whatever other program's window is
    // above that one.
    const Window* top = engine_.find(engine_.last_focused());
    for (const Window* w : windows) {
        if (top && top->native && w != top && has(NET_RESTACK_WINDOW))
            tell_manager(native(*w)->id, NET_RESTACK_WINDOW, {2, native(*top)->id, XCB_STACK_MODE_ABOVE, 0, 0});
        top = w;
    }
    const xcb_window_t front = native(*windows.back())->id;
    if (!activate) return;
    if (has(NET_ACTIVE_WINDOW)) tell_manager(front, NET_ACTIVE_WINDOW, {1, time_, 0, 0, 0});
    else xcb_set_input_focus(c_, XCB_INPUT_FOCUS_PARENT, front, XCB_CURRENT_TIME);
}

// ---------------------------------------------------------------- events

void X11Backend::focus_in(Window& w) {
    std::map<uint32_t, uint32_t> held;
    const Reply<xcb_query_keymap_reply_t> k(xcb_query_keymap_reply(c_, xcb_query_keymap(c_), nullptr));
    if (k) for (uint32_t code = 8; code < 256; ++code)
        if (k->keys[code / 8] & (1u << (code % 8)))
            if (const uint32_t vk = keys_.vk(code - 8)) held[code - 8] = vk;
    engine_.focus_in(w, std::move(held));
}

void X11Backend::handle_button(const xcb_button_press_event_t* e, bool pressed) {
    Window* w = of(e->event);
    if (!w) return;
    time_ = e->time;
    const int b = e->detail;
    if (b >= 4 && b <= 7) {   // the wheel: up, down, left, right
        if (pressed) engine_.scrolled(*w, e->event_x, e->event_y, b == 6 ? -1.0f : b == 7 ? 1.0f : 0.0f, b == 4 ? 1.0f : b == 5 ? -1.0f : 0.0f);
        return;
    }
    if (pressed && !w->menu && !w->focused && !window_manager())
        xcb_set_input_focus(c_, XCB_INPUT_FOCUS_PARENT, e->event, XCB_CURRENT_TIME);
    const int button = b == 1 ? 0 : b == 2 ? 2 : b == 3 ? 1 : b == 8 ? 3 : b == 9 ? 4 : -1;
    if (button >= 0) engine_.pointer_button(*w, button, pressed, e->event_x, e->event_y);
}

void X11Backend::handle(const xcb_generic_event_t* e) {
    const uint8_t type = e->response_type & 0x7f;
    if (type == 0) return;   // an error: a window that was gone already
    if (has_shm_ && type == shm_event_ + XCB_SHM_COMPLETION) {
        auto it = segments_.find(reinterpret_cast<const xcb_shm_completion_event_t*>(e)->shmseg);
        if (it == segments_.end()) return;
        const auto [id, buffer] = it->second;
        segments_.erase(it);
        if (Window* w = engine_.find(id); w && w->frames->released(buffer)) present(*w);
        return;
    }
    if (type == xkb_event_) {
        const auto* s = reinterpret_cast<const xcb_xkb_state_notify_event_t*>(e);
        if (s->xkbType == XCB_XKB_STATE_NOTIFY)
            keys_.modifiers(s->baseMods, s->latchedMods, s->lockedMods, static_cast<uint32_t>(s->baseGroup),
                            static_cast<uint32_t>(s->latchedGroup), s->lockedGroup);
        else
            load_keymap();
        engine_.keyboard_layout(keys_.layout_name());
        return;
    }
    auto changed = [&](xcb_window_t id) { if (Window* w = of(id)) native(*w)->dirty = true; };
    switch (type) {
        case XCB_EXPOSE:
            if (Window* w = of(reinterpret_cast<const xcb_expose_event_t*>(e)->window)) paint(*w, {});
            break;
        case XCB_MAP_NOTIFY: {
            const xcb_window_t id = reinterpret_cast<const xcb_map_notify_event_t*>(e)->window;
            changed(id);
            // A new app window takes the focus; without a window manager nobody else gives it.
            if (const Window* w = of(id); w && !w->menu && !window_manager())
                xcb_set_input_focus(c_, XCB_INPUT_FOCUS_PARENT, id, XCB_CURRENT_TIME);
            break;
        }
        case XCB_CONFIGURE_NOTIFY: changed(reinterpret_cast<const xcb_configure_notify_event_t*>(e)->window); break;
        case XCB_REPARENT_NOTIFY:  changed(reinterpret_cast<const xcb_reparent_notify_event_t*>(e)->window); break;
        case XCB_PROPERTY_NOTIFY: {
            const auto* p = reinterpret_cast<const xcb_property_notify_event_t*>(e);
            if (p->atom == atoms_[NET_WM_STATE]) changed(p->window);
            break;
        }
        case XCB_FOCUS_IN:
        case XCB_FOCUS_OUT: {
            const auto* f = reinterpret_cast<const xcb_focus_in_event_t*>(e);
            Window* w = of(f->event);
            if (!w || f->detail == XCB_NOTIFY_DETAIL_POINTER || f->detail == XCB_NOTIFY_DETAIL_INFERIOR) break;
            if (f->mode == XCB_NOTIFY_MODE_GRAB || f->mode == XCB_NOTIFY_MODE_UNGRAB) {
                // Alt+Tab and the like: the desktop has the keyboard for a moment, and gets the
                // releases of the keys held now.
                if (type == XCB_FOCUS_OUT) engine_.release_keys();
            } else if (type == XCB_FOCUS_IN) {
                focus_in(*w);
            } else {
                engine_.focus_out(*w);
            }
            break;
        }
        case XCB_KEY_PRESS:
        case XCB_KEY_RELEASE: {
            // No input method (XIM): the keys go to macOS as they are, and its own does the composing.
            const auto* k = reinterpret_cast<const xcb_key_press_event_t*>(e);
            if (k->detail < 8) break;
            time_ = k->time;
            const uint32_t code = k->detail - 8u;
            engine_.key(code, keys_.vk(code), type == XCB_KEY_PRESS, type == XCB_KEY_PRESS && engine_.key_down(code));
            break;
        }
        case XCB_BUTTON_PRESS:
        case XCB_BUTTON_RELEASE:
            handle_button(reinterpret_cast<const xcb_button_press_event_t*>(e), type == XCB_BUTTON_PRESS);
            break;
        case XCB_MOTION_NOTIFY: {
            const auto* m = reinterpret_cast<const xcb_motion_notify_event_t*>(e);
            time_ = m->time;
            if (Window* w = of(m->event); w && !grabbed_) engine_.pointer_moved(*w, m->event_x, m->event_y);
            break;
        }
        case XCB_LEAVE_NOTIFY: {
            const auto* l = reinterpret_cast<const xcb_leave_notify_event_t*>(e);
            // With a button held the pointer is still this window's, wherever it goes.
            const bool held = (l->state & (XCB_BUTTON_MASK_1 | XCB_BUTTON_MASK_2 | XCB_BUTTON_MASK_3)) != 0;
            if (Window* w = of(l->event); w && !grabbed_ && (!held || l->mode == XCB_NOTIFY_MODE_GRAB)) engine_.pointer_left(*w);
            break;
        }
        case XCB_CLIENT_MESSAGE: {
            const auto* m = reinterpret_cast<const xcb_client_message_event_t*>(e);
            if (Window* w = of(m->window); w && m->type == atoms_[WM_PROTOCOLS] && m->data.data32[0] == atoms_[WM_DELETE_WINDOW])
                engine_.close_requested(*w);
            break;
        }
        default:
            break;
    }
}

} // namespace

std::unique_ptr<Backend> make_x11_backend(Engine& engine) { return std::make_unique<X11Backend>(engine); }

} // namespace wsm::compositor::host
