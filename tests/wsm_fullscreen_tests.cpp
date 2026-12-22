#ifdef _WIN32
#include "wsm/compositor.hpp"
#include "wsm/window_viewport.hpp"
#include <windows.h>
#include <windowsx.h>
#include <atomic>
#include <iostream>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::cerr << "Fullscreen test failed at " << __LINE__ << ": " #x "\n"; return 1; } } while (0)
bool same_rect(RECT a, RECT b) { return EqualRect(&a, &b) != FALSE; }
int main(int argc, char** argv) {
    using namespace wsm::compositor;
    const auto view = window_viewport(1920, 1080, 800, 600, true);
    CHECK(view.x == 240 && view.y == 0 && view.width == 1440 && view.height == 1080);
    int x = 960, y = 540;
    CHECK(viewport_point(view, 800, 600, x, y) && x == 400 && y == 300);
    x = 10; y = 540; CHECK(!viewport_point(view, 800, 600, x, y));
    RootlessCompositor compositor;
    std::atomic<int> pointer_x{-1}, pointer_y{-1}, mouse_presses{0};
    std::atomic<int> last_button{-1}, last_clicks{0};
    InputCallbacks callbacks;
    callbacks.on_mouse_move = [&](const wsm::proto::InputMouseMoveEvent& event) { pointer_x = event.x; pointer_y = event.y; };
    callbacks.on_mouse_button = [&](const wsm::proto::InputMouseButtonEvent& event) {
        last_button = event.button; last_clicks = event.clicks;
        if (event.pressed) ++mouse_presses;
    };
    std::string error;
    CHECK(compositor.start(callbacks, error));
    const auto title = "WSM fullscreen test " + std::to_string(GetCurrentProcessId());
    wsm::proto::WindowDescriptor descriptor{};
    descriptor.window_id = 77; descriptor.pid = GetCurrentProcessId(); descriptor.visible = 1;
    descriptor.style_flags = 1u << 3; descriptor.bounds = {80, 70, 800, 600};
    CHECK(compositor.create_or_update_window(descriptor, title));
    HWND hwnd = nullptr;
    for (int i = 0; i < 100 && !hwnd; ++i) { Sleep(10); hwnd = FindWindowA("WsmRootlessWindowClass", title.c_str()); }
    CHECK(hwnd != nullptr);
    std::vector<uint32_t> pixels(800 * 600, 0xffb45a1e);
    CHECK(compositor.present_bgra_frame(77, 800, 600, 800 * 4, reinterpret_cast<uint8_t*>(pixels.data())));
    RECT original{}; GetWindowRect(hwnd, &original);
    MONITORINFO monitor{sizeof(monitor)}; CHECK(GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor));
    SendMessageW(hwnd, WM_KEYDOWN, VK_F11, 0);
    RECT full{}; GetWindowRect(hwnd, &full); CHECK(same_rect(full, monitor.rcMonitor));
    SendMessageW(hwnd, WM_KEYUP, VK_F11, 0);
    CHECK(compositor.present_bgra_frame(77, 800, 600, 800 * 4, reinterpret_cast<uint8_t*>(pixels.data())));
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM((full.right-full.left)/2, (full.bottom-full.top)/2));
    CHECK(std::abs(pointer_x.load() - 400) <= 1 && std::abs(pointer_y.load() - 300) <= 1);
    if (argc > 1 && std::string(argv[1]) == "--inspect") { std::cout << title << std::endl; Sleep(60000); compositor.stop(); return 0; }
    const auto actual_view = window_viewport(full.right-full.left, full.bottom-full.top, 800, 600, true);
    if (actual_view.x > 20) {
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(5, (full.bottom-full.top)/2));
        SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(5, (full.bottom-full.top)/2));
        CHECK(mouse_presses == 0);
    }
    // Runtime geometry updates must not shrink a fullscreen host window.
    descriptor.bounds.x = 250; descriptor.bounds.y = 200;
    CHECK(compositor.create_or_update_window(descriptor, title)); Sleep(100);
    RECT updated{}; GetWindowRect(hwnd, &updated); CHECK(same_rect(updated, full));
    // Guest menus follow the fullscreen transform and still map clicks to guest points.
    auto menu = descriptor; menu.window_id = 78; menu.style_flags |= 1u << 6; menu.bounds = {350, 280, 180, 120};
    CHECK(compositor.create_or_update_window(menu, title + " menu")); Sleep(100);
    HWND menu_hwnd = FindWindowA("WsmRootlessWindowClass", (title + " menu").c_str()); CHECK(menu_hwnd != nullptr);
    RECT menu_rect{}; GetWindowRect(menu_hwnd, &menu_rect);
    const float scale = actual_view.width / 800;
    CHECK(std::abs(menu_rect.left - (full.left + actual_view.x + 100 * scale)) <= 1);
    CHECK(std::abs(menu_rect.top - (full.top + actual_view.y + 80 * scale)) <= 1);
    CHECK(compositor.destroy_window(78)); Sleep(50);
    SendMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0); SendMessageW(hwnd, WM_KEYUP, VK_ESCAPE, 0);
    RECT restored{}; GetWindowRect(hwnd, &restored); CHECK(same_rect(restored, original));
    // The guest green traffic-light button uses the same fullscreen path.
    SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTMAXBUTTON, 0);
    GetWindowRect(hwnd, &updated); CHECK(same_rect(updated, full));
    SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTMAXBUTTON, 0);
    GetWindowRect(hwnd, &updated); CHECK(same_rect(updated, original));
    const int presses_before = mouse_presses.load();
    SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(200, 100));
    SendMessageW(hwnd, WM_RBUTTONUP, 0, MAKELPARAM(200, 100));
    CHECK(last_button == 1 && mouse_presses == presses_before + 1);
    SendMessageW(hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON, MAKELPARAM(200, 100));
    CHECK(last_button == 0 && last_clicks == 2 && mouse_presses == presses_before + 2);
    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(200, 100));
    SendMessageW(hwnd, WM_NCRBUTTONDOWN, HTCAPTION, MAKELPARAM(original.left + 200, original.top + 15));
    SendMessageW(hwnd, WM_NCRBUTTONUP, HTCAPTION, MAKELPARAM(original.left + 200, original.top + 15));
    CHECK(last_button == 1 && mouse_presses == presses_before + 3);
    compositor.stop();
    std::cout << "PASS: F11/green button fullscreen, Escape restore, input scaling, menus and geometry stability\n";
}
#else
// The same checks on an X server of the test's own; synthetic X events stand for SendMessage.
#include "wsm/compositor.hpp"
#include "wsm/platform/keys.hpp"
#include "wsm/window_viewport.hpp"
#include "wsm_nested_desktop.hpp"

