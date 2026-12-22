// The built wsmd, started in folders of the test's own without a desktop session, a session bus or
// the system bus, and asked over HTTP as the pages ask it.
#include "wsm/platform/process.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"

#include <signal.h>
#include <sys/stat.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

using namespace wsm::platform;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

// ---- just enough JSON to say whether a text is one valid value
struct Json {
    const std::string& s;
    size_t i = 0;
    void space() { while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i; }
    bool take(char c) { space(); if (i < s.size() && s[i] == c) { ++i; return true; } return false; }
    bool string() {
        if (!take('"')) return false;
        for (; i < s.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c == '"') { ++i; return true; }
            if (c < 0x20) return false;
            if (c == '\\' && (++i >= s.size() || std::string("\"\\/bfnrtu").find(s[i]) == std::string::npos)) return false;
        }
        return false;
    }
    bool value() {
        space();
        if (i >= s.size()) return false;
        if (s[i] == '"') return string();
        if (take('{')) {
            if (take('}')) return true;
            do { if (!string() || !take(':') || !value()) return false; } while (take(','));
            return take('}');
        }
        if (take('[')) {
            if (take(']')) return true;
            do { if (!value()) return false; } while (take(','));
            return take(']');
        }
        for (const char* word : {"true", "false", "null"})
            if (s.compare(i, std::string(word).size(), word) == 0) { i += std::string(word).size(); return true; }
        const size_t from = i;
        if (s[i] == '-') ++i;
        while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.' || s[i] == 'e' || s[i] == 'E' || s[i] == '+' || s[i] == '-')) ++i;
        return i > from && std::isdigit(static_cast<unsigned char>(s[i - 1]));
    }
    static bool valid(const std::string& text) {
        Json j{text};
        if (!j.value()) return false;
        j.space();
        return j.i == text.size();
    }
};

struct Answer { int status = 0; std::string body; };
static uint16_t g_port = 0;

static Answer ask(const std::string& method, const std::string& path, const std::string& body = {}, const std::string& headers = {},
                  const std::string& host = {}) {
    Answer a;
    const Socket s = connect_loopback(g_port, 20000);
    if (s == kInvalidSocket) return a;
    const std::string request = method + " " + path + " HTTP/1.1\r\nHost: " + (host.empty() ? "127.0.0.1:" + std::to_string(g_port) : host) +
                                "\r\n" + headers + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    send_all(s, request.data(), request.size());
    std::string all;
    char buf[8192];
    for (long n; (n = recv_some(s, buf, sizeof(buf))) > 0;) all.append(buf, static_cast<size_t>(n));
    close_socket(s);
    if (all.size() > 12) a.status = std::atoi(all.c_str() + 9);
    if (const auto end = all.find("\r\n\r\n"); end != std::string::npos) a.body = all.substr(end + 4);
    return a;
}

// WSM_PORT and the file share's port after it.
static uint16_t free_ports() {
    for (int i = 0; i < 50; ++i) {
        const Socket a = listen_loopback(0);
        const uint16_t port = local_port(a);
        const Socket b = port < 65000 ? listen_loopback(static_cast<uint16_t>(port + 1)) : kInvalidSocket;
        const bool ok = b != kInvalidSocket;
        close_socket(a);
        close_socket(b);
        if (ok) return port;
    }
    return 0;
}

static fs::path g_dir;
static Socket g_notify = kInvalidSocket;

static Process start_wsmd(const char* out_file) {
    SpawnOptions o;
    const std::string d = g_dir.string();
    o.argv = {"env", "-i", "PATH=" + env("PATH"), "LANG=C.UTF-8", "HOME=" + d + "/home", "XDG_CONFIG_HOME=" + d + "/config",
              "XDG_DATA_HOME=" + d + "/data", "XDG_CACHE_HOME=" + d + "/cache", "XDG_RUNTIME_DIR=" + d + "/run", "WSM_ROOT=" + d + "/root",
              "WSM_PORT=" + std::to_string(g_port), "NOTIFY_SOCKET=" + d + "/notify", "DBUS_SYSTEM_BUS_ADDRESS=unix:path=" + d + "/none",
              std::string(WSM_TEST_BIN_DIR) + "/wsmd"};
    o.cwd = d;
    o.out_file = d + "/" + out_file;
    o.merge_err = true;
    return Process::spawn(o);
}

