// The monitors, asked from the display server over a short connection of its own.
#include "wsm/platform/display.hpp"
#include "wsm/platform/system.hpp"

#include "xdg-output-unstable-v1-client-protocol.h"

#include <sys/stat.h>
#include <wayland-client.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace wsm::platform {

namespace {

bool is_socket(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
}

struct Output {
    Monitor monitor;
    wl_output* output = nullptr;
    zxdg_output_v1* xdg = nullptr;
    int buffer_scale = 1, transform = 0;
    int logical_w = 0, logical_h = 0;
};

struct Outputs {
    std::vector<std::unique_ptr<Output>> list;
    zxdg_output_manager_v1* manager = nullptr;
};

const wl_output_listener kOutput = {
    [](void* d, wl_output*, int32_t x, int32_t y, int32_t, int32_t, int32_t, const char* make, const char* model, int32_t transform) {
        auto& o = *static_cast<Output*>(d);
        o.monitor.x = x;
        o.monitor.y = y;
        o.transform = transform;
        if (o.monitor.name.empty()) o.monitor.name = std::string(make) + " " + model;
    },
    [](void* d, wl_output*, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
        if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
        auto& m = static_cast<Output*>(d)->monitor;
        m.width = w;
        m.height = h;
        m.refresh_mhz = refresh;
    },
    [](void*, wl_output*) {},
    [](void* d, wl_output*, int32_t scale) { static_cast<Output*>(d)->buffer_scale = scale; },
    [](void* d, wl_output*, const char* name) { static_cast<Output*>(d)->monitor.name = name; },
    [](void*, wl_output*, const char*) {},
};

const zxdg_output_v1_listener kXdgOutput = {
    [](void* d, zxdg_output_v1*, int32_t x, int32_t y) {
        auto& m = static_cast<Output*>(d)->monitor;
        m.x = x;
        m.y = y;
    },
    [](void* d, zxdg_output_v1*, int32_t w, int32_t h) {
        static_cast<Output*>(d)->logical_w = w;
        static_cast<Output*>(d)->logical_h = h;
    },
    [](void*, zxdg_output_v1*) {},
    [](void*, zxdg_output_v1*, const char*) {},
    [](void*, zxdg_output_v1*, const char*) {},
};

const wl_registry_listener kRegistry = {
    [](void* d, wl_registry* r, uint32_t name, const char* interface, uint32_t version) {
        auto& all = *static_cast<Outputs*>(d);
        if (std::strcmp(interface, wl_output_interface.name) == 0) {
            auto o = std::make_unique<Output>();
            o->output = static_cast<wl_output*>(wl_registry_bind(r, name, &wl_output_interface, std::min(version, 4u)));
            wl_output_add_listener(o->output, &kOutput, o.get());
            all.list.push_back(std::move(o));
        } else if (std::strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
            all.manager = static_cast<zxdg_output_manager_v1*>(
                wl_registry_bind(r, name, &zxdg_output_manager_v1_interface, std::min(version, 3u)));
        }
    },
    [](void*, wl_registry*, uint32_t) {},
};

std::vector<Monitor> wayland_monitors() {
    std::vector<Monitor> out;
    wl_display* display = wl_display_connect(nullptr);
    if (!display) return out;
    Outputs all;
    wl_registry* registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &kRegistry, &all);
    bool ok = wl_display_roundtrip(display) >= 0;
    if (ok && all.manager)
        for (auto& o : all.list) {
            o->xdg = zxdg_output_manager_v1_get_xdg_output(all.manager, o->output);
            zxdg_output_v1_add_listener(o->xdg, &kXdgOutput, o.get());
        }
    ok = ok && wl_display_roundtrip(display) >= 0;
    for (auto& o : all.list) {
        Monitor m = o->monitor;
        if (o->transform & 1) std::swap(m.width, m.height);   // turned by 90 or 270 degrees
        m.scale = o->buffer_scale;
        // The logical size tells the fractional scale, to the 1/120 that Wayland counts in.
        if (o->logical_w > 0 && m.width > 0)
            m.scale = std::max(1.0, std::round(static_cast<double>(m.width) / o->logical_w * 120.0)) / 120.0;
        if (ok && m.width > 0) out.push_back(m);
        if (o->xdg) zxdg_output_v1_destroy(o->xdg);
        wl_output_destroy(o->output);
    }
    if (all.manager) zxdg_output_manager_v1_destroy(all.manager);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    // Wayland names no primary monitor: the one at the layout's origin, else the first.
    if (!out.empty()) {
        auto at_origin = std::find_if(out.begin(), out.end(), [](const Monitor& m) { return m.x == 0 && m.y == 0; });
        (at_origin == out.end() ? out.front() : *at_origin).primary = true;
    }
    return out;
}

struct Free { void operator()(void* p) const { std::free(p); } };
template<typename T> using Reply = std::unique_ptr<T, Free>;

