// WSM Manager's window on Linux: GTK 4 with WebKitGTK 6, showing the pages wsmd serves.
//
// The pages were written for WebView2 and talk to their window through window.chrome.webview. A
// small script gives them the same object here, so the pages are the same on both hosts.
#include "wsm/platform/webview.hpp"

#include "wsm/event_log.hpp"
#include "wsm/paths.hpp"
#include "wsm/platform/dirs.hpp"

#include <glib-unix.h>
#include <gtk/gtk.h>
#include <webkit/webkit.h>

#include <algorithm>
#include <csignal>
#include <filesystem>
#include <string>
#include <system_error>

namespace wsm::platform {
namespace {

// window.chrome.webview as the pages use it. Host messages arrive through __wsmReceive, which the
// page can't replace.
constexpr const char* kBridge = R"JS((() => {
  "use strict";
  const host = window.webkit?.messageHandlers?.wsm;
  if (!host) return;
  const listeners = new Set();
  const webview = Object.freeze({
    postMessage(message) { if (typeof message === "string") host.postMessage(message); },
    addEventListener(type, listener) { if (type === "message" && typeof listener === "function") listeners.add(listener); },
    removeEventListener(type, listener) { if (type === "message") listeners.delete(listener); },
  });
  Object.defineProperty(window, "chrome", { value: Object.freeze({ webview }) });
  Object.defineProperty(window, "__wsmReceive", { value: (data) => {
    for (const listener of [...listeners])
      try { listener.call(webview, { type: "message", data, source: webview }); } catch (e) { console.error(e); }
  } });
})();)JS";

constexpr int kMaxLoadFailures = 30;   // 2 s apart: a minute, as on Windows
constexpr int kMinWidth = 720, kMinHeight = 480;

// Is `uri` a page of the origin ("http://127.0.0.1:17421")? "http://127.0.0.1:174210/" and
// "http://127.0.0.1:17421@example.com/" are not.
bool in_origin(const std::string& uri, std::string origin) {
    while (!origin.empty() && origin.back() == '/') origin.pop_back();
    if (origin.empty() || uri.compare(0, origin.size(), origin) != 0) return false;
    return uri.size() == origin.size() || uri[origin.size()] == '/' || uri[origin.size()] == '?' || uri[origin.size()] == '#';
}

// Links the default programs may open; never file:, javascript: or a program's own scheme.
bool opens_outside(const std::string& uri) {
    for (const char* scheme : {"https://", "http://", "mailto:"})
        if (uri.rfind(scheme, 0) == 0) return true;
    return false;
}

std::string json_string(const std::string& value) {
    static const char* hex = "0123456789abcdef";
    std::string out = "\"";
    for (const char c : value) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (u < 0x20) { out += "\\u00"; out += hex[u >> 4]; out += hex[u & 15]; }
        else out += c;
    }
    return out + "\"";
}

// A name in `folder` that isn't taken: "report.zip", "report (1).zip" ... Only the file's own name
// counts, whatever path the server suggested.
std::filesystem::path free_name(const std::filesystem::path& folder, const std::string& suggested) {
    std::filesystem::path name = std::filesystem::path(suggested).filename();
    if (name.empty() || name == "." || name == "..") name = "download";
    std::error_code ec;
    std::filesystem::path path = folder / name;
    for (int i = 1; std::filesystem::exists(std::filesystem::symlink_status(path, ec)) && i < 1000; ++i)
        path = folder / (name.stem().string() + " (" + std::to_string(i) + ")" + name.extension().string());
    return path;
}

struct WindowState {
    int width = 0, height = 0;
    bool maximized = false;
    double zoom = 1.0;
};

