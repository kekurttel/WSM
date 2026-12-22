#include "wsm/compositor.hpp"
#include "wsm/window_viewport.hpp"

#include <windows.h>
#include <windowsx.h>
#include <imm.h>
#include <shellapi.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <shobjidl.h>
#include <propkey.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "ole32.lib")

namespace wsm::compositor {

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT WM_WSM_CREATE_OR_UPDATE = WM_APP + 1;
constexpr UINT WM_WSM_DESTROY          = WM_APP + 2;
constexpr UINT WM_WSM_QUIT             = WM_APP + 3;
constexpr UINT WM_WSM_RESCALE          = WM_APP + 4;   // UI scale changed: re-place every window
constexpr UINT WM_WSM_FULLSCREEN       = WM_APP + 5;   // wParam window id, lParam 1 = on (set_fullscreen)
constexpr UINT WM_WSM_RESTACK          = WM_APP + 6;   // lParam RestackPayload*, wParam 1 = activate (restack)

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

uint32_t current_modifiers() {
    uint32_t m = 0;
    if (GetKeyState(VK_SHIFT) & 0x8000)   m |= 1u << 0;
    if (GetKeyState(VK_CONTROL) & 0x8000) m |= 1u << 1;
    if (GetKeyState(VK_MENU) & 0x8000)    m |= 1u << 2;
    if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) m |= 1u << 3;
    return m;
}

struct WindowEntry {
    uint64_t window_id = 0;
    uint32_t pid = 0;
    std::string title;
    proto::WindowRect bounds{};
    bool visible = true;
    bool focused = false;
    bool in_move = false;        // the user is dragging/sizing it (Windows modal move loop)
    int sizing_edge = 0;         // WMSZ_* while the user drags an edge, else 0
    bool anchor_right = false;   // left-edge drag: content stays aligned to the right edge
    bool anchor_bottom = false;  // top-edge drag: content stays aligned to the bottom edge
    bool fullscreen = false;
    bool applying = false;       // SetWindowPos from the runtime's own geometry (not a Windows resize)
    bool suppress_escape_release = false;
    bool menu = false;
    bool scaled = false;         // desktop mode: the whole runtime screen, fitted to the window
    RECT restored_rect{};
    LONG_PTR restored_style = 0;
    uint64_t frames_presented = 0;

    HWND hwnd = nullptr;
    ComPtr<IDXGISwapChain1> swap_chain;
    ComPtr<IDCompositionTarget> dcomp_target;
    ComPtr<IDCompositionVisual> dcomp_visual;
    ComPtr<IDCompositionVisual> root_visual;
    ComPtr<IDCompositionVisual> background_visual;
    ComPtr<IDCompositionSurface> background_surface;
    uint32_t surface_w = 0;
    uint32_t surface_h = 0;
};

struct CreateUpdatePayload {
    proto::WindowDescriptor desc;
    std::string title;
};

struct RestackPayload {
    std::vector<uint64_t> ids;   // bottom first
};

} // namespace

struct RootlessCompositor::Impl {
    InputCallbacks callbacks;
    std::atomic<bool> running{false};
    std::thread pump_thread;
    DWORD pump_thread_id = 0;
    HWND control_hwnd = nullptr;

    ComPtr<ID3D11Device> d3d_device;
    ComPtr<ID3D11DeviceContext> d3d_context;
    ComPtr<IDXGIFactory2> dxgi_factory;
    ComPtr<IDCompositionDevice> dcomp_device;
    std::string adapter_name;

    mutable std::recursive_mutex mutex;
    std::atomic<float> ui_scale{1.0f};     // runtime points -> Windows pixels (requested)
    std::atomic<float> drawn_scale{1.0f};  // the scale the open windows are laid out with
    std::atomic<float> frame_density{1.0f}; // frame pixels per runtime point
    std::unordered_map<uint64_t, std::unique_ptr<WindowEntry>> windows;
    std::unordered_map<HWND, uint64_t> hwnd_to_id;