// X11 has one scale for all monitors: the font resolution the desktop sets, 96 being 100 %.
double x11_scale(xcb_connection_t* c, xcb_window_t root) {
    Reply<xcb_get_property_reply_t> r(xcb_get_property_reply(
        c, xcb_get_property(c, 0, root, XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 0, 65536), nullptr));
    if (r) {
        const std::string text(static_cast<const char*>(xcb_get_property_value(r.get())),
                               static_cast<size_t>(xcb_get_property_value_length(r.get())));
        const size_t at = text.rfind("\nXft.dpi:", std::string::npos);
        const size_t from = text.rfind("Xft.dpi:", 0) == 0 && at == std::string::npos ? 8 : at == std::string::npos ? at : at + 9;
        if (from != std::string::npos) {
            const double dpi = std::strtod(text.c_str() + from, nullptr);
            if (dpi >= 48 && dpi <= 960) return dpi / 96.0;
        }
    }
    const double gdk = std::strtod(env("GDK_SCALE").c_str(), nullptr);
    return gdk >= 1 && gdk <= 8 ? gdk : 1.0;
}

std::vector<Monitor> x11_monitors() {
    std::vector<Monitor> out;
    int number = 0;
    xcb_connection_t* c = xcb_connect(nullptr, &number);
    if (!c || xcb_connection_has_error(c)) { xcb_disconnect(c); return out; }
    auto it = xcb_setup_roots_iterator(xcb_get_setup(c));
    for (; number > 0 && it.rem > 1; --number) xcb_screen_next(&it);
    const xcb_screen_t* screen = it.data;
    const double scale = x11_scale(c, screen->root);
    const auto* ext = xcb_get_extension_data(c, &xcb_randr_id);
    if (ext && ext->present) {
        Reply<xcb_randr_query_version_reply_t> version(xcb_randr_query_version_reply(c, xcb_randr_query_version(c, 1, 5), nullptr));
        Reply<xcb_randr_get_monitors_reply_t> r;
        if (version && (version->major_version > 1 || version->minor_version >= 5))
            r.reset(xcb_randr_get_monitors_reply(c, xcb_randr_get_monitors(c, screen->root, 1), nullptr));
        Reply<xcb_randr_get_screen_resources_current_reply_t> modes(xcb_randr_get_screen_resources_current_reply(
            c, xcb_randr_get_screen_resources_current(c, screen->root), nullptr));
        if (r) for (auto m = xcb_randr_get_monitors_monitors_iterator(r.get()); m.rem; xcb_randr_monitor_info_next(&m)) {
            Monitor monitor;
            Reply<xcb_get_atom_name_reply_t> name(xcb_get_atom_name_reply(c, xcb_get_atom_name(c, m.data->name), nullptr));
            if (name) monitor.name.assign(xcb_get_atom_name_name(name.get()), static_cast<size_t>(xcb_get_atom_name_name_length(name.get())));
            monitor.x = m.data->x;
            monitor.y = m.data->y;
            monitor.width = m.data->width;
            monitor.height = m.data->height;
            monitor.scale = scale;
            monitor.primary = m.data->primary != 0;
            if (modes && xcb_randr_monitor_info_outputs_length(m.data) > 0) {
                Reply<xcb_randr_get_output_info_reply_t> o(xcb_randr_get_output_info_reply(
                    c, xcb_randr_get_output_info(c, *xcb_randr_monitor_info_outputs(m.data), modes->config_timestamp), nullptr));
                Reply<xcb_randr_get_crtc_info_reply_t> crtc;
                if (o && o->crtc)
                    crtc.reset(xcb_randr_get_crtc_info_reply(c, xcb_randr_get_crtc_info(c, o->crtc, modes->config_timestamp), nullptr));
                const auto* list = xcb_randr_get_screen_resources_current_modes(modes.get());
                for (int i = 0; crtc && i < xcb_randr_get_screen_resources_current_modes_length(modes.get()); ++i)
                    if (list[i].id == crtc->mode && list[i].htotal && list[i].vtotal)
                        monitor.refresh_mhz = static_cast<int>(std::lround(1000.0 * list[i].dot_clock / (static_cast<double>(list[i].htotal) * list[i].vtotal)));
            }
            out.push_back(std::move(monitor));
        }
    }
    if (out.empty()) {
        Monitor whole;
        whole.name = "screen";
        whole.width = screen->width_in_pixels;
        whole.height = screen->height_in_pixels;
        whole.scale = scale;
        out.push_back(whole);
    }
    if (std::none_of(out.begin(), out.end(), [](const Monitor& m) { return m.primary; })) out.front().primary = true;
    xcb_disconnect(c);
    return out;
}

} // namespace

DisplayServer display_server() {
    const std::string wanted = env("WSM_DISPLAY_BACKEND");
    if (wanted == "wayland") return DisplayServer::Wayland;
    if (wanted == "x11") return DisplayServer::X11;
    if (!env("WAYLAND_DISPLAY").empty()) return DisplayServer::Wayland;
    // Started outside the session's own environment (a service, ssh): the default socket.
    const std::string runtime = env("XDG_RUNTIME_DIR");
    if (!runtime.empty() && is_socket(runtime + "/wayland-0")) return DisplayServer::Wayland;
    return env("DISPLAY").empty() ? DisplayServer::None : DisplayServer::X11;
}

std::vector<Monitor> monitors() {
    switch (display_server()) {
        case DisplayServer::Wayland: return wayland_monitors();
        case DisplayServer::X11:     return x11_monitors();
        default:                     return {};
    }
}

} // namespace wsm::platform