WindowState read_state(const std::string& file, int width, int height) {
    WindowState s{width, height, false, 1.0};
    GKeyFile* f = g_key_file_new();
    if (g_key_file_load_from_file(f, file.c_str(), G_KEY_FILE_NONE, nullptr)) {
        const int w = g_key_file_get_integer(f, "window", "width", nullptr);
        const int h = g_key_file_get_integer(f, "window", "height", nullptr);
        if (w >= kMinWidth && h >= kMinHeight && w <= 16384 && h <= 16384) { s.width = w; s.height = h; }
        s.maximized = g_key_file_get_boolean(f, "window", "maximized", nullptr);
        const double zoom = g_key_file_get_double(f, "window", "zoom", nullptr);
        if (zoom >= 0.5 && zoom <= 3.0) s.zoom = zoom;
    }
    g_key_file_unref(f);
    return s;
}

void write_state(const std::string& file, const WindowState& s) {
    GKeyFile* f = g_key_file_new();
    g_key_file_set_integer(f, "window", "width", s.width);
    g_key_file_set_integer(f, "window", "height", s.height);
    g_key_file_set_boolean(f, "window", "maximized", s.maximized);
    g_key_file_set_double(f, "window", "zoom", s.zoom);
    g_key_file_save_to_file(f, file.c_str(), nullptr);
    g_key_file_unref(f);
}

// WebKit's DMA-BUF renderer shows an empty window with NVIDIA's own driver on many Wayland
// desktops. Its other renderer works there. Read before GTK starts, and the user's own choice in
// the variable stays.
void choose_renderer() {
    std::error_code ec;
    if (!g_getenv("WEBKIT_DISABLE_DMABUF_RENDERER") && std::filesystem::exists("/proc/driver/nvidia/version", ec))
        g_setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", FALSE);
}

struct App {
    const WebViewOptions& options;
    const std::function<void(std::function<void(std::string)>)>& on_ready;
    const std::function<void(std::string)>& on_message;
    std::string state_file;
    std::string url;
    WindowState state;
    GtkApplication* app = nullptr;
    GtkWindow* window = nullptr;
    GtkWidget* waiting = nullptr;      // "Starting WSM…" until a page is there
    WebKitWebView* view = nullptr;     // null once the window is closed
    guint retry = 0;
    int load_failures = 0;
    int crashes = 0;
    bool told = false;
    bool failed = false;               // of the load that is ending
};
// The page of the one window; GTK's thread only. A script queued by another thread finds null
// after the window closed.
WebKitWebView* g_view = nullptr;

void run_script(const std::string& script) {
    if (g_view)
        webkit_web_view_evaluate_javascript(g_view, script.c_str(), static_cast<gssize>(script.size()),
                                            nullptr, nullptr, nullptr, nullptr, nullptr);
}

void run_script_from_any_thread(std::string script) {
    g_idle_add_full(G_PRIORITY_DEFAULT, [](gpointer p) -> gboolean { run_script(*static_cast<std::string*>(p)); return G_SOURCE_REMOVE; },
                    new std::string(std::move(script)), [](gpointer p) { delete static_cast<std::string*>(p); });
}

// Said once; the window stays open. `detail` is WebKit's own words, for a report.
void tell_problem(App& a, const char* what, const std::string& detail) {
    if (a.told) return;
    a.told = true;
    wsm::core::log_event(wsm::core::resolve_wsm_root(), wsm::core::LogLevel::Error, "window", std::string(what) + " (" + detail + ")");
    GtkAlertDialog* dialog = gtk_alert_dialog_new("%s", what);
    gtk_alert_dialog_set_detail(dialog, (detail + "\n\nClose WSM and open it again. If the window stays empty, run "
        "\"systemctl --user status wsm\" or wsmd in a terminal, and add WSM's diagnostics (in the tray icon's menu) to a report.").c_str());
    gtk_alert_dialog_show(dialog, a.window);
    g_object_unref(dialog);
}

void open_outside(App& a, const std::string& uri) {
    if (!opens_outside(uri)) return;
    GtkUriLauncher* launcher = gtk_uri_launcher_new(uri.c_str());
    gtk_uri_launcher_launch(launcher, a.window, nullptr, nullptr, nullptr);
    g_object_unref(launcher);
}

