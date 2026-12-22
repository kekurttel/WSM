// WsmManager on Linux: starts wsmd when it isn't running and shows WSM's pages in a window of its
// own (platform/webview.hpp). The Windows program is wsm_manager_launcher.cpp; both answer the same
// messages of the pages.
#include "wsm/event_log.hpp"
#include "wsm/paths.hpp"
#include "wsm/platform/dialogs.hpp"
#include "wsm/platform/dirs.hpp"
#include "wsm/platform/process.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"
#include "wsm/platform/webview.hpp"
#include "wsm/runtime_password.hpp"
#include "wsm/service_port.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;
using wsm::core::np;

std::function<void(std::string)> g_run_script;
std::atomic<bool> g_password_busy{false};
std::atomic<bool> g_changing{false};
std::thread g_password_work;   // the last one started; g_password_busy keeps it alone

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

void send_password_result(const char* action, bool ok, const std::string& value) {
    if (!g_run_script) return;
    const bool password = ok && std::strcmp(action, "get") == 0;
    g_run_script("window.__wsmReceive?.({\"type\":\"runtimePassword\",\"action\":" + json_string(action) + ",\"ok\":" +
                 (ok ? "true" : "false") + (password ? ",\"password\":" : ",\"message\":") + json_string(value) + "})");
}

// Wakes (resumes or boots) the macOS runtime through wsmd, so a password change never fails only
// because the runtime was paused while idle. Waits for wsmd's answer, at most ~3 minutes.
void wake_runtime() {
    using namespace wsm::platform;
    const Socket s = connect_loopback(wsm::runtime::service_port(), 180000);
    if (s == kInvalidSocket) return;
    static constexpr char req[] =
        "POST /api/vm/start HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    if (send_all(s, req, sizeof(req) - 1)) {
        char buf[512];
        while (recv_some(s, buf, sizeof(buf)) > 0) {}
    }
    close_socket(s);
}

void start_password_work(std::function<void()> work) {
    if (g_password_work.joinable()) g_password_work.join();   // it has cleared g_password_busy: it is ending
    g_password_work = std::thread(std::move(work));
}

// The pages' messages; the same ones as on Windows. The password goes through this process and not
// through the HTTP service, which every program of this PC can reach.
void on_message(const std::string& message) {
    const std::string root = wsm::core::resolve_wsm_root();
    if (message == "runtime-password:capabilities") {
        send_password_result("capabilities", true, "");
        return;
    }
    if (message == "runtime-password:get") {
        if (!wsm::runtime::runtime_password_pending(root)) {
            std::string password, error;
            const bool ok = !g_password_busy && wsm::runtime::read_runtime_password(root, password, error);
            if (g_password_busy) error = "A password change is in progress.";
            send_password_result("get", ok, ok ? password : error);
            return;
        }
        // An earlier change was interrupted: ask macOS which password it accepts before showing one
        // (off the window's thread; needs SSH).
        if (g_password_busy.exchange(true)) { send_password_result("get", false, "A password change is in progress."); return; }
        start_password_work([root] {
            std::string password, error;
            bool ok = false;
            try {
                wake_runtime();
                ok = wsm::runtime::reconcile_runtime_password(root, error) && wsm::runtime::read_runtime_password(root, password, error);
            } catch (...) { error = "Password is unavailable."; }
            g_password_busy = false;
            send_password_result("get", ok, ok ? password : error);
        });
        return;
    }
    const std::string prefix = "runtime-password:set:";
    if (message.rfind(prefix, 0) != 0) return;
    const std::string password = message.substr(prefix.size());
    for (const char c : password)
        if (c < 32 || c > 126) { send_password_result("set", false, "Use standard printable characters without line breaks."); return; }
    if (g_password_busy.exchange(true)) { send_password_result("set", false, "A password change is already in progress."); return; }
    g_changing = true;
    start_password_work([root, password] {
        std::string error;
        bool ok = false;
        try {
            wake_runtime();
            ok = wsm::runtime::change_runtime_password(root, password, error);
        } catch (...) {
            error = "The password change stopped unexpectedly. Check the runtime and any pending password file before retrying.";
        }
        g_changing = false;
        g_password_busy = false;
        send_password_result("set", ok, error);
    });
}

fs::path wsmd_path() {
    return wsm::platform::executable_path().parent_path() / "wsmd";
}