    bool init_d3d_and_dcomp(std::string& err) {
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL achieved{};

        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            levels, 2, D3D11_SDK_VERSION,
            &d3d_device, &achieved, &d3d_context
        );
        if (FAILED(hr)) {
            err = "D3D11CreateDevice failed";
            return false;
        }

        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(d3d_device.As(&mt))) {
            mt->SetMultithreadProtected(TRUE);
        }

        ComPtr<IDXGIDevice> dxgi_device;
        hr = d3d_device.As(&dxgi_device);
        if (FAILED(hr)) {
            err = "QueryInterface(IDXGIDevice) failed";
            return false;
        }

        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(dxgi_device->GetAdapter(&adapter))) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                int len = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr);
                if (len > 1) {
                    adapter_name.resize(static_cast<size_t>(len - 1));
                    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, adapter_name.data(), len, nullptr, nullptr);
                }
            }
            adapter->GetParent(IID_PPV_ARGS(&dxgi_factory));
        }

        if (!dxgi_factory) {
            hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&dxgi_factory));
            if (FAILED(hr)) {
                err = "CreateDXGIFactory2 failed";
                return false;
            }
        }

        hr = DCompositionCreateDevice(dxgi_device.Get(), IID_PPV_ARGS(&dcomp_device));
        if (FAILED(hr)) {
            err = "DCompositionCreateDevice failed";
            return false;
        }
        return true;
    }

    // Where the frame is drawn in the client area. Fullscreen: fitted and centred. Otherwise at
    // its runtime size x UI scale, never stretched: while an edge is dragged the Windows window
    // runs ahead of the runtime's, and stretching showed squashed content (or, cut from a
    // stale rectangle, a strip of the macOS desktop). Left-edge drags align it to the right.
    // (frame_viewport, shared with the Linux host)
    WindowViewport frame_view(const WindowEntry& entry, int client_w, int client_h) {
        return frame_viewport(frame_layout(entry), client_w, client_h);
    }

    FrameLayout frame_layout(const WindowEntry& entry) {
        FrameLayout f;
        f.bounds_w = entry.bounds.width; f.bounds_h = entry.bounds.height;
        f.surface_w = static_cast<int>(entry.surface_w); f.surface_h = static_cast<int>(entry.surface_h);
        f.fullscreen = entry.fullscreen; f.scaled = entry.scaled;
        f.anchor_right = entry.anchor_right; f.anchor_bottom = entry.anchor_bottom;
        f.ui_scale = drawn_scale.load(); f.density = frame_density.load();
        return f;
    }

    void layout(WindowEntry& entry) {
        if (!entry.dcomp_visual || !entry.surface_w || !entry.surface_h) return;
        RECT client{}; GetClientRect(entry.hwnd, &client);
        const auto view = frame_view(entry, client.right, client.bottom);
        D2D_MATRIX_3X2_F transform{view.width / entry.surface_w, 0, 0, view.height / entry.surface_h, view.x, view.y};
        entry.dcomp_visual->SetTransform(transform);
        if ((entry.fullscreen || entry.scaled) && !entry.background_visual) {
            if (SUCCEEDED(dcomp_device->CreateSurface(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM,
                    DXGI_ALPHA_MODE_PREMULTIPLIED, &entry.background_surface))) {
                ComPtr<ID3D11Texture2D> texture; POINT offset{};
                if (SUCCEEDED(entry.background_surface->BeginDraw(nullptr, IID_PPV_ARGS(&texture), &offset))) {
                    const uint32_t black = 0xff000000;
                    D3D11_BOX box{static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0,
                        static_cast<UINT>(offset.x + 1), static_cast<UINT>(offset.y + 1), 1};
                    d3d_context->UpdateSubresource(texture.Get(), 0, &box, &black, 4, 0);
                    entry.background_surface->EndDraw();
                    if (SUCCEEDED(dcomp_device->CreateVisual(&entry.background_visual))) {
                        entry.background_visual->SetContent(entry.background_surface.Get());
                        entry.root_visual->AddVisual(entry.background_visual.Get(), FALSE, entry.dcomp_visual.Get());
                    }
                }
            }
        }
        if (entry.background_visual) {
            D2D_MATRIX_3X2_F background{static_cast<float>(client.right), 0, 0, static_cast<float>(client.bottom), 0, 0};
            entry.background_visual->SetTransform(background);
            entry.background_visual->SetContent(entry.fullscreen || entry.scaled ? entry.background_surface.Get() : nullptr);
        }
        dcomp_device->Commit();
    }

    template<typename T> bool map_point(uint64_t wid, T& x, T& y) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(wid); if (it == windows.end()) return false;
        auto& entry = *it->second;
        RECT client{}; GetClientRect(entry.hwnd, &client);
        int mx = static_cast<int>(x), my = static_cast<int>(y);
        const bool inside = frame_point(frame_layout(entry), client.right, client.bottom, mx, my);
        x = static_cast<T>(mx); y = static_cast<T>(my);
        return inside;
    }

    RECT display_rect(const WindowEntry& entry) {
        const float k = drawn_scale.load();
        RECT result{std::lround(entry.bounds.x * k), std::lround(entry.bounds.y * k), 0, 0};
        result.right = result.left + std::lround(entry.bounds.width * k);
        result.bottom = result.top + std::lround(entry.bounds.height * k);
        if (!entry.menu) return result;
        for (const auto& [id, parent] : windows) {
            if (!parent->fullscreen || parent->pid != entry.pid) continue;
            RECT client{}, screen{}; GetClientRect(parent->hwnd, &client); GetWindowRect(parent->hwnd, &screen);
            const auto view = window_viewport(client.right, client.bottom, parent->bounds.width, parent->bounds.height, true);
            const float scale = view.width / parent->bounds.width;
            result.left = screen.left + static_cast<LONG>(view.x + (entry.bounds.x - parent->bounds.x) * scale);
            result.top = screen.top + static_cast<LONG>(view.y + (entry.bounds.y - parent->bounds.y) * scale);
            result.right = result.left + static_cast<LONG>(entry.bounds.width * scale);
            result.bottom = result.top + static_cast<LONG>(entry.bounds.height * scale);
            break;
        }
        return result;
    }

    // The runtime makes the Mac window fill its screen while the Windows window is fullscreen
    // and puts it back afterwards (#150): only then is the picture sharp and the right shape.
    // Told outside the lock: the runtime answers by moving windows, which takes it again.
    // restack: on this thread, as SetWindowPos sends the windows messages that take the lock.
    void handle_restack(const std::vector<uint64_t>& ids, bool activate) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto app_window = [](const WindowEntry& e) {
            return e.hwnd && !e.menu && !e.fullscreen && IsWindowVisible(e.hwnd) && !IsIconic(e.hwnd);
        };
        std::vector<HWND> ours;
        for (auto& [id, e] : windows) if (app_window(*e)) ours.push_back(e->hwnd);
        auto is_ours = [&](HWND h) { return std::find(ours.begin(), ours.end(), h) != ours.end(); };
        auto top_of_ours = [&]() -> HWND {
            for (HWND h = GetTopWindow(nullptr); h; h = GetWindow(h, GW_HWNDNEXT)) if (is_ours(h)) return h;
            return nullptr;
        };
        // Within one app Windows' own order stands (the window the user picked there).
        if (HWND top = top_of_ours()) {
            auto front = windows.find(ids.back());
            auto shown = hwnd_to_id.find(top);
            if (front != windows.end() && shown != hwnd_to_id.end()) {
                auto s = windows.find(shown->second);
                if (s != windows.end() && s->second->pid == front->second->pid) return;
            }
        }
        HWND last = nullptr;
        for (uint64_t id : ids) {
            auto it = windows.find(id);
            if (it == windows.end() || !app_window(*it->second) || it->second->in_move) continue;
            HWND h = it->second->hwnd, top = top_of_ours();
            last = h;
            if (!top || top == h) continue;
            // Right above WSM's top window: below whatever Windows window is above that one.
            HWND after = GetWindow(top, GW_HWNDPREV);
            if (!after || (GetWindowLongPtrW(after, GWL_EXSTYLE) & WS_EX_TOPMOST)) after = HWND_TOP;
            SetWindowPos(h, after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        HWND fg = GetForegroundWindow();
        if (activate && last && fg != last && is_ours(fg)) SetForegroundWindow(last);
    }

    void toggle_fullscreen(uint64_t wid) {
        bool now = false;
        if (!toggle_fullscreen_locked(wid, now)) return;
        if (callbacks.on_window_action) {
            proto::WindowActionEvent ev{};
            ev.window_id = wid;
            ev.action = static_cast<uint32_t>(now ? proto::WindowActionKind::Maximize : proto::WindowActionKind::Restore);
            callbacks.on_window_action(ev);
        }
    }

    bool toggle_fullscreen_locked(uint64_t wid, bool& now) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(wid); if (it == windows.end() || it->second->menu) return false;
        auto& entry = *it->second;
        if (!entry.fullscreen) {
            GetWindowRect(entry.hwnd, &entry.restored_rect);
            entry.restored_style = GetWindowLongPtrW(entry.hwnd, GWL_STYLE);
            MONITORINFO monitor{sizeof(monitor)};
            if (!GetMonitorInfoW(MonitorFromWindow(entry.hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) return false;
            entry.fullscreen = true;
            SetWindowLongPtrW(entry.hwnd, GWL_STYLE, (entry.restored_style & ~(WS_CAPTION | WS_THICKFRAME | WS_BORDER)) | WS_POPUP);
            SetWindowPos(entry.hwnd, HWND_TOP, monitor.rcMonitor.left, monitor.rcMonitor.top,
                monitor.rcMonitor.right - monitor.rcMonitor.left, monitor.rcMonitor.bottom - monitor.rcMonitor.top,
                SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        } else {
            entry.fullscreen = false;
            SetWindowLongPtrW(entry.hwnd, GWL_STYLE, entry.restored_style);
            // Desktop mode: back to the size the user gave the window.
            const auto display = entry.scaled ? entry.restored_rect : display_rect(entry);
            SetWindowPos(entry.hwnd, nullptr, entry.restored_rect.left, entry.restored_rect.top,
                display.right - display.left, display.bottom - display.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER);
        }
        layout(entry);
        SetForegroundWindow(entry.hwnd);
        for (auto& [id, child] : windows) if (child->menu && child->pid == entry.pid) {
            const auto rect = display_rect(*child);
            SetWindowPos(child->hwnd, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            layout(*child);
        }
        now = entry.fullscreen;
        return true;
    }

    bool ensure_swapchain(WindowEntry& entry, uint32_t w, uint32_t h) {
        if (w == 0) w = 1;
        if (h == 0) h = 1;
        if (entry.swap_chain && entry.surface_w == w && entry.surface_h == h) {
            return true;
        }
        if (entry.swap_chain) {
            HRESULT hr = entry.swap_chain->ResizeBuffers(2, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
            if (SUCCEEDED(hr)) {
                entry.surface_w = w;
                entry.surface_h = h;
                layout(entry);
                return true;
            }
            entry.swap_chain.Reset();
        }

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = w;
        scd.Height = h;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

        HRESULT hr = dxgi_factory->CreateSwapChainForComposition(
            d3d_device.Get(), &scd, nullptr, &entry.swap_chain
        );
        if (FAILED(hr)) return false;

        if (!entry.dcomp_target) {
            hr = dcomp_device->CreateTargetForHwnd(entry.hwnd, TRUE, &entry.dcomp_target);
            if (FAILED(hr)) return false;
        }
        if (!entry.dcomp_visual) {
            hr = dcomp_device->CreateVisual(&entry.dcomp_visual);
            if (FAILED(hr)) return false;
        }
        entry.dcomp_visual->SetContent(entry.swap_chain.Get());
        // Scaled windows (Settings > Mac app size, fullscreen): bilinear, not blocky pixels.
        entry.dcomp_visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
        if (!entry.root_visual) {
            if (FAILED(dcomp_device->CreateVisual(&entry.root_visual))) return false;
            entry.root_visual->AddVisual(entry.dcomp_visual.Get(), TRUE, nullptr);
        }
        entry.dcomp_target->SetRoot(entry.root_visual.Get());
        dcomp_device->Commit();

        entry.surface_w = w;
        entry.surface_h = h;
        layout(entry);
        return true;
    }

    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        if (hwnd == self->control_hwnd) {
            if (msg == WM_WSM_CREATE_OR_UPDATE) {
                std::unique_ptr<CreateUpdatePayload> p(reinterpret_cast<CreateUpdatePayload*>(lParam));
                self->handle_create_or_update(p->desc, p->title);
                return 0;
            } else if (msg == WM_WSM_DESTROY) {
                uint64_t wid = static_cast<uint64_t>(wParam);
                self->handle_destroy(wid);
                return 0;
            } else if (msg == WM_WSM_QUIT) {
                PostQuitMessage(0);
                return 0;
            } else if (msg == WM_WSM_FULLSCREEN) {
                bool differs = false;
                { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                  auto it = self->windows.find(static_cast<uint64_t>(wParam));
                  differs = it != self->windows.end() && !it->second->menu && it->second->hwnd &&
                            it->second->fullscreen != (lParam != 0); }
                if (differs) self->toggle_fullscreen(static_cast<uint64_t>(wParam));
                return 0;
            } else if (msg == WM_WSM_RESTACK) {
                std::unique_ptr<RestackPayload> p(reinterpret_cast<RestackPayload*>(lParam));
                self->handle_restack(p->ids, wParam != 0);
                return 0;
            } else if (msg == WM_WSM_RESCALE) {
                // Geometry only arrives when a window changes in the runtime: apply the new
                // scale to the open windows now (size, drawing and input mapping together).
                std::lock_guard<std::recursive_mutex> lock(self->mutex);
                self->drawn_scale.store(self->ui_scale.load());
                for (auto& [id, entry] : self->windows) {
                    if (!entry->hwnd) continue;
                    if (!entry->in_move && !entry->fullscreen && !entry->scaled) {
                        const auto display = self->display_rect(*entry);
                        SetWindowPos(entry->hwnd, nullptr, display.left, display.top, display.right - display.left,
                                     display.bottom - display.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                    }
                    self->layout(*entry);
                }
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        uint64_t wid = 0;
        {
            std::lock_guard<std::recursive_mutex> lock(self->mutex);
            auto it = self->hwnd_to_id.find(hwnd);
            if (it != self->hwnd_to_id.end()) wid = it->second;
        }
        if (wid == 0) return DefWindowProcW(hwnd, msg, wParam, lParam);

        // Desktop mode's window has a real Windows title bar: its buttons (close, maximize,
        // minimize), dragging, double-click to maximize and the right-click window menu are all
        // Windows' own. The handling below is for app windows, whose title bar the Mac app draws
        // (it swallowed the close button and turned maximize into fullscreen).
        if (msg == WM_NCLBUTTONDOWN || msg == WM_NCLBUTTONUP || msg == WM_NCLBUTTONDBLCLK ||
            (msg >= WM_NCRBUTTONDOWN && msg <= WM_NCMBUTTONDBLCLK)) {
            bool scaled = false;
            { std::lock_guard<std::recursive_mutex> lock(self->mutex);
              auto it = self->windows.find(wid);
              scaled = it != self->windows.end() && it->second->scaled; }
            if (scaled) return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        switch (msg) {
            case WM_DROPFILES: {
                HDROP drop = reinterpret_cast<HDROP>(wParam);
                std::vector<std::filesystem::path> paths;
                const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
                for (UINT i = 0; i < count && i < 64; ++i) {
                    const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                    std::wstring path(len, L'\0');
                    if (len && DragQueryFileW(drop, i, path.data(), len + 1)) paths.push_back(path);
                }
                DragFinish(drop);
                if (!paths.empty() && self->callbacks.on_files_dropped) self->callbacks.on_files_dropped(wid, paths);
                return 0;
            }
            case WM_CLOSE:
                if (self->callbacks.on_window_action) {
                    proto::WindowActionEvent ev{};
                    ev.window_id = wid;
                    ev.action = static_cast<uint32_t>(proto::WindowActionKind::Close);
                    self->callbacks.on_window_action(ev);
                }
                return 0;
            case WM_SETFOCUS:
            case WM_KILLFOCUS: {
                bool focused = (msg == WM_SETFOCUS);
                {
                    std::lock_guard<std::recursive_mutex> lock(self->mutex);
                    if (auto it = self->windows.find(wid); it != self->windows.end()) {
                        it->second->focused = focused;
                    }
                }
                if (focused && self->callbacks.on_window_action) {
                    proto::WindowActionEvent ev{};
                    ev.window_id = wid;
                    ev.action = static_cast<uint32_t>(proto::WindowActionKind::Focus);
                    self->callbacks.on_window_action(ev);
                }
                if (!focused && self->callbacks.on_focus_lost) {
                    bool to_own = false;   // focus moving to another app window keeps keys held
                    { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                      to_own = wParam && self->hwnd_to_id.count(reinterpret_cast<HWND>(wParam)) != 0; }
                    if (!to_own) self->callbacks.on_focus_lost(wid);
                }
                break;
            }
            case WM_NCHITTEST:
                if (self->callbacks.hit_caption && (GetWindowLongW(hwnd, GWL_STYLE) & WS_POPUP)) {
                    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    ScreenToClient(hwnd, &pt);
                    if (GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) {
                        if (!self->map_point(wid, pt.x, pt.y)) return HTCLIENT;
                        return self->callbacks.hit_caption(wid, pt.x, pt.y) == HTTRANSPARENT ? HTTRANSPARENT : HTCLIENT;
                    }
                    if (self->callbacks.on_resize) {
                        // Resize band along all four edges and corners. Corners use a wider
                        // diagonal hit zone so macOS Tahoe's continuous rounded corners can be
                        // grabbed on the visible border without overlapping the traffic lights.
                        std::lock_guard<std::recursive_mutex> lock(self->mutex);
                        auto it = self->windows.find(wid);
                        if (it != self->windows.end() && !it->second->menu && !it->second->fullscreen) {
                            RECT client{}; GetClientRect(hwnd, &client);
                            if (const int edge = resize_band_hit(pt.x, pt.y, client.right, client.bottom, self->drawn_scale.load()))
                                return edge;
                        }
                    }
                    if (!self->map_point(wid, pt.x, pt.y)) return HTCLIENT;
                    int ht = self->callbacks.hit_caption(wid, pt.x, pt.y);
                    { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                      if (self->windows.at(wid)->fullscreen && ht == HTCAPTION) return HTCLIENT; }
                    return ht ? ht : HTCLIENT;
                }
                break;
            case WM_SETCURSOR: {
                // Borderless WS_POPUP windows lack WS_THICKFRAME, so DefWindowProcW resets the
                // cursor to IDC_ARROW even when WM_NCHITTEST returns a resize edge or corner.
                const WORD ht = LOWORD(lParam);
                LPCWSTR cur = nullptr;
                if (ht == HTLEFT || ht == HTRIGHT) cur = IDC_SIZEWE;
                else if (ht == HTTOP || ht == HTBOTTOM) cur = IDC_SIZENS;
                else if (ht == HTTOPLEFT || ht == HTBOTTOMRIGHT) cur = IDC_SIZENWSE;
                else if (ht == HTTOPRIGHT || ht == HTBOTTOMLEFT) cur = IDC_SIZENESW;
                if (cur) { SetCursor(LoadCursorW(nullptr, cur)); return TRUE; }
                break;
            }
            case WM_NCLBUTTONDOWN:
                if (wParam == HTMINBUTTON) { ShowWindow(hwnd, SW_MINIMIZE); return 0; }
                if (wParam == HTMAXBUTTON) { self->toggle_fullscreen(wid); return 0; }
                if (wParam == HTCLOSE) return 0;
                if (wParam == HTLEFT || wParam == HTRIGHT || wParam == HTTOP ||
                    wParam == HTTOPLEFT || wParam == HTTOPRIGHT || wParam == HTBOTTOM ||
                    wParam == HTBOTTOMLEFT || wParam == HTBOTTOMRIGHT) {
                    // A borderless popup has no sizing frame: start Windows' size loop for that
                    // edge (SC_SIZE + WMSZ_*, which is the hit-test code minus 9).
                    SendMessageW(hwnd, WM_SYSCOMMAND, SC_SIZE + (wParam - 9), lParam);
                    return 0;
                }
                if (wParam == HTCAPTION && self->callbacks.on_mouse_button) {
                    // Decide drag vs. click before forwarding to macOS: sending mouse-down to
                    // the guest first let macOS start dragging the window inside its own screen
                    // at the same time Windows moved the host HWND.
                    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    bool drag = DragDetect(hwnd, pt) != FALSE;
                    // GetAsyncKeyState reads the physical button; the primary one is the right one
                    // when the buttons are swapped for left-handed use.
                    const int primary = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
                    if (drag && (GetAsyncKeyState(primary) & 0x8000))
                        return DefWindowProcW(hwnd, msg, wParam, lParam);   // still held: move the window
                    // Released without dragging: forward the click to the app so title-bar
                    // buttons, tabs and fields still respond normally.
                    POINT cpt = pt;
                    ScreenToClient(hwnd, &cpt);
                    self->map_point(wid, cpt.x, cpt.y);
                    proto::InputMouseButtonEvent ev{};
                    ev.window_id = wid;
                    ev.x = cpt.x;
                    ev.y = cpt.y;
                    ev.button = 0;
                    ev.modifiers = current_modifiers();
                    ev.pressed = 1;
                    self->callbacks.on_mouse_button(ev);
                    ev.pressed = 0;
                    self->callbacks.on_mouse_button(ev);
                    return 0;
                }
                break;
            case WM_NCRBUTTONDOWN: case WM_NCRBUTTONUP: case WM_NCRBUTTONDBLCLK:
            case WM_NCMBUTTONDOWN: case WM_NCMBUTTONUP: case WM_NCMBUTTONDBLCLK:
                if (self->callbacks.on_mouse_button) {
                    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    ScreenToClient(hwnd, &pt);
                    if (!self->map_point(wid, pt.x, pt.y)) return 0;
                    proto::InputMouseButtonEvent ev{};
                    ev.window_id = wid; ev.x = pt.x; ev.y = pt.y;
                    ev.button = (msg == WM_NCRBUTTONDOWN || msg == WM_NCRBUTTONUP || msg == WM_NCRBUTTONDBLCLK) ? 1 : 2;
                    ev.pressed = msg != WM_NCRBUTTONUP && msg != WM_NCMBUTTONUP;
                    ev.clicks = (msg == WM_NCRBUTTONDBLCLK || msg == WM_NCMBUTTONDBLCLK) ? 2 : 1;
                    ev.modifiers = current_modifiers();
                    self->callbacks.on_mouse_button(ev);
                }
                return 0;
            case WM_NCLBUTTONUP:
                if (wParam == HTMINBUTTON || wParam == HTMAXBUTTON || wParam == HTCLOSE) return 0;
                break;
            case WM_NCLBUTTONDBLCLK:
                // No Windows maximize (the guest owns the window's size). The second click of a
                // double-click on the bar goes to the app, which then sees a double-click.
                if (wParam == HTCAPTION && self->callbacks.on_mouse_button) {
                    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    ScreenToClient(hwnd, &pt);
                    self->map_point(wid, pt.x, pt.y);
                    proto::InputMouseButtonEvent ev{};
                    ev.window_id = wid;
                    ev.x = pt.x;
                    ev.y = pt.y;
                    ev.modifiers = current_modifiers();
                    ev.pressed = 1;
                    self->callbacks.on_mouse_button(ev);
                    ev.pressed = 0;
                    self->callbacks.on_mouse_button(ev);
                }
                return 0;
            case WM_ENTERSIZEMOVE:
            case WM_EXITSIZEMOVE: {
                // While the user drags, Windows owns the position: runtime updates must not
                // move the window back under the mouse (that made drags stutter).
                int ended_edge = 0; RECT last{};
                {
                    std::lock_guard<std::recursive_mutex> lock(self->mutex);
                    if (auto it = self->windows.find(wid); it != self->windows.end()) {
                        auto& e = *it->second;
                        e.in_move = (msg == WM_ENTERSIZEMOVE);
                        if (msg == WM_EXITSIZEMOVE && e.sizing_edge) {
                            ended_edge = e.sizing_edge;
                            e.sizing_edge = 0;
                            GetWindowRect(hwnd, &last);
                            // The next geometry update from the runtime (~100 ms) sets the final
                            // size and place: the runtime may have refused the size (fixed-size
                            // windows, minimum sizes). Snapping now would flash the old size.
                        }
                    }
                }
                if (ended_edge && self->callbacks.on_resize) {
                    const float k = self->drawn_scale.load();
                    self->callbacks.on_resize(wid, 2, ended_edge, std::lround(last.left / k), std::lround(last.top / k),
                                              std::lround((last.right - last.left) / k), std::lround((last.bottom - last.top) / k));
                }
                break;
            }
            case WM_SIZING: {
                if (!self->callbacks.on_resize) break;
                const RECT* r = reinterpret_cast<const RECT*>(lParam);
                const int edge = static_cast<int>(wParam);
                int phase = 1;
                {
                    std::lock_guard<std::recursive_mutex> lock(self->mutex);
                    auto it = self->windows.find(wid);
                    if (it == self->windows.end() || it->second->menu || it->second->fullscreen) break;
                    auto& e = *it->second;
                    if (!e.sizing_edge) { e.sizing_edge = edge; phase = 0; }
                    e.anchor_right = edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT;
                    e.anchor_bottom = edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT;
                }
                const float k = self->drawn_scale.load();
                self->callbacks.on_resize(wid, phase, edge, std::lround(r->left / k), std::lround(r->top / k),
                                          std::lround((r->right - r->left) / k), std::lround((r->bottom - r->top) / k));
                break;
            }
            case WM_MOVE:
                { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                  auto it = self->windows.find(wid);
                  if (it != self->windows.end() && (it->second->fullscreen || it->second->sizing_edge)) return 0; }
                if (self->callbacks.on_window_action) {
                    proto::WindowActionEvent ev{};
                    ev.window_id = wid;
                    ev.action = static_cast<uint32_t>(proto::WindowActionKind::Move);
                    const float k = self->drawn_scale.load();
                    ev.arg1 = std::lround(static_cast<short>(LOWORD(lParam)) / k);
                    ev.arg2 = std::lround(static_cast<short>(HIWORD(lParam)) / k);
                    self->callbacks.on_window_action(ev);
                }
                break;
            case WM_SIZE: {
                // Sizes Windows chose itself (Snap, Maximize, the window menu, Win+arrows) go
                // to the runtime, which resizes the Mac window to match (#154). Not the
                // runtime's own geometry, an edge drag (its own path) or fullscreen.
                bool windows_size = false;
                { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                  auto it = self->windows.find(wid);
                  if (it != self->windows.end()) {
                      self->layout(*it->second);
                      const auto& e = *it->second;
                      windows_size = !e.applying && !e.in_move && !e.fullscreen && !e.menu && wParam != SIZE_MINIMIZED;
                  } }
                if (windows_size && self->callbacks.on_window_action) {
                    proto::WindowActionEvent ev{};
                    ev.window_id = wid;
                    ev.action = static_cast<uint32_t>(proto::WindowActionKind::Resize);
                    const float k = self->drawn_scale.load();
                    ev.arg1 = std::lround(LOWORD(lParam) / k);
                    ev.arg2 = std::lround(HIWORD(lParam) / k);
                    self->callbacks.on_window_action(ev);
                }
                break;
            }
            case WM_MOUSEMOVE:
                if (self->callbacks.on_mouse_move) {
                    proto::InputMouseMoveEvent ev{};
                    ev.window_id = wid;
                    ev.x = GET_X_LPARAM(lParam);
                    ev.y = GET_Y_LPARAM(lParam);
                    self->map_point(wid, ev.x, ev.y);
                    ev.modifiers = current_modifiers();
                    self->callbacks.on_mouse_move(ev);
                }
                return 0;
            case WM_LBUTTONDOWN: case WM_LBUTTONUP:
            case WM_RBUTTONDOWN: case WM_RBUTTONUP:
            case WM_MBUTTONDOWN: case WM_MBUTTONUP:
            case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_MBUTTONDBLCLK: {
                const bool pressed = msg != WM_LBUTTONUP && msg != WM_RBUTTONUP && msg != WM_MBUTTONUP;
                // Keep receiving moves while a button is held (drags that leave the window).
                if (pressed) SetCapture(hwnd);
                else if (!(wParam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON))) ReleaseCapture();
                if (self->callbacks.on_mouse_button) {
                    proto::InputMouseButtonEvent ev{};
                    ev.window_id = wid;
                    ev.x = GET_X_LPARAM(lParam);
                    ev.y = GET_Y_LPARAM(lParam);
                    if (!self->map_point(wid, ev.x, ev.y) && pressed) return 0;
                    ev.button = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK) ? 0
                              : (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_RBUTTONDBLCLK) ? 1 : 2;
                    ev.pressed = pressed ? 1 : 0;
                    ev.clicks = (msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDBLCLK || msg == WM_MBUTTONDBLCLK) ? 2 : 1;
                    ev.modifiers = current_modifiers();
                    self->callbacks.on_mouse_button(ev);
                }
                return 0;
            }
            case WM_MOUSEWHEEL:
            case WM_MOUSEHWHEEL:   // touchpad sideways swipe, tilt wheel
                if (self->callbacks.on_scroll) {
                    proto::InputScrollEvent ev{};
                    ev.window_id = wid;
                    POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    ScreenToClient(hwnd, &point);
                    ev.x = point.x; ev.y = point.y;
                    if (!self->map_point(wid, ev.x, ev.y)) return 0;
                    const float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam)) / static_cast<float>(WHEEL_DELTA);
                    (msg == WM_MOUSEHWHEEL ? ev.delta_x : ev.delta_y) = delta;
                    ev.modifiers = current_modifiers();
                    self->callbacks.on_scroll(ev);
                }
                return 0;
            case WM_KEYDOWN:
            case WM_KEYUP:
            case WM_SYSKEYDOWN:
            case WM_SYSKEYUP:
                // A key an input method took anyway: which one it was is in the scan code.
                if (wParam == VK_PROCESSKEY) {
                    const UINT scan = ((lParam >> 16) & 0xff) | ((lParam & (1 << 24)) ? 0xe000u : 0u);
                    wParam = MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX);
                    if (wParam == VK_LSHIFT || wParam == VK_RSHIFT) wParam = VK_SHIFT;
                    else if (wParam == VK_LCONTROL || wParam == VK_RCONTROL) wParam = VK_CONTROL;
                    else if (wParam == VK_LMENU || wParam == VK_RMENU) wParam = VK_MENU;
                    if (!wParam) return 0;
                }
                // AltGr (Croatian, German ... layouts: @ [ ] { } \ | €) arrives as a fake Left
                // Ctrl immediately followed by Right Alt with the same timestamp. Ctrl is Command
                // in the runtime, so AltGr+V reached macOS as Command+Option+V, a shortcut, and
                // nothing was typed. Drop the fake Ctrl: macOS gets Option, its own AltGr.
                if (wParam == VK_CONTROL && !(lParam & (1 << 24))) {
                    MSG next{};
                    if (PeekMessageW(&next, hwnd, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE) &&
                        (next.message == msg || next.message == (msg == WM_KEYDOWN ? WM_SYSKEYDOWN : msg == WM_KEYUP ? WM_SYSKEYUP : msg)) &&
                        next.wParam == VK_MENU && (next.lParam & (1 << 24)) &&
                        next.time == static_cast<DWORD>(GetMessageTime()))
                        return 0;
                }
                if (wParam == VK_F11 || (wParam == VK_RETURN && (lParam & (1u << 29)))) {
                    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !(lParam & (1u << 30))) self->toggle_fullscreen(wid);
                    return 0;
                }
                if (wParam == VK_ESCAPE) {
                    bool consume = false, exit = false;
                    { std::lock_guard<std::recursive_mutex> lock(self->mutex);
                      auto it = self->windows.find(wid);
                      if (it != self->windows.end()) {
                          auto& entry = *it->second;
                          // Desktop mode: Esc belongs to macOS; F11 / Alt+Enter leave fullscreen.
                          consume = !entry.scaled && (entry.fullscreen || entry.suppress_escape_release);
                          exit = !entry.scaled && entry.fullscreen && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
                          if (exit) entry.suppress_escape_release = true;
                          if (msg == WM_KEYUP || msg == WM_SYSKEYUP) entry.suppress_escape_release = false;
                      } }
                    if (exit) self->toggle_fullscreen(wid);
                    if (consume) return 0;
                }
                if (self->callbacks.on_key) {
                    proto::InputKeyEvent ev{};
                    ev.window_id = wid;
                    ev.vk_code = static_cast<uint32_t>(wParam);
                    ev.mac_keycode = vk_to_mac_keycode(ev.vk_code);
                    ev.modifiers = current_modifiers();
                    ev.pressed = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) ? 1 : 0;
                    ev.repeat = (ev.pressed && ((lParam & (1 << 30)) != 0)) ? 1 : 0;
                    self->callbacks.on_key(ev);
                }
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void handle_create_or_update(const proto::WindowDescriptor& desc, const std::string& title) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(desc.window_id);
        if (it == windows.end()) {
            auto entry = std::make_unique<WindowEntry>();
            entry->window_id = desc.window_id;
            entry->pid = desc.pid;
            entry->title = title;
            entry->bounds = desc.bounds;
            entry->visible = desc.visible != 0;

            // Popup = the guest draws its own window chrome (macOS title bar, traffic lights);
            // Windows adds rounded corners and a shadow. Menu = transient, never takes focus.
            const bool popup = (desc.style_flags & (1u << 3)) != 0;
            const bool menu = (desc.style_flags & (1u << 6)) != 0;
            entry->menu = menu;
            entry->scaled = (desc.style_flags & (1u << 7)) != 0;
            DWORD style = popup ? (WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX) : WS_OVERLAPPEDWINDOW;
            DWORD ex_style = WS_EX_NOREDIRECTIONBITMAP;
            if (menu) ex_style |= WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
            else if (popup) ex_style |= WS_EX_APPWINDOW;

            const auto display = display_rect(*entry);
            int w = display.right > display.left ? display.right - display.left : 800;
            int h = display.bottom > display.top ? display.bottom - display.top : 600;
            std::wstring wtitle = utf8_to_wide(title.empty() ? "macOS Application (WSM)" : title);

            HWND hwnd = CreateWindowExW(
                ex_style, L"WsmRootlessWindowClass", wtitle.c_str(), style,
                display.left, display.top, w, h,
                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr
            );
            if (!hwnd) return;
            // No Windows input method here (#271): Pinyin and the others keep every key to compose
            // their own text, which has nowhere to go, so nothing could be typed. The keys go to
            // macOS as they are, and its own input method does the composing.
            ImmAssociateContext(hwnd, nullptr);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            if (popup) {
                // The window's shape comes from its own pixels (transparent corners cut by the
                // streamer to macOS's radius), so Windows must not round or frame it.
                DWORD corner = 1 /*DWMWCP_DONOTROUND*/;
                DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof(corner));
                DWORD border = 0xFFFFFFFE /*DWMWA_COLOR_NONE*/;
                DwmSetWindowAttribute(hwnd, 34 /*DWMWA_BORDER_COLOR*/, &border, sizeof(border));
            }
            DragAcceptFiles(hwnd, TRUE);
            entry->hwnd = hwnd;
            ensure_swapchain(*entry, static_cast<uint32_t>(w), static_cast<uint32_t>(h));

            hwnd_to_id[hwnd] = desc.window_id;
            if (entry->visible) {
                ShowWindow(hwnd, menu ? SW_SHOWNOACTIVATE : SW_SHOW);
                if (!menu) SetForegroundWindow(hwnd);
            }
            windows[desc.window_id] = std::move(entry);
        } else {
            auto& entry = *it->second;
            // The window list arrives ~10x a second, mostly unchanged: touch the HWND only for
            // real changes, and never reposition it while the user is dragging it.
            if (entry.title != title) {
                entry.title = title;
                SetWindowTextW(entry.hwnd, utf8_to_wide(title).c_str());
            }
            entry.visible = desc.visible != 0;
            RECT cur{};
            GetWindowRect(entry.hwnd, &cur);
            entry.bounds = desc.bounds;
            const auto display = display_rect(entry);
            bool same = cur.left == display.left && cur.top == display.top &&
                        cur.right == display.right && cur.bottom == display.bottom;
            // Desktop mode: the user sizes and places that window; the runtime never moves it.
            if (!same && !entry.in_move && !entry.fullscreen && !entry.scaled) {
                entry.applying = true;
                SetWindowPos(entry.hwnd, nullptr, display.left, display.top,
                             display.right - display.left, display.bottom - display.top,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING);
                entry.applying = false;
            }
            if (!entry.in_move) { entry.anchor_right = false; entry.anchor_bottom = false; }   // an edge drag has settled
            layout(entry);
            if (!entry.visible) ShowWindow(entry.hwnd, SW_HIDE);
            else if (!IsWindowVisible(entry.hwnd)) ShowWindow(entry.hwnd, SW_SHOWNOACTIVATE);
        }
    }

    void handle_destroy(uint64_t wid) {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = windows.find(wid);
        if (it == windows.end()) return;
        HWND hwnd = it->second->hwnd;
        hwnd_to_id.erase(hwnd);
        if (hwnd) DestroyWindow(hwnd);
        windows.erase(it);
    }
};