void load_again(App& a, guint after_ms) {
    if (a.retry) g_source_remove(a.retry);
    a.retry = g_timeout_add(after_ms, [](gpointer p) -> gboolean {
        auto& s = *static_cast<App*>(p);
        s.retry = 0;
        if (s.view) webkit_web_view_load_uri(s.view, s.url.c_str());
        return G_SOURCE_REMOVE;
    }, &a);
}

gboolean on_load_failed(WebKitWebView*, WebKitLoadEvent, const char*, GError* error, gpointer p) {
    auto& a = *static_cast<App*>(p);
    if (g_error_matches(error, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED) ||
        g_error_matches(error, WEBKIT_POLICY_ERROR, WEBKIT_POLICY_ERROR_FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE)) return TRUE;
    // wsmd may still be starting (or was just restarted): try again for a minute instead of
    // leaving an empty window.
    a.failed = true;
    gtk_widget_set_visible(a.waiting, TRUE);
    if (++a.load_failures <= kMaxLoadFailures) load_again(a, 2000);
    else tell_problem(a, "WSM's service didn't answer, so its window has nothing to show.", error->message);
    return TRUE;   // no error page of WebKit's
}

void on_load_changed(WebKitWebView*, WebKitLoadEvent event, gpointer p) {
    auto& a = *static_cast<App*>(p);
    if (event == WEBKIT_LOAD_STARTED) a.failed = false;
    if (event != WEBKIT_LOAD_FINISHED || a.failed) return;
    a.load_failures = 0;
    gtk_widget_set_visible(a.waiting, FALSE);
    gtk_widget_grab_focus(GTK_WIDGET(a.view));   // a screen reader reads the page at once (#187)
}

// The page's own process can end (a graphics driver reset, low memory): load it again rather than
// stay empty, but not for ever.
void on_process_ended(WebKitWebView*, WebKitWebProcessTerminationReason reason, gpointer p) {
    auto& a = *static_cast<App*>(p);
    if (reason == WEBKIT_WEB_PROCESS_TERMINATED_BY_API) return;
    if (++a.crashes <= 5) load_again(a, 1000);
    else tell_problem(a, "The part of WSM that draws its window keeps stopping.",
                      reason == WEBKIT_WEB_PROCESS_EXCEEDED_MEMORY_LIMIT ? "web process: out of memory" : "web process: crashed");
}

gboolean on_decide_policy(WebKitWebView* view, WebKitPolicyDecision* decision, WebKitPolicyDecisionType type, gpointer p) {
    auto& a = *static_cast<App*>(p);
    if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) {
        if (webkit_response_policy_decision_is_mime_type_supported(WEBKIT_RESPONSE_POLICY_DECISION(decision))) return FALSE;
        webkit_policy_decision_download(decision);
        return TRUE;
    }
    WebKitNavigationAction* action = webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
    const char* raw = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
    const std::string uri = raw ? raw : "";
    const bool own = in_origin(uri, a.options.allowed_origin);
    if (own && type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) { webkit_policy_decision_use(decision); return TRUE; }
    webkit_policy_decision_ignore(decision);
    // Only a link the user clicked opens elsewhere, never a script: one the host ran counts as the
    // user's gesture for WebKit too.
    if (own) webkit_web_view_load_uri(view, uri.c_str());
    else if (webkit_navigation_action_get_navigation_type(action) == WEBKIT_NAVIGATION_TYPE_LINK_CLICKED &&
             webkit_navigation_action_is_user_gesture(action)) open_outside(a, uri);
    return TRUE;
}

void on_script_message(WebKitUserContentManager*, JSCValue* value, gpointer p) {
    auto& a = *static_cast<App*>(p);
    const char* page = a.view ? webkit_web_view_get_uri(a.view) : nullptr;
    if (!a.on_message || !page || !in_origin(page, a.options.allowed_origin) || !jsc_value_is_string(value)) return;
    char* text = jsc_value_to_string(value);
    a.on_message(text ? text : "");
    g_free(text);
}

gboolean on_download_destination(WebKitDownload* download, char* suggested, gpointer) {
    const auto folder = user_dir("DOWNLOAD");
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    webkit_download_set_destination(download, free_name(folder, suggested ? suggested : "").c_str());
    return TRUE;
}

