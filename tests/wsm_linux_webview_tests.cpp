// WSM Manager's window on Linux: which addresses it follows, how host text reaches the page, and
// (in a nested headless compositor on a private bus) a page talking to it both ways.
// The source is included, so its internal functions can be called.
#include "../src/wsm-platform/linux/webview.cpp"

#include "wsm/platform/process.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

namespace wp = wsm::platform;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

static void pure_tests(const fs::path& dir) {
    const std::string o = "http://127.0.0.1:17421";
    CHECK(wp::in_origin(o, o));
    CHECK(wp::in_origin(o + "/", o + "/"));
    CHECK(wp::in_origin(o + "/setup#done", o));
    CHECK(!wp::in_origin("http://127.0.0.1:174210/", o));
    CHECK(!wp::in_origin("http://127.0.0.1:17421@example.com/", o));
    CHECK(!wp::in_origin("https://127.0.0.1:17421/", o));
    CHECK(!wp::in_origin("", o));
    CHECK(!wp::in_origin("http://example.com/", ""));
    CHECK(wp::opens_outside("https://www.apple.com/legal/sla/"));
    CHECK(!wp::opens_outside("file:///etc/passwd"));
    CHECK(!wp::opens_outside("javascript:alert(1)"));
    CHECK(wp::json_string("a\"b\\c\n\x01") == "\"a\\\"b\\\\c\\u000a\\u0001\"");

    std::ofstream(dir / "report.zip") << "x";
    CHECK(wp::free_name(dir, "report.zip") == dir / "report (1).zip");
    CHECK(wp::free_name(dir, "../../etc/new.txt") == dir / "new.txt");
    CHECK(wp::free_name(dir, "..") == dir / "download");

    const std::string file = (dir / "window.ini").string();
    CHECK(wp::read_state(file, 1280, 820).width == 1280);
    wp::write_state(file, {1000, 700, true, 1.25});
    const auto s = wp::read_state(file, 1280, 820);
    CHECK(s.width == 1000 && s.height == 700 && s.maximized && s.zoom == 1.25);
    wp::write_state(file, {3, 700, false, 99});
    const auto bad = wp::read_state(file, 1280, 820);
    CHECK(bad.width == 1280 && bad.height == 820 && bad.zoom == 1.0);
}

// Serves one page: it says hello, answers the host's message, then tries to leave.
static constexpr const char* kPage = R"HTML(<!DOCTYPE html><meta charset="utf-8"><title>t</title><body><script>
const w = window.chrome.webview;
w.addEventListener("message", (e) => {
  if (e.data.step === 1) { w.postMessage("echo:" + e.data.text); setTimeout(() => { location.href = "http://127.0.0.1:9/elsewhere"; }, 50);
    setTimeout(() => w.postMessage("still:" + location.pathname), 700); }
});
w.postMessage({ not: "a string" });
try { window.chrome = 1; } catch {}
w.postMessage("hello:" + (typeof window.chrome.webview.postMessage));
</script></body>)HTML";