RootlessCompositor::RootlessCompositor() : impl_(std::make_unique<Impl>()) {}

void RootlessCompositor::set_ui_scale(float scale) {
    const float k = std::clamp(scale, 1.0f, 3.0f);
    if (impl_->ui_scale.exchange(k) == k) return;
    if (impl_->control_hwnd) PostMessageW(impl_->control_hwnd, WM_WSM_RESCALE, 0, 0);
    else impl_->drawn_scale.store(k);   // before start(): no windows yet
}
float RootlessCompositor::ui_scale() const { return impl_->drawn_scale.load(); }

void RootlessCompositor::set_frame_density(float pixels_per_point) {
    if (pixels_per_point > 0.1f && pixels_per_point < 8.0f) impl_->frame_density.store(pixels_per_point);
}

void RootlessCompositor::restack(std::vector<uint64_t> bottom_to_top, bool activate) {
    if (!impl_->control_hwnd || bottom_to_top.empty()) return;
    auto* p = new RestackPayload{std::move(bottom_to_top)};
    if (!PostMessageW(impl_->control_hwnd, WM_WSM_RESTACK, activate ? 1 : 0, reinterpret_cast<LPARAM>(p))) delete p;
}

void RootlessCompositor::set_fullscreen(uint64_t window_id, bool on) {
    // On the window thread: its SetWindowPos calls come back into WM_SIZE, which takes the lock.
    if (impl_->control_hwnd) PostMessageW(impl_->control_hwnd, WM_WSM_FULLSCREEN, static_cast<WPARAM>(window_id), on ? 1 : 0);
}