#include <xcb/xcb.h>

#include <atomic>
#include <cmath>
#include <iostream>
#include <memory>

#define CHECK(x) do { if (!(x)) { std::cerr << "Fullscreen test failed at " << __LINE__ << ": " #x "\n"; return 1; } } while (0)
namespace {
struct Rect { int x = 0, y = 0, w = 0, h = 0; bool operator==(const Rect&) const = default; };
xcb_connection_t* x = nullptr;
xcb_window_t root = 0;

xcb_window_t find_window(const std::string& title) {
    xcb_window_t found = 0;
    std::unique_ptr<xcb_query_tree_reply_t, decltype(&free)> tree(xcb_query_tree_reply(x, xcb_query_tree(x, root), nullptr), &free);
    for (int i = 0; tree && i < xcb_query_tree_children_length(tree.get()); ++i) {
        const xcb_window_t w = xcb_query_tree_children(tree.get())[i];
        auto* name = xcb_get_property_reply(x, xcb_get_property(x, 0, w, XCB_ATOM_WM_NAME, XCB_ATOM_ANY, 0, 256), nullptr);
        if (name && std::string(static_cast<char*>(xcb_get_property_value(name)), static_cast<size_t>(xcb_get_property_value_length(name))) == title) found = w;
        free(name);
    }
    return found;
}
Rect rect_of(xcb_window_t w) {
    auto* g = xcb_get_geometry_reply(x, xcb_get_geometry(x, w), nullptr);   // no window manager: the parent is the root
    Rect r;
    if (g) r = {g->x, g->y, g->width, g->height};
    free(g);
    return r;
}
template<typename E> void send(xcb_window_t w, E e) {
    e.event = w;
    e.root = root;
    e.same_screen = 1;
    xcb_send_event(x, 0, w, 0, reinterpret_cast<const char*>(&e));
    xcb_flush(x);
}
void key(xcb_window_t w, int evdev, bool down) {
    xcb_key_press_event_t e{};
    e.response_type = down ? XCB_KEY_PRESS : XCB_KEY_RELEASE;
    e.detail = static_cast<uint8_t>(evdev + 8);
    send(w, e);
}
void button(xcb_window_t w, int number, bool down, int px, int py) {
    xcb_button_press_event_t e{};
    e.response_type = down ? XCB_BUTTON_PRESS : XCB_BUTTON_RELEASE;
    e.detail = static_cast<uint8_t>(number);
    e.event_x = static_cast<int16_t>(px);
    e.event_y = static_cast<int16_t>(py);
    send(w, e);
}
void motion(xcb_window_t w, int px, int py) {
    xcb_motion_notify_event_t e{};
    e.response_type = XCB_MOTION_NOTIFY;
    e.event_x = static_cast<int16_t>(px);
    e.event_y = static_cast<int16_t>(py);
    send(w, e);
}
uint32_t pixel(xcb_window_t w, int px, int py) {
    auto* i = xcb_get_image_reply(x, xcb_get_image(x, XCB_IMAGE_FORMAT_Z_PIXMAP, w, static_cast<int16_t>(px), static_cast<int16_t>(py), 1, 1, ~0u), nullptr);
    const uint32_t v = i ? *reinterpret_cast<uint32_t*>(xcb_get_image_data(i)) : 0;
    free(i);
    return v;
}
} // namespace