static std::string next_notification(int timeout_ms) {
    if (wait_readable(g_notify, timeout_ms) <= 0) return {};
    char buf[512];
    const long n = recv_some(g_notify, buf, sizeof(buf));
    const std::string text = n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
    if (text.rfind("READY=1", 0) != 0 && text.rfind("STOPPING=1", 0) != 0) std::printf("notified: %s\n", text.c_str());
    return text;
}

static std::string wait_for_text(const fs::path& file, const std::string& what, int seconds) {
    std::string t;
    for (int i = 0; i < seconds * 10; ++i) {
        t = read_text(file.string());
        if (t.find(what) != std::string::npos) break;
        sleep_ms(100);
    }
    return t;
}

static void test_routes() {
    for (const char* path : {"/api/health", "/api/vm/status", "/api/setup/plan"}) {
        const Answer a = ask("GET", path);
        CHECK(a.status == 200 && a.body.find("\"platform\":\"linux\"") != std::string::npos);
    }
    for (const char* path : {
             "/api/health", "/api/vm/status", "/api/vm/log", "/api/vm/cmdline", "/api/setup/plan", "/api/setup/progress", "/api/setup/telemetry",
             "/api/provision/status", "/api/windows", "/api/apps", "/api/apps/install/status", "/api/system", "/api/system/storage", "/api/share",
             "/api/update/status", "/api/macos27/status", "/api/macos27/build", "/api/stream/status", "/api/stream/latency", "/api/stream/windows",
             "/api/settings/auto-start", "/api/settings/ui-scale", "/api/settings/idle-shutdown", "/api/settings/desktop-mode",
             "/api/settings/start-menu-folder", "/api/settings/resources", "/api/settings/display", "/api/settings/graphics"}) {
        const Answer a = ask("GET", path);
        const bool ok = a.status == 200 && Json::valid(a.body);
        if (!ok) std::printf("GET %s: %d %s\n", path, a.status, a.body.c_str());
        CHECK(ok);
        CHECK(a.body.find("\\\\runtime") == std::string::npos);   // a path that missed np()
    }
    const Answer usb = ask("GET", "/api/usb/devices");   // 503 where libusb isn't installed
    CHECK((usb.status == 200 || usb.status == 503) && Json::valid(usb.body));
    CHECK(ask("GET", "/api/nothing").status == 404);

    for (const char* page : {"/", "/setup"}) {
        const Answer a = ask("GET", page);
        CHECK(a.status == 200 && a.body.find("<html") != std::string::npos);
    }
    CHECK(ask("GET", "/ui/app.js").status == 200);
    CHECK(ask("GET", "/ui/wsm.png").body.compare(1, 3, "PNG") == 0);
    CHECK(ask("GET", "/ui/../../CMakeLists.txt").status == 404);
}

static void test_foreign_requests() {
    const std::string port = std::to_string(g_port);
    CHECK(ask("GET", "/api/health", "", "", "evil.example:" + port).status == 403);   // DNS rebinding
    CHECK(ask("GET", "/api/health", "", "", "127.0.0.1:1").status == 403);
    CHECK(ask("GET", "/api/health", "", "Origin: http://evil.example\r\n").status == 403);
    CHECK(ask("GET", "/api/health", "", "Origin: null\r\n").status == 403);
    CHECK(ask("GET", "/api/health", "", "Sec-Fetch-Site: cross-site\r\n").status == 403);
    CHECK(ask("POST", "/api/vm/stop", "", "Origin: http://evil.example\r\n").status == 403);
    CHECK(ask("GET", "/api/health", "", "Origin: http://127.0.0.1:" + port + "\r\nSec-Fetch-Site: same-origin\r\n").status == 200);
    CHECK(ask("GET", "/api/health", "", "", "LOCALHOST:" + port).status == 200);
}