void on_download(WebKitNetworkSession*, WebKitDownload* download, gpointer p) {
    g_signal_connect(download, "decide-destination", G_CALLBACK(on_download_destination), nullptr);
    g_signal_connect(download, "finished", G_CALLBACK(+[](WebKitDownload* d, gpointer app) {
        const char* path = webkit_download_get_destination(d);
        if (!path || webkit_download_get_estimated_progress(d) < 1.0) return;   // "finished" follows "failed" too
        GNotification* note = g_notification_new("Download finished");
        g_notification_set_body(note, path);
        g_application_send_notification(G_APPLICATION(static_cast<App*>(app)->app), nullptr, note);
        g_object_unref(note);
    }), p);
}

// A web page never sees where a dropped file is, so the window takes files itself and gives the
// page their paths, as the WebView2 window does.
gboolean on_drop(GtkDropTarget*, const GValue* value, double, double, gpointer) {
    run_script("document.body?.classList.remove('dropping')");
    if (!G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST)) return FALSE;
    bool any = false;
    GSList* files = gdk_file_list_get_files(static_cast<GdkFileList*>(g_value_get_boxed(value)));
    for (GSList* l = files; l; l = l->next) {
        char* path = g_file_get_path(G_FILE(l->data));
        if (path && g_utf8_validate(path, -1, nullptr)) {
            run_script("window.__wsmReceive?.({\"installPath\":" + json_string(path) + "})");
            any = true;
        }
        g_free(path);
    }
    g_slist_free(files);
    return any;
}

void add_drop(GtkWidget* over, GtkWidget* view) {
    // WebKit's own drop handling would give the page files without paths, before this one.
    GListModel* controllers = gtk_widget_observe_controllers(view);
    for (guint i = 0; i < g_list_model_get_n_items(controllers); ++i) {
        auto* c = static_cast<GtkEventController*>(g_list_model_get_item(controllers, i));
        if (GTK_IS_DROP_TARGET_ASYNC(c) || GTK_IS_DROP_TARGET(c)) gtk_event_controller_set_propagation_phase(c, GTK_PHASE_NONE);
        g_object_unref(c);
    }
    g_object_unref(controllers);
    GtkDropTarget* target = gtk_drop_target_new(GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
    g_signal_connect(target, "enter", G_CALLBACK(+[](GtkDropTarget*, double, double, gpointer) -> GdkDragAction {
        run_script("document.body?.classList.add('dropping')");
        return GDK_ACTION_COPY;
    }), nullptr);
    g_signal_connect(target, "leave", G_CALLBACK(+[](GtkDropTarget*, gpointer) {
        run_script("document.body?.classList.remove('dropping')");
    }), nullptr);
    g_signal_connect(target, "drop", G_CALLBACK(on_drop), nullptr);
    gtk_widget_add_controller(over, GTK_EVENT_CONTROLLER(target));
}

void set_zoom(App& a, double zoom) {
    a.state.zoom = std::clamp(zoom, 0.5, 3.0);
    if (a.view) webkit_web_view_set_zoom_level(a.view, a.state.zoom);
}

gboolean on_key(GtkEventControllerKey*, guint key, guint, GdkModifierType mods, gpointer p) {
    auto& a = *static_cast<App*>(p);
    if ((mods & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK)) != GDK_CONTROL_MASK) return FALSE;
    switch (key) {
        case GDK_KEY_plus: case GDK_KEY_equal: case GDK_KEY_KP_Add: set_zoom(a, a.state.zoom + 0.1); return TRUE;
        case GDK_KEY_minus: case GDK_KEY_KP_Subtract: set_zoom(a, a.state.zoom - 0.1); return TRUE;
        case GDK_KEY_0: case GDK_KEY_KP_0: set_zoom(a, 1.0); return TRUE;
        case GDK_KEY_w: case GDK_KEY_q: gtk_window_close(a.window); return TRUE;
        default: return FALSE;
    }
}