int main() {
    using namespace wsm;
    using namespace wsm::compositor;
    const auto view = window_viewport(1920, 1080, 800, 600, true);
    CHECK(view.x == 240 && view.y == 0 && view.width == 1440 && view.height == 1080);
    int px = 960, py = 540;
    CHECK(viewport_point(view, 800, 600, px, py) && px == 400 && py == 300);
    px = 10; py = 540; CHECK(!viewport_point(view, 800, 600, px, py));

    NestedDesktop desktop;
    if (!desktop.start() || !desktop.start_x11()) { std::cout << "SKIP: no weston with Xwayland here\n"; return 77; }
    x = xcb_connect(nullptr, nullptr);
    CHECK(!xcb_connection_has_error(x));
    const auto* screen = xcb_setup_roots_iterator(xcb_get_setup(x)).data;
    root = screen->root;
    const Rect monitor{0, 0, screen->width_in_pixels, screen->height_in_pixels};
    auto until = [](auto done) { return NestedDesktop::until(done); };

    RootlessCompositor compositor;
    std::atomic<int> pointer_x{-1}, pointer_y{-1}, mouse_presses{0}, last_button{-1}, last_clicks{0}, last_action{0}, last_vk{0};
    InputCallbacks callbacks;
    callbacks.on_mouse_move = [&](const proto::InputMouseMoveEvent& e) { if (e.x != INT32_MIN) { pointer_y = e.y; pointer_x = e.x; } };
    callbacks.on_mouse_button = [&](const proto::InputMouseButtonEvent& e) {
        last_button = e.button; last_clicks = e.clicks;
        if (e.pressed) ++mouse_presses;
    };
    callbacks.on_window_action = [&](const proto::WindowActionEvent& e) { last_action = static_cast<int>(e.action); };
    callbacks.on_key = [&](const proto::InputKeyEvent& e) { if (e.pressed) last_vk = static_cast<int>(e.vk_code); };
    // The green traffic light, and a title bar beside it.
    callbacks.hit_caption = [](uint64_t, int hx, int hy) { return hy >= 24 ? 0 : hx < 40 ? hit::MaxButton : hit::Caption; };
    std::string error;
    CHECK(compositor.start(callbacks, error));
    proto::WindowDescriptor d{};
    d.window_id = 77; d.pid = 1; d.visible = 1; d.style_flags = 1u << 3; d.bounds = {80, 70, 800, 600};
    CHECK(compositor.create_or_update_window(d, "fullscreen test"));
    CHECK(until([&] { return compositor.list_windows().size() == 1; }));
    std::vector<uint32_t> pixels(800 * 600, 0xffb45a1e);
    auto present = [&] { return compositor.present_bgra_frame(77, 800, 600, 800 * 4, reinterpret_cast<uint8_t*>(pixels.data())); };
    CHECK(present());
    xcb_window_t w = 0;
    CHECK(until([&] { return (w = find_window("fullscreen test")) != 0; }));
    const Rect original{80, 70, 800, 600};
    CHECK(until([&] { return rect_of(w) == original && pixel(w, 799, 599) == 0xffb45a1e && compositor.list_windows()[0].focused; }));

    key(w, 87 /* KEY_F11 */, true); key(w, 87, false);
    CHECK(until([&] { return rect_of(w) == monitor && last_action == static_cast<int>(proto::WindowActionKind::Maximize); }));
    CHECK(last_vk == 0);   // F11 is WSM's own
    CHECK(present());
    const auto actual = window_viewport(monitor.w, monitor.h, 800, 600, true);
    CHECK(until([&] { return pixel(w, monitor.w / 2, monitor.h / 2) == 0xffb45a1e; }));
    CHECK(actual.x > 20 && pixel(w, 5, monitor.h / 2) == 0xff000000);
    motion(w, monitor.w / 2, monitor.h / 2);
    CHECK(until([&] { return std::abs(pointer_x - 400) <= 1 && std::abs(pointer_y - 300) <= 1; }));
    button(w, 1, true, 5, monitor.h / 2); button(w, 1, false, 5, monitor.h / 2);
    // Runtime geometry updates must not shrink a fullscreen host window.
    d.bounds.x = 250; d.bounds.y = 200;
    CHECK(compositor.create_or_update_window(d, "fullscreen test")); NestedDesktop::sleep_ms(100);
    CHECK(rect_of(w) == monitor && mouse_presses == 0);
    // Guest menus follow the fullscreen transform.
    auto menu = d; menu.window_id = 78; menu.style_flags |= 1u << 6; menu.bounds = {350, 280, 180, 120};
    CHECK(compositor.create_or_update_window(menu, "fullscreen menu"));
    xcb_window_t m = 0;
    CHECK(until([&] { return (m = find_window("fullscreen menu")) != 0; }));
    const float scale = actual.width / 800;
    CHECK(std::abs(rect_of(m).x - (actual.x + 100 * scale)) <= 1 && std::abs(rect_of(m).y - (actual.y + 80 * scale)) <= 1);
    CHECK(compositor.destroy_window(78));
    CHECK(until([&] { return find_window("fullscreen menu") == 0; }));
    d.bounds.x = 80; d.bounds.y = 70;
    CHECK(compositor.create_or_update_window(d, "fullscreen test"));
    key(w, 1 /* KEY_ESC */, true); key(w, 1, false);
    CHECK(until([&] { return rect_of(w) == original && last_action == static_cast<int>(proto::WindowActionKind::Restore); }));
    CHECK(last_vk == 0);
    // The guest green traffic-light button uses the same fullscreen path.
    button(w, 1, true, 20, 12); button(w, 1, false, 20, 12);
    CHECK(until([&] { return rect_of(w) == monitor && last_action == static_cast<int>(proto::WindowActionKind::Maximize); }));
    compositor.set_fullscreen(77, false);
    CHECK(until([&] { return rect_of(w) == original && last_action == static_cast<int>(proto::WindowActionKind::Restore); }));
    CHECK(mouse_presses == 0);
    button(w, 3, true, 200, 100); button(w, 3, false, 200, 100);
    CHECK(until([&] { return last_button == 1 && mouse_presses == 1; }));
    for (int i = 0; i < 2; ++i) { button(w, 1, true, 200, 100); button(w, 1, false, 200, 100); }
    CHECK(until([&] { return last_button == 0 && mouse_presses == 3; }));
    button(w, 3, true, 200, 15); button(w, 3, false, 200, 15);   // right-click on the title bar
    CHECK(until([&] { return last_button == 1 && mouse_presses == 4; }));
    button(w, 1, true, 200, 15); button(w, 1, false, 200, 15);   // a click there goes on to the app
    CHECK(until([&] { return last_button == 0 && mouse_presses == 5; }));
    key(w, 30 /* KEY_A */, true); key(w, 30, false);
    CHECK(until([&] { return last_vk == 'A'; }));
    compositor.stop();
    xcb_disconnect(x);
    std::cout << "PASS: F11/green button fullscreen, Escape restore, input scaling, menus and geometry stability\n";
}
#endif