// A runtime of the test's own, never started: only its files, and a stand-in for reims-ctl.
static void write_file(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << text;
}

static void test_restore_points() {
    CHECK(ask("GET", "/api/restore-points").body.find("\"installed\":false") != std::string::npos);
    CHECK(ask("GET", "/api/settings/desktop-mode").body == "{\"enabled\":false}");
    CHECK(ask("POST", "/api/settings/gpu-desktop", "on").status == 409);
    CHECK(ask("POST", "/api/settings/gpu-desktop", "perhaps").status == 400);
    const fs::path root = g_dir / "root", tool = root / "cache/cargo/bin/reims-ctl", data = root / "runtime/reims-ctl";
    write_file(tool, "#!/bin/bash\n{ printf '%s' \"$1\"; for a in \"${@:2}\"; do printf ' [%s]' \"$a\"; done; echo; } >> calls\n"
                     "[ \"$2\" != list ] || printf 'name  taken                space\\nA \"b\"  2026-12-22 14:05:00  12 MB\\n'\n"
                     "[ \"$2\" != delete ] || { echo 'Error: no snapshot named that'; exit 1; }\n");
    fs::permissions(tool, fs::perms::owner_all);
    write_file(data / "qemu/v1/bin/qemu-system-x86_64", "");
    write_file(data / "qemu/v1/bin/qemu-img", "");
    fs::permissions(data / "qemu/v1/bin/qemu-system-x86_64", fs::perms::owner_all);
    fs::permissions(data / "qemu/v1/bin/qemu-img", fs::perms::owner_all);
    fs::create_directory_symlink("v1", data / "qemu/current");
    write_file(data / "vms/wsm-default/vm.toml", "graphics = \"reims-vgpu\"\n");
    write_file(root / "runtime/config/runtime-ready.json", "{}\n");
    auto settled = [] {
        std::string s;
        for (int i = 0; i < 50 && (s = ask("GET", "/api/restore-points").body).find("\"busy\":false") == std::string::npos; ++i) sleep_ms(100);
        return s;
    };
    std::string s = settled();
    CHECK(Json::valid(s) && s.find("{\"name\":\"A \\\"b\\\"\",\"taken\":\"2026-12-22 14:05:00\",\"size\":\"12 MB\"}") != std::string::npos);
    for (const char* bad : {"", "--help", "-y", "a\nb", "a\" --yes \"b"}) CHECK(ask("POST", "/api/restore-points/restore", bad).status == 400);
    CHECK(ask("POST", "/api/restore-points/rename", "x").status == 404);
    CHECK(ask("POST", "/api/restore-points/take", "x", "Origin: http://evil.example\r\n").status == 403);
    CHECK(ask("POST", "/api/restore-points/take", "Before; $(it)").status == 202);
    s = settled();
    CHECK(Json::valid(s) && s.find("\"error\":\"\"") != std::string::npos);
    CHECK(read_text((root / "calls").string()).find("snapshot [take] [wsm-default] [Before; $(it)]\n") != std::string::npos);
    CHECK(ask("POST", "/api/restore-points/delete", "gone").status == 202);
    CHECK(settled().find("\"error\":\"Error: no snapshot named that\"") != std::string::npos);
    // No desktop session here, so the engine has nowhere to open its window.
    CHECK(ask("GET", "/api/settings/desktop-mode").body == "{\"enabled\":false,\"gpu_desktop\":false}");
    const Answer gpu = ask("POST", "/api/settings/gpu-desktop", "on");
    CHECK(gpu.status == 409 && gpu.body.find("desktop session") != std::string::npos && !fs::exists(root / "runtime/config/gpu-desktop"));
    CHECK(read_text((root / "calls").string()).find("start") == std::string::npos);
    fs::remove_all(root / "runtime/config/runtime-ready.json");
    fs::remove_all(data);
}