gboolean on_scroll(GtkEventControllerScroll* c, double, double dy, gpointer p) {
    auto& a = *static_cast<App*>(p);
    if (!(gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(c)) & GDK_CONTROL_MASK) || dy == 0) return FALSE;
    set_zoom(a, a.state.zoom - (dy > 0 ? 0.1 : -0.1));
    return TRUE;
}

gboolean on_close(GtkWindow* window, gpointer p) {
    auto& a = *static_cast<App*>(p);
    a.state.maximized = gtk_window_is_maximized(window);
    // The default size follows the window while it is neither maximized nor fullscreen.
    gtk_window_get_default_size(window, &a.state.width, &a.state.height);
    write_state(a.state_file, a.state);
    if (a.retry) g_source_remove(a.retry);
    a.retry = 0;
    g_view = a.view = nullptr;
    a.window = nullptr;
    a.waiting = nullptr;
    return FALSE;
}

void build_window(App& a) {
    a.state = read_state(a.state_file, a.options.width, a.options.height);

    // Dark from the first frame, title bar included: the pages are dark whatever the desktop is.
    GtkSettings* look = gtk_settings_get_default();
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(look), "gtk-interface-color-scheme"))   // GTK 4.20
        g_object_set(look, "gtk-interface-color-scheme", 2 /* GTK_INTERFACE_COLOR_SCHEME_DARK */, nullptr);
    else g_object_set(look, "gtk-application-prefer-dark-theme", TRUE, nullptr);
    GtkCssProvider* css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(css,
        "window.wsm, window.wsm headerbar { background: #10121a; color: #f3f5fb; box-shadow: none; }"
        "window.wsm .wsm-waiting { color: #a9b1c4; }");
    gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);

    a.window = GTK_WINDOW(gtk_application_window_new(a.app));
    gtk_widget_add_css_class(GTK_WIDGET(a.window), "wsm");
    gtk_window_set_title(a.window, a.options.title.c_str());
    gtk_window_set_icon_name(a.window, a.options.app_id.c_str());
    gtk_window_set_default_size(a.window, a.state.width, a.state.height);
    if (a.state.maximized) gtk_window_maximize(a.window);

    const std::string data = a.options.profile_dir + "/data", cache = a.options.profile_dir + "/cache";
    WebKitNetworkSession* session = webkit_network_session_new(data.c_str(), cache.c_str());
    g_signal_connect(session, "download-started", G_CALLBACK(on_download), &a);

    WebKitUserContentManager* content = webkit_user_content_manager_new();
    // No address list: WebKit's patterns know no ports, and the window stays on one origin anyway.
    WebKitUserScript* bridge = webkit_user_script_new(kBridge, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
                                                      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
    webkit_user_content_manager_add_script(content, bridge);
    webkit_user_script_unref(bridge);
    g_signal_connect(content, "script-message-received::wsm", G_CALLBACK(on_script_message), &a);
    webkit_user_content_manager_register_script_message_handler(content, "wsm", nullptr);

    WebKitSettings* settings = webkit_settings_new_with_settings(
        "enable-developer-extras", FALSE, "enable-back-forward-navigation-gestures", FALSE,
        "javascript-can-open-windows-automatically", FALSE, nullptr);
    a.view = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "network-session", session, "user-content-manager", content,
                                          "settings", settings, nullptr));
    g_object_unref(settings);
    g_object_unref(content);
    g_object_unref(session);
    g_view = a.view;

    const GdkRGBA dark{16 / 255.f, 18 / 255.f, 26 / 255.f, 1.f};
    webkit_web_view_set_background_color(a.view, &dark);
    webkit_web_view_set_zoom_level(a.view, a.state.zoom);
    g_signal_connect(a.view, "decide-policy", G_CALLBACK(on_decide_policy), &a);
    g_signal_connect(a.view, "load-failed", G_CALLBACK(on_load_failed), &a);
    g_signal_connect(a.view, "load-changed", G_CALLBACK(on_load_changed), &a);
    g_signal_connect(a.view, "web-process-terminated", G_CALLBACK(on_process_ended), &a);
    g_signal_connect(a.view, "context-menu", G_CALLBACK(+[](WebKitWebView*, WebKitContextMenu*, WebKitHitTestResult*, gpointer) -> gboolean { return TRUE; }), nullptr);

    GtkWidget* overlay = gtk_overlay_new();
    gtk_widget_set_size_request(overlay, kMinWidth, kMinHeight);
    gtk_overlay_set_child(GTK_OVERLAY(overlay), GTK_WIDGET(a.view));
    a.waiting = gtk_label_new("Starting WSM…");
    gtk_widget_add_css_class(a.waiting, "wsm-waiting");
    gtk_widget_set_can_target(a.waiting, FALSE);
    gtk_widget_set_halign(a.waiting, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(a.waiting, GTK_ALIGN_CENTER);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), a.waiting);
    add_drop(overlay, GTK_WIDGET(a.view));
    gtk_window_set_child(a.window, overlay);

    GtkEventController* keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), &a);
    gtk_widget_add_controller(GTK_WIDGET(a.window), keys);
    GtkEventController* wheel = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    gtk_event_controller_set_propagation_phase(wheel, GTK_PHASE_CAPTURE);
    g_signal_connect(wheel, "scroll", G_CALLBACK(on_scroll), &a);
    gtk_widget_add_controller(GTK_WIDGET(a.window), wheel);
    g_signal_connect(a.window, "close-request", G_CALLBACK(on_close), &a);

    if (a.on_ready) a.on_ready(run_script_from_any_thread);
    webkit_web_view_load_uri(a.view, a.url.c_str());
}