std::string systemctl(std::vector<std::string> args) {
    wsm::platform::RunOptions o;
    o.spawn.argv = {"systemctl", "--user"};
    o.spawn.argv.insert(o.spawn.argv.end(), args.begin(), args.end());
    o.timeout_ms = 5000;
    const auto r = wsm::platform::run(o);
    return r.started && r.code == 0 ? r.output : std::string();
}

// Whether systemd runs this very wsmd, in this desktop session: a build in a folder of its own, a
// WSM_ROOT of this terminal's or a session systemd wasn't told of starts wsmd itself instead.
bool start_unit() {
    for (const char* own : {"WSM_ROOT", "WSM_SHARE_DIR", "WSM_PORT"})
        if (!wsm::platform::env(own).empty()) return false;
    const std::string exec = systemctl({"show", "wsm.service", "--property=ExecStart"});
    const auto at = exec.find("path=");
    if (at == std::string::npos) return false;
    const std::string program = exec.substr(at + 5, exec.find(" ;", at) - at - 5);
    std::error_code ec;
    if (!fs::equivalent(program, wsmd_path(), ec)) return false;
    const std::string session = "\n" + systemctl({"show-environment"});
    const char* name = wsm::platform::env("WAYLAND_DISPLAY").empty() ? "DISPLAY" : "WAYLAND_DISPLAY";
    if (session.find(std::string("\n") + name + "=" + wsm::platform::env(name) + "\n") == std::string::npos) return false;
    wsm::platform::RunOptions o;
    o.spawn.argv = {"systemctl", "--user", "--no-block", "start", "wsm.service"};
    o.timeout_ms = 5000;
    const auto r = wsm::platform::run(o);
    return r.started && r.code == 0;
}

bool start_detached() {
    wsm::platform::SpawnOptions o;
    o.argv = {wsmd_path().string()};
    o.cwd = wsm::platform::home_dir().string();
    o.owned = false;
    o.die_with_parent = false;
    o.new_session = true;
    std::string error;
    if (wsm::platform::Process::spawn(o, &error)) return true;
    wsm::core::log_event(wsm::core::resolve_wsm_root(), wsm::core::LogLevel::Error, "window", "wsmd couldn't be started: " + error);
    return false;
}

// False only when wsmd can't run because another program holds its port; the user has been told.
bool ensure_wsmd_running() {
    if (wsm::runtime::service_listening()) return true;
    if (!start_unit()) start_detached();
    for (int i = 0; i < 40; ++i) {
        wsm::platform::sleep_ms(80);
        if (wsm::runtime::service_listening()) return true;
    }
    const std::string conflict = wsm::runtime::port_conflict_message();
    if (conflict.empty()) return true;   // still starting: the window tries again for a minute
    wsm::platform::show_message("WSM", conflict, true);
    return false;
}

// The window's own data (the chosen language, its size). A WSM folder that can't be written to (a
// read-only portable copy) keeps none, so then it goes to the user's own cache folder.
std::string profile_dir(const std::string& root) {
    const std::string own = root + np("\\cache\\webkit");
    std::error_code ec;
    fs::create_directories(own, ec);
    if (!ec && ::access(own.c_str(), W_OK) == 0) return own;
    return (wsm::platform::cache_dir() / "webkit").string();
}

} // namespace

int main(int argc, char** argv) {
    bool settings = false;
    for (int i = 1; i < argc; ++i) settings |= std::strcmp(argv[i], "--settings") == 0;

    if (!ensure_wsmd_running()) return 1;

    const std::string root = wsm::core::resolve_wsm_root();
    std::error_code ec;
    const bool ready = fs::exists(root + np("\\runtime\\config\\runtime-ready.json"), ec);
    wsm::platform::WebViewOptions options;
    options.width = 1280;
    options.height = 820;
    options.allowed_origin = "http://127.0.0.1:" + std::to_string(wsm::runtime::service_port());
    options.url = options.allowed_origin + (ready ? "/" : "/setup") + (ready && settings ? "#settings" : "");
    options.profile_dir = profile_dir(root);
    const int code = wsm::platform::run_webview(options, [](std::function<void(std::string)> run) { g_run_script = std::move(run); }, on_message);

    // A password change under way ends first, so WSM and macOS never keep different ones; reading
    // it doesn't need to.
    if (g_password_work.joinable()) {
        if (g_changing) g_password_work.join();
        else g_password_work.detach();
    }
    std::fflush(nullptr);
    ::_exit(code);   // a detached reader may still use what exit() would take down
}