static int window_test(const fs::path& dir) {
    const wp::Socket listener = wp::listen_loopback(0);
    const uint16_t port = wp::local_port(listener);
    std::thread([listener] {
        for (;;) {
            const wp::Socket s = wp::accept_socket(listener);
            if (s == wp::kInvalidSocket) return;
            char buf[4096];
            wp::recv_some(s, buf, sizeof(buf));
            const std::string body = kPage;
            const std::string r = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
                                  std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            wp::send_all(s, r.data(), r.size());
            wp::close_socket(s);
        }
    }).detach();

    std::vector<std::string> got;
    std::function<void(std::string)> run;
    wp::WebViewOptions o;
    o.allowed_origin = "http://127.0.0.1:" + std::to_string(port);
    o.url = o.allowed_origin + "/page";
    o.profile_dir = (dir / "profile").string();
    const auto quit = [] {
        g_idle_add([](gpointer) -> gboolean {
            GtkWindow* w = gtk_application_get_active_window(GTK_APPLICATION(g_application_get_default()));
            if (w) gtk_window_close(w); else g_application_quit(g_application_get_default());
            return G_SOURCE_REMOVE;
        }, nullptr);
    };
    std::atomic<bool> done{false};
    std::thread watchdog([&] {
        for (int i = 0; i < 600 && !done; ++i) wp::sleep_ms(100);
        if (!done) { std::fprintf(stderr, "the window didn't answer in a minute\n"); std::_Exit(1); }
    });
    const int code = wp::run_webview(o, [&](auto f) { run = std::move(f); }, [&](std::string m) {
        got.push_back(m);
        std::printf("page: %s\n", m.c_str());
        std::fflush(stdout);
        if (m.rfind("hello:", 0) == 0)   // from another thread, as the password work answers
            std::thread([&] { run("window.__wsmReceive({step:1,text:\"\\u011f\\\"x\"})"); }).detach();
        if (m.rfind("still:", 0) == 0) quit();
    });
    done = true;
    watchdog.join();
    CHECK(code == 0);
    CHECK(got.size() == 3);
    CHECK(got.size() > 0 && got[0] == "hello:function");
    CHECK(got.size() > 1 && got[1] == "echo:\xC4\x9F\"x");
    CHECK(got.size() > 2 && got[2] == "still:/page");   // another address isn't followed
    CHECK(fs::exists(dir / "profile" / "window.ini"));
    run("1");   // after the window closed: ignored
    return failures ? 1 : 0;
}

static bool works(std::vector<std::string> argv) {
    wp::RunOptions o;
    o.spawn.argv = std::move(argv);
    o.timeout_ms = 10000;
    const auto r = wp::run(o);
    return r.started && r.code == 0;
}

int main(int argc, char** argv) {
    if (argc > 2 && std::string(argv[1]) == "--window") return window_test(argv[2]);
    std::string pattern = (fs::temp_directory_path() / "wsm-webview-XXXXXX").string();
    if (!mkdtemp(pattern.data())) return 1;
    const fs::path dir = pattern;
    pure_tests(dir);

    // The window needs a compositor, a bus and the sandbox of WebKit's processes (bubblewrap, which
    // many containers refuse).
    int result = failures ? 1 : 0;
    if (!result) {
        if (!works({"weston", "--version"}) || !works({"dbus-run-session", "--", "true"}) ||
            !works({"bwrap", "--unshare-all", "--ro-bind", "/", "/", "true"})) {
            std::printf("window test skipped: weston, dbus-run-session or bubblewrap can't run here\n");
            result = 77;
        } else {
            const fs::path runtime = dir / "run";
            fs::create_directories(runtime);
            fs::permissions(runtime, fs::perms::owner_all);
            for (const char* name : {"HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "WSM_ROOT"})
                wp::set_env(name, (dir / "home").string());
            fs::create_directories(dir / "home");
            wp::set_env("XDG_RUNTIME_DIR", runtime.string());
            unsetenv("DISPLAY");
            wp::SpawnOptions w;
            w.argv = {"weston", "--backend=headless", "--socket=wsm-test", "--idle-time=0", "--no-config"};
            wp::Process weston = wp::Process::spawn(w);
            for (int i = 0; i < 100 && !fs::exists(runtime / "wsm-test"); ++i) wp::sleep_ms(50);
            wp::RunOptions o;
            o.spawn.argv = {"dbus-run-session", "--", wp::executable_path().string(), "--window", dir.string()};
            o.spawn.env = {{"WAYLAND_DISPLAY", "wsm-test"}, {"GDK_BACKEND", "wayland"}, {"GSETTINGS_BACKEND", "memory"},
                           {"GTK_USE_PORTAL", "0"}, {"GDK_DEBUG", "no-portals"}, {"GTK_A11Y", "none"}, {"WAYLAND_DEBUG", ""}};
            o.timeout_ms = 90000;
            const auto r = wp::run(o);
            std::fputs(r.output.c_str(), stdout);
            if (!r.started || r.code != 0) { std::fprintf(stderr, "window test failed (exit %d)\n", r.code); result = 1; }
            weston.terminate();
            weston.wait(3000);
        }
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (!result) std::puts("wsm_linux_webview_tests: all passed");
    return result;
}