bool RootlessCompositor::window_screen_rect(uint64_t window_id, int& left, int& top, int& right, int& bottom) const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    auto it = impl_->windows.find(window_id);
    if (it == impl_->windows.end() || !it->second->hwnd || !IsWindowVisible(it->second->hwnd) || IsIconic(it->second->hwnd))
        return false;
    RECT r{};
    if (!GetWindowRect(it->second->hwnd, &r)) return false;
    left = r.left; top = r.top; right = r.right; bottom = r.bottom;
    return true;
}
RootlessCompositor::~RootlessCompositor() { stop(); }

bool RootlessCompositor::start(InputCallbacks callbacks, std::string& err) {
    if (impl_->running.load()) return true;
    impl_->callbacks = std::move(callbacks);

    if (!impl_->init_d3d_and_dcomp(err)) {
        return false;
    }

    std::atomic<bool> ready{false};
    impl_->pump_thread = std::thread([this, &ready]() {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = Impl::WindowProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"WsmRootlessWindowClass";
        RegisterClassExW(&wc);

        impl_->control_hwnd = CreateWindowExW(
            0, L"WsmRootlessWindowClass", L"WsmControl", 0,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr
        );
        SetWindowLongPtrW(impl_->control_hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl_.get()));
        impl_->pump_thread_id = GetCurrentThreadId();
        impl_->running.store(true);
        ready.store(true);

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // Cleanup remaining windows
        std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
        for (auto& [id, entry] : impl_->windows) {
            if (entry->hwnd) DestroyWindow(entry->hwnd);
        }
        impl_->windows.clear();
        impl_->hwnd_to_id.clear();
        if (impl_->control_hwnd) {
            DestroyWindow(impl_->control_hwnd);
            impl_->control_hwnd = nullptr;
        }
        impl_->running.store(false);
    });

    while (!ready.load()) {
        Sleep(1);
    }
    return true;
}