static void test_setup_help() {
    // Without the tool there is no command to show; with it, the one for this very folder.
    Answer a = ask("GET", "/api/setup/plan");
    CHECK(Json::valid(a.body) && a.body.find("\"installer_command\":\"\"") != std::string::npos);
    const fs::path root = g_dir / "root", tool = root / "cache/cargo/bin/reims-util";
    write_file(tool, "#!/bin/sh\ntouch started\n");
    fs::permissions(tool, fs::perms::owner_all);
    a = ask("GET", "/api/setup/plan");
    CHECK(Json::valid(a.body) && a.body.find("\"installer_required\":true") != std::string::npos);
    CHECK(a.body.find("\"installer_command\":\"" + tool.string() + " offline-installer 26.7.3 -o " + root.string() + "/runtime/reims-ctl/installers\"") != std::string::npos);
    a = ask("GET", "/api/setup/checks");
    CHECK(a.status == 200 && Json::valid(a.body));
    for (const char* name : {"KVM", "Vulkan", "udmabuf", "reims-ctl", "QEMU", "OpenSSH", "Display", "PipeWire", "Disk"})
        CHECK(a.body.find("{\"name\":\"" + std::string(name) + "\",\"state\":\"") != std::string::npos);
    CHECK(a.body.find("\"name\":\"reims-ctl\",\"state\":\"fail\"") != std::string::npos);
    CHECK(a.body.find("scripts/build-reims-vgpu.sh --root " + root.string()) != std::string::npos);
    // `wsm doctor` says the same.
    RunOptions o;
    o.spawn.argv = {"env", "-i", "PATH=" + env("PATH"), "HOME=" + (g_dir / "home").string(), "XDG_RUNTIME_DIR=" + (g_dir / "run").string(),
                    "WSM_ROOT=" + root.string(), "WSM_PORT=" + std::to_string(g_port), std::string(WSM_TEST_BIN_DIR) + "/wsm", "doctor", "--json"};
    const auto r = run(o);
    CHECK(Json::valid(r.output) && r.output.find("\"checks\":[{\"name\":\"KVM\"") != std::string::npos);
    CHECK(!fs::exists(root / "started") && !fs::exists(g_dir / "started"));   // WSM never starts it
    fs::remove(tool);
}