// The first start makes the window; a later one hands its address over here and ends, and the
// window comes to the front.
int on_command_line(GApplication*, GApplicationCommandLine* line, gpointer p) {
    auto& a = *static_cast<App*>(p);
    int argc = 0;
    char** argv = g_application_command_line_get_arguments(line, &argc);
    const std::string url = argc > 1 && argv[1] ? argv[1] : "";
    g_strfreev(argv);
    if (!a.window) {
        a.url = in_origin(url, a.options.allowed_origin) ? url : a.options.url;
        build_window(a);
    } else if (url.find('#') != std::string::npos && in_origin(url, a.options.allowed_origin)) {
        // A page reads its #part once, as it loads.
        run_script("location.href = " + json_string(url) + "; location.reload();");
    }
    gtk_window_present(a.window);
    return 0;
}

} // namespace

int run_webview(const WebViewOptions& options, std::function<void(std::function<void(std::string)>)> on_ready,
                std::function<void(std::string)> on_message) {
    choose_renderer();
    if (!gtk_init_check()) {
        g_printerr("WSM needs a Wayland or X11 desktop session to show its window.\n");
        return 1;
    }
    std::error_code ec;
    std::filesystem::create_directories(options.profile_dir, ec);
    App a{options, on_ready, on_message, options.profile_dir + "/window.ini", options.url, {}};
    a.app = gtk_application_new(options.app_id.c_str(), G_APPLICATION_HANDLES_COMMAND_LINE);
    g_signal_connect(a.app, "command-line", G_CALLBACK(on_command_line), &a);
    // wsmd closes the window so when WSM quits; it closes as from its own button.
    const guint term = g_unix_signal_add(SIGTERM, [](gpointer p) -> gboolean {
        auto& s = *static_cast<App*>(p);
        if (s.window) gtk_window_close(s.window);
        else g_application_quit(G_APPLICATION(s.app));
        return G_SOURCE_CONTINUE;
    }, &a);
    std::string program = options.title, url = options.url;
    char* argv[] = {program.data(), url.data(), nullptr};
    const int code = g_application_run(G_APPLICATION(a.app), 2, argv);
    g_source_remove(term);
    if (a.retry) g_source_remove(a.retry);
    g_view = nullptr;
    g_object_unref(a.app);
    return code;
}

} // namespace wsm::platform