void RootlessCompositor::stop() {
    if (impl_->control_hwnd) {
        PostMessageW(impl_->control_hwnd, WM_WSM_QUIT, 0, 0);
    }
    if (impl_->pump_thread.joinable()) {
        impl_->pump_thread.join();
    }
}

bool RootlessCompositor::is_running() const noexcept {
    return impl_->running.load();
}

std::string RootlessCompositor::gpu_adapter_name() const {
    return impl_->adapter_name;
}

bool RootlessCompositor::create_or_update_window(const proto::WindowDescriptor& desc, const std::string& title) {
    if (!impl_->running.load() || !impl_->control_hwnd) return false;
    auto* payload = new CreateUpdatePayload{desc, title};
    return PostMessageW(impl_->control_hwnd, WM_WSM_CREATE_OR_UPDATE, 0, reinterpret_cast<LPARAM>(payload)) != 0;
}

bool RootlessCompositor::destroy_window(uint64_t window_id) {
    if (!impl_->running.load() || !impl_->control_hwnd) return false;
    return PostMessageW(impl_->control_hwnd, WM_WSM_DESTROY, static_cast<WPARAM>(window_id), 0) != 0;
}

bool RootlessCompositor::present_bgra_frame(uint64_t window_id, uint32_t width, uint32_t height,
                                            uint32_t stride, const uint8_t* bgra_pixels,
                                            uint32_t dirty_x, uint32_t dirty_y,
                                            uint32_t dirty_w, uint32_t dirty_h) {
    if (!bgra_pixels || width == 0 || height == 0) return false;
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    auto it = impl_->windows.find(window_id);
    if (it == impl_->windows.end()) return false;
    auto& entry = *it->second;

    if (!impl_->ensure_swapchain(entry, width, height)) return false;

    ComPtr<ID3D11Texture2D> backbuffer;
    if (FAILED(entry.swap_chain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) return false;

    bool partial = (dirty_w > 0 && dirty_h > 0 &&
                    dirty_x + dirty_w <= width && dirty_y + dirty_h <= height &&
                    entry.frames_presented > 0);

    if (partial) {
        D3D11_BOX box{dirty_x, dirty_y, 0, dirty_x + dirty_w, dirty_y + dirty_h, 1};
        const uint8_t* src = bgra_pixels + static_cast<size_t>(dirty_y) * stride + static_cast<size_t>(dirty_x) * 4u;
        impl_->d3d_context->UpdateSubresource(backbuffer.Get(), 0, &box, src, stride, 0);

        RECT dirty_rect{
            static_cast<LONG>(dirty_x), static_cast<LONG>(dirty_y),
            static_cast<LONG>(dirty_x + dirty_w), static_cast<LONG>(dirty_y + dirty_h)
        };
        DXGI_PRESENT_PARAMETERS params{};
        params.DirtyRectsCount = 1;
        params.pDirtyRects = &dirty_rect;
        HRESULT hr = entry.swap_chain->Present1(0, 0, &params);
        if (SUCCEEDED(hr)) {
            entry.frames_presented++;
            return true;
        }
        return false;
    }

    D3D11_BOX box{0, 0, 0, width, height, 1};
    impl_->d3d_context->UpdateSubresource(backbuffer.Get(), 0, &box, bgra_pixels, stride, 0);
    HRESULT hr = entry.swap_chain->Present(0, 0);
    if (SUCCEEDED(hr)) {
        entry.frames_presented++;
        return true;
    }
    return false;
}

RootlessCompositor::PerfMetrics RootlessCompositor::benchmark_present(uint32_t width, uint32_t height,
                                                                      uint32_t frame_count,
                                                                      bool dirty_rect_only) {
    PerfMetrics m{};
    if (!impl_->running.load() || frame_count == 0) return m;

    const uint64_t bench_wid = 88888;
    proto::WindowDescriptor desc{};
    desc.window_id = bench_wid;
    desc.pid = GetCurrentProcessId();
    desc.bounds = {40, 40, static_cast<int32_t>(width), static_cast<int32_t>(height)};
    desc.visible = 1;
    create_or_update_window(desc, "WSM DirectComposition Benchmark");
    Sleep(150);

    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4u, 0xCC);
    std::vector<double> samples_us;
    samples_us.reserve(frame_count);

    // Warmup frame
    present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data());

    auto t_start = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < frame_count; ++i) {
        auto t0 = std::chrono::steady_clock::now();
        if (dirty_rect_only) {
            present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data(), 64, 64, 128, 64);
        } else {
            present_bgra_frame(bench_wid, width, height, width * 4u, pixels.data());
        }
        auto t1 = std::chrono::steady_clock::now();
        samples_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    auto t_end = std::chrono::steady_clock::now();

    destroy_window(bench_wid);
    Sleep(50);

    std::sort(samples_us.begin(), samples_us.end());
    double sum = 0.0;
    for (double v : samples_us) sum += v;
    double total_sec = std::chrono::duration<double>(t_end - t_start).count();

    m.frames = samples_us.size();
    m.avg_us = sum / static_cast<double>(samples_us.size());
    m.p50_us = samples_us[samples_us.size() / 2];
    m.p99_us = samples_us[(samples_us.size() * 99) / 100];
    m.fps = total_sec > 0.0 ? static_cast<double>(m.frames) / total_sec : 0.0;
    return m;
}