static void test_settings_and_files() {
    const fs::path entry = g_dir / "config/autostart/wsm.desktop";
    CHECK(!fs::exists(entry));
    CHECK(ask("POST", "/api/settings/auto-start", "on").status == 200);
    CHECK(read_text(entry.string()).find("/wsmlaunch --background\n") != std::string::npos);
    CHECK(ask("GET", "/api/settings/auto-start").body == "{\"enabled\":true}");
    CHECK(ask("POST", "/api/settings/auto-start", "off").status == 200);
    CHECK(!fs::exists(entry));

    CHECK(ask("POST", "/api/settings/ui-scale", "150").status == 200);
    CHECK(ask("GET", "/api/settings/ui-scale").body.find("\"setting\":\"150\"") != std::string::npos);
    CHECK(ask("POST", "/api/settings/ui-scale", "151").status == 400);

    struct stat st {};
    CHECK(::stat((g_dir / "root/runtime/config/share-token").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600 && st.st_size == 33);
    for (const auto& e : fs::recursive_directory_iterator(g_dir)) CHECK(e.path().filename().string().find('\\') == std::string::npos);

    // No runtime here: the copy fails, and says so.
    CHECK(ask("POST", "/api/template/save").body == "{\"ok\":true}");
    std::string state;
    for (int i = 0; i < 50 && (state = ask("GET", "/api/provision/status").body).find("\"running\":false") == std::string::npos; ++i) sleep_ms(100);
    CHECK(Json::valid(state) && state.find("Couldn't copy disk.qcow2") != std::string::npos && state.find("\"exit_code\":1") != std::string::npos);
    CHECK(ask("POST", "/api/provision/deploy-agent", "user").status == 410);

    const std::string system = wait_for_text(g_dir / "root/logs/system.txt", "Runtime: ", 20);
    for (const char* line : {"Linux: ", "CPU: ", "Memory: ", "KVM: ", "Secure Boot: ", "GPU: ", "Desktop: ", "Monitors: ", "Runtime: not created"})
        CHECK(system.find(line) != std::string::npos);

    const Answer report = ask("POST", "/api/diagnostics/export");
    CHECK(report.status == 200 && Json::valid(report.body) && report.body.find("\"ok\":true") != std::string::npos);
    std::string text;
    for (const auto& e : fs::directory_iterator(g_dir / "home"))
        if (e.path().filename().string().rfind("WSM-diagnostics-", 0) == 0) text = read_text(e.path().string());
    CHECK(text.find("== system ==") != std::string::npos);
    CHECK(text.find((g_dir / "home").string()) == std::string::npos);   // redacted
}

int main() {
    if (!fs::exists(std::string(WSM_TEST_BIN_DIR) + "/wsmd")) { std::printf("skipped: wsmd isn't built\n"); return 77; }
    g_dir = fs::temp_directory_path() / ("wsm-daemon-test-" + std::to_string(process_id()));
    for (const char* d : {"home", "config", "data", "cache", "run", "root"}) fs::create_directories(g_dir / d);
    fs::permissions(g_dir / "run", fs::perms::owner_all);
    g_port = free_ports();
    g_notify = open_socket(AF_UNIX, SOCK_DGRAM);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::snprintf(a.sun_path, sizeof(a.sun_path), "%s/notify", g_dir.c_str());
    CHECK(g_port && ::bind(g_notify, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);

    Process wsmd = start_wsmd("wsmd.log");
    CHECK(static_cast<bool>(wsmd));
    CHECK(next_notification(30000).rfind("READY=1", 0) == 0);
    if (ask("GET", "/api/health").status == 200) {
        test_routes();
        test_foreign_requests();
        test_settings_and_files();
        test_setup_help();
        test_restore_points();
        // One wsmd at a time.
        Process second = start_wsmd("second.log");
        CHECK(second.wait(10000) == 1);
        CHECK(read_text((g_dir / "second.log").string()).find("Failed to bind") != std::string::npos);
        CHECK(ask("GET", "/api/health").status == 200);
    } else CHECK(!"wsmd answers");

    const uint64_t asked = tick_ms();
    ::kill(wsmd.pid(), SIGTERM);
    const auto code = wsmd.wait(20000);
    std::printf("SIGTERM: exit %d after %llu ms\n", code.value_or(-1), static_cast<unsigned long long>(tick_ms() - asked));
    CHECK(code == 0);
    CHECK(tick_ms() - asked < 7000);   // by itself, not by the watchdog at 8 s
    CHECK(next_notification(0).rfind("STOPPING=1", 0) == 0);
    CHECK(read_text((g_dir / "wsmd.log").string()).find("ending anyway") == std::string::npos);
    CHECK(read_text((g_dir / "root/logs/wsm.log").string()).find("WSM stopped") != std::string::npos);

    // A crash leaves a backtrace and a line in the main log, and still ends by its signal.
    Process crashing = start_wsmd("crash.log");
    CHECK(next_notification(30000).rfind("READY=1", 0) == 0);
    ::kill(crashing.pid(), SIGSEGV);
    CHECK(crashing.wait(20000) == 128 + SIGSEGV);
    const std::string log = read_text((g_dir / "root/logs/wsm.log").string());
    CHECK(log.find("  ERROR  wsm       wsmd crashed: SIGSEGV") != std::string::npos);
    std::string trace;
    for (const auto& e : fs::directory_iterator(g_dir / "root/logs"))
        if (e.path().filename().string().rfind("wsmd-crash-", 0) == 0) trace = read_text(e.path().string());
    CHECK(trace.find("wsmd(") != std::string::npos || trace.find("/wsmd") != std::string::npos);

    if (failures) std::printf("--- wsmd's output\n%s\n", read_text((g_dir / "wsmd.log").string()).c_str());
    std::error_code ec;
    if (!failures) fs::remove_all(g_dir, ec);
    if (!failures) std::printf("daemon tests passed\n");
    return failures ? 1 : 0;
}