bool RootlessCompositor::set_window_identity(uint64_t window_id, const std::string& app_user_model_id,
                                             const std::string& icon_path, const std::string& relaunch_command,
                                             const std::string& display_name) {
    HWND hwnd = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
        auto it = impl_->windows.find(window_id);
        if (it == impl_->windows.end()) return false;
        hwnd = it->second->hwnd;
    }
    if (!hwnd) return false;
    if (!app_user_model_id.empty()) {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IPropertyStore* props = nullptr;
        if (SUCCEEDED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&props)))) {
            PROPVARIANT pv;
            // The relaunch properties go first, all three together, then the ID they belong to.
            // Without the app's own icon the relaunch command's program (wsmlaunch.exe, WSM's icon) stands
            // in: a window with no relaunch command pins wsmd.exe itself to the taskbar (#202).
            std::string relaunch_icon = icon_path.empty() ? std::string() : icon_path + ",0";
            if (relaunch_icon.empty() && relaunch_command.size() > 2 && relaunch_command[0] == '"') {
                const size_t end = relaunch_command.find('"', 1);
                if (end != std::string::npos) relaunch_icon = relaunch_command.substr(1, end - 1) + ",0";
            }
            if (!relaunch_command.empty() && !display_name.empty() && !relaunch_icon.empty()) {
                auto set = [&](const PROPERTYKEY& key, const std::string& value) {
                    PROPVARIANT v;
                    std::wstring w = utf8_to_wide(value);
                    if (SUCCEEDED(InitPropVariantFromString(w.c_str(), &v))) {
                        props->SetValue(key, v);
                        PropVariantClear(&v);
                    }
                };
                set(PKEY_AppUserModel_RelaunchCommand, relaunch_command);
                set(PKEY_AppUserModel_RelaunchDisplayNameResource, display_name);
                set(PKEY_AppUserModel_RelaunchIconResource, relaunch_icon);
            }
            std::wstring id = utf8_to_wide(app_user_model_id);
            if (SUCCEEDED(InitPropVariantFromString(id.c_str(), &pv))) {
                props->SetValue(PKEY_AppUserModel_ID, pv);
                PropVariantClear(&pv);
            }
            props->Release();
        }
    }
    if (!icon_path.empty()) {
        std::wstring ip = utf8_to_wide(icon_path);
        auto big = static_cast<HICON>(LoadImageW(nullptr, ip.c_str(), IMAGE_ICON, 32, 32, LR_LOADFROMFILE));
        auto little = static_cast<HICON>(LoadImageW(nullptr, ip.c_str(), IMAGE_ICON, 16, 16, LR_LOADFROMFILE));
        if (big) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big));
        if (little) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(little));
    }
    return true;
}

std::vector<WindowSummary> RootlessCompositor::list_windows() const {
    std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
    std::vector<WindowSummary> out;
    out.reserve(impl_->windows.size());
    for (const auto& [id, e] : impl_->windows) {
        WindowSummary s{};
        s.window_id = e->window_id;
        s.pid = e->pid;
        s.title = e->title;
        s.x = e->bounds.x;
        s.y = e->bounds.y;
        s.width = e->bounds.width;
        s.height = e->bounds.height;
        s.visible = e->visible;
        s.focused = e->focused;
        s.frames_presented = e->frames_presented;
        out.push_back(std::move(s));
    }
    return out;
}

} // namespace wsm::compositor
