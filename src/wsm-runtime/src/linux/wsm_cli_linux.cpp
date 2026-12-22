// The `wsm` commands of a Linux host: setup and everyday control through wsmd's HTTP API, and the
// checks of `wsm doctor`.
#include "service_client.hpp"

#include "wsm/host_checks.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/platform/hypervisor.hpp"
#include "wsm/runtime_storage.hpp"
#include "wsm/setup_messages.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/ssh_tools.hpp"
#include "wsm/version.hpp"

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>

#include <unistd.h>

namespace fs = std::filesystem;
using namespace wsm;

void print_linux_usage() {
    std::cout << "WSM " << kWsmVersion << ": Mac apps on Linux\n"
              << "Usage:\n"
              << "  wsm setup [--installer <file>] [--accept-license]\n"
              << "                          Set up macOS from your offline installer image, and show the progress\n"
              << "  wsm status              Show WSM's service, macOS and setup (exit code 3: the service isn't running)\n"
              << "  wsm start               Start WSM's service and macOS\n"
              << "  wsm stop [--service]    Shut macOS down; with --service, WSM's service as well\n"
              << "  wsm doctor [--json]     Check KVM, Vulkan, the runtime's programs, the desktop and disk space\n"
              << "  wsm install <file>      Install a .dmg, .pkg, .zip, .tar or .app in macOS (also: wsm open <file>)\n"
              << "  wsm apps                List the installed Mac apps\n"
              << "  wsm launch <bundle_id>  Open an installed Mac app\n"
              << "  wsm relink-shortcuts    Make every app's app menu entry and Desktop icon again\n"
              << "  wsm remove-shortcuts    Remove everything WSM added to the app menu, the Desktop and file associations\n"
              << "  wsm register-shell      Make WSM the default program for .dmg and .pkg files\n"
              << "Development:\n"
              << "  wsm inspect <path>      Inspect a macOS .app bundle or Mach-O binary\n"
              << "  wsm import <path>       Unpack an app on this PC and register it, without macOS\n"
              << "  wsm vm-cmd              Print the QEMU command WSM's defaults make\n"
              << "  wsm qmp <json>...       Send raw QMP commands to the runtime\n"
              << "  wsm qmp-status          Ask the runtime's QEMU for its state\n"
              << "  wsm qmp-type <text>     Type a line into macOS\n"
              << "  wsm qmp-dump <file>     Save macOS's screen as a BMP file\n"
              << "  wsm qmp-reset-hold <keys> <seconds>\n"
              << "                          Reset the runtime with keys held, such as meta_l+r\n"
              << "  wsm bench               Measure the window compositor (opens a window)\n"
              << "  wsm compositor-verify   Show one test window\n"
              << "  wsm audio-verify        Play silence through PipeWire\n";
}

namespace {

int say(const std::string& error) { std::cerr << "wsm: " << error << "\n"; return 1; }

bool accepted(const client::Answer& a, std::string& error) {
    if (!a) { error = "WSM's service didn't respond."; return false; }
    if (a.status == 200 && a.body.find("\"ok\":false") == std::string::npos) return true;
    error = client::json_text(a.body, "error");
    if (error.empty()) error = "WSM's service answered with HTTP " + std::to_string(a.status) + ".";
    return false;
}

std::string gb(double bytes) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f GB", bytes / 1e9);
    return text;
}

// ------------------------------------------------------------------ setup

// Remembers the user's installer image as setup's "Use an installer I already have" does.
bool choose_installer(const std::string& given, std::string& error) {
    std::error_code ec;
    const fs::path file = fs::canonical(given, ec);
    if (ec || !fs::is_regular_file(file, ec)) { error = "That file couldn't be found: " + given; return false; }
    if (!runtime::usable_installer_name(file.filename().string())) {
        error = "That isn't a macOS offline installer made by WSM (its name looks like macOS-Tahoe-26.7.3-25G342-offline-installer.img).";
        return false;
    }
    if (fs::file_size(file, ec) <= 10ull * 1000 * 1000 * 1000 || ec) { error = "That installer is incomplete (a whole one is 13-20 GB)."; return false; }
    if (::access(file.c_str(), R_OK) != 0) { error = "You may not read " + file.string() + "."; return false; }
    const fs::path config = fs::path(core::resolve_wsm_root()) / "runtime" / "config";
    fs::create_directories(config, ec);
    std::ofstream out(config / "installer-path.txt", std::ios::binary | std::ios::trunc);
    out << file.string() << "\n";
    if (!out.flush()) { error = "WSM couldn't write to " + config.string() + "."; return false; }
    return true;
}

int follow_setup() {
    std::string shown;
    for (int silent = 0;;) {
        const auto a = client::request("GET", "/api/setup/progress");
        silent = a ? 0 : silent + 1;
        if (silent > 15) return say("WSM's service stopped during setup. \"wsm setup\" goes on where it was.");
        if (a) {
            const std::string state = client::json_text(a.body, "state"), title = client::json_text(a.body, "title"), detail = client::json_text(a.body, "detail");
            const std::string line = std::to_string(static_cast<int>(client::json_number(a.body, "percent"))) + "%  " + title + (detail.empty() ? "" : " - " + detail);
            if (line != shown) std::cout << (::isatty(1) ? "\r\033[K" : shown.empty() ? "" : "\n") << line << std::flush;
            shown = line;
            if (state == "ready") { std::cout << "\nmacOS is ready.\n"; return 0; }
            if (state == "failed") { std::cout << "\n"; return say(client::json_text(a.body, "error")); }
            if (state == "idle") { std::cout << "\n"; return say("Setup isn't running."); }
        }
        platform::sleep_ms(2000);
    }
}

int setup(const std::vector<std::string>& args) {
    std::string installer, error;
    bool license = false;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--installer" && i + 1 < args.size()) installer = args[++i];
        else if (args[i] == "--accept-license") license = true;
        else { std::cerr << "Usage: wsm setup [--installer <file>] [--accept-license]\n"; return 2; }
    }
    if (!client::ensure_service(error)) return say(error);
    auto progress = client::request("GET", "/api/setup/progress");
    if (!accepted(progress, error)) return say(error);
    if (client::json_true(progress.body, "busy")) {
        if (!installer.empty()) return say("Setup is running already. Stop it before choosing another installer.");
        std::cout << "Setup is running already. Ctrl+C leaves it running.\n";
        return follow_setup();
    }
    if (client::json_text(progress.body, "state") == "ready") { std::cout << "macOS is set up already.\n"; return 0; }
    if (!installer.empty() && !choose_installer(installer, error)) return say(error);

    const auto plan = client::request("GET", "/api/setup/plan", {}, 60000);
    if (!accepted(plan, error)) return say(error);
    if (client::json_text(plan.body, "whpx_ready") == "false") return say(client::json_text(plan.body, "whpx_problem"));
    if (!client::json_true(plan.body, "reuse_installer"))
        return say("WSM doesn't download macOS on Linux. Give it your offline installer image: wsm setup --installer <file>");
    const double need = client::json_number(plan.body, "disk_needed_bytes"), have = client::json_number(plan.body, "free_bytes");
    std::cout << "macOS:        " << client::json_text(plan.body, "macos_name") << "\n"
              << "Storage:      " << client::json_text(plan.body, "storage_path") << "\n"
              << "Space needed: " << gb(need) << " (" << gb(have) << " free)\n"
              << "Takes about:  " << client::json_text(plan.body, "minutes") << " minutes\n";
    if (have > 0 && have < need) return say("There isn't enough free space.");
    if (!license) {
        if (!::isatty(0)) return say("Add --accept-license once you agree to Apple's macOS license: https://www.apple.com/legal/sla/"), 2;
        std::cout << "Do you agree to Apple's macOS Software License Agreement (https://www.apple.com/legal/sla/)? Type yes: " << std::flush;
        std::string answer;
        std::getline(std::cin, answer);
        if (answer != "yes") { std::cout << "Setup wasn't started.\n"; return 2; }
    }
    if (!accepted(client::request("POST", "/api/setup/begin", "{\"runtime\":\"full\",\"license_accepted\":true}", 60000), error)) return say(error);
    std::cout << "Ctrl+C leaves setup running; \"wsm setup\" shows it again.\n";
    return follow_setup();
}

// ------------------------------------------------------------------ control

int status() {
    if (!runtime::service_listening()) {
        std::cout << "WSM " << kWsmVersion << "\nService: not running\n";
        if (const std::string conflict = runtime::port_conflict_message(); !conflict.empty()) std::cout << conflict << "\n";
        return 3;
    }
    const auto vm = client::request("GET", "/api/vm/status", {}, 20000), st = client::request("GET", "/api/setup/progress"), apps = client::request("GET", "/api/apps");
    std::string error;
    if (!accepted(vm, error)) return say(error);
    std::cout << "WSM " << kWsmVersion << "\nService: running (http://127.0.0.1:" << runtime::service_port() << ")\n"
              << "macOS:   " << client::json_text(vm.body, "state");
    if (client::json_number(vm.body, "pid") > 0) std::cout << ", " << client::json_text(vm.body, "working_set_mb") << " MB in use, " << client::json_text(vm.body, "open_windows") << " window(s) open";
    std::cout << "\n";
    const std::string state = client::json_text(st.body, "state");
    if (state != "ready") std::cout << "Setup:   " << (state == "idle" ? "not done yet (wsm setup --installer <file>)" : client::json_text(st.body, state == "failed" ? "error" : "title")) << "\n";
    size_t count = 0;
    for (size_t p = 0; (p = apps.body.find("\"id\":", p)) != std::string::npos; ++p) ++count;
    std::cout << "Apps:    " << count << "\n";
    return 0;
}

int start() {
    std::string error;
    if (!client::ensure_service(error)) return say(error);
    if (client::json_text(client::request("GET", "/api/setup/progress").body, "state") != "ready") {
        std::cout << "WSM's service is running. macOS isn't set up yet: wsm setup --installer <file>\n";
        return 0;
    }
    std::cout << "Starting macOS...\n";
    const auto a = client::request("POST", "/api/vm/start", {}, 15 * 60 * 1000);
    if (!accepted(a, error)) return say(error);
    std::cout << "macOS: " << client::json_text(a.body, "state") << "\n";
    return 0;
}

int stop(bool service_too) {
    if (!runtime::service_listening()) { std::cout << "WSM's service isn't running.\n"; return 0; }
    std::string error;
    if (client::json_number(client::request("GET", "/api/vm/status", {}, 20000).body, "pid") > 0) {
        std::cout << "Shutting macOS down...\n";
        if (!accepted(client::request("POST", "/api/vm/stop", {}, 10 * 60 * 1000), error)) return say(error);
    }
    std::cout << "macOS is stopped.\n";
    if (!service_too) return 0;
    if (client::has_unit()) client::systemctl({"stop", "wsm.service"});
    for (uint32_t pid : runtime::port_listeners(runtime::service_port()))   // or started without systemd
        if (runtime::process_file_name(pid) == runtime::kServiceExe) ::kill(static_cast<pid_t>(pid), SIGTERM);
    for (int i = 0; i < 100 && runtime::service_listening(); ++i) platform::sleep_ms(100);
    if (runtime::service_listening()) return say("WSM's service is still running.");
    std::cout << "WSM's service is stopped.\n";
    return 0;
}

int install(const std::string& given) {
    std::string error;
    std::error_code ec;
    if (!fs::exists(given, ec)) return say("That file couldn't be found: " + given);
    if (!client::ensure_service(error)) return say(error);
    if (!accepted(client::request("POST", "/api/apps/install", fs::absolute(given, ec).string(), 60000), error)) return say(error);
    std::string shown;
    for (int silent = 0; silent < 20;) {
        const auto a = client::request("GET", "/api/apps/install/status");
        silent = a ? 0 : silent + 1;
        const std::string line = client::json_text(a.body, "percent") + "%  " + client::json_text(a.body, "stage");
        if (a && line != shown) std::cout << (shown = line) << "\n" << std::flush;
        if (client::json_true(a.body, "done")) return client::json_true(a.body, "ok") ? 0 : say(client::json_text(a.body, "error"));
        platform::sleep_ms(500);
    }
    return say("WSM's service stopped while it installed the app.");
}

int launch(const std::string& id) {
    std::string error;
    if (!client::ensure_service(error) || !accepted(client::request("POST", "/api/apps/launch", id, 10 * 60 * 1000), error)) return say(error);
    return 0;
}

// ------------------------------------------------------------------ doctor

class Report {
public:
    void good(const std::string& what, const std::string& text) { line("ok  ", what, text); }
    void note(const std::string& what, const std::string& text) { line("note", what, text); }
    void bad(const std::string& what, const std::string& text) { line("FAIL", what, text); failed_ = true; }
    void check(bool ok, bool needed, const std::string& what, const std::string& text, const std::string& problem) {
        if (ok) good(what, text);
        else if (needed) bad(what, problem);
        else note(what, problem);
    }
    void add(const runtime::HostCheck& c) {
        if (c.state == runtime::HostCheck::State::Good) good(c.name, c.text);
        else if (c.state == runtime::HostCheck::State::Note) note(c.name, c.text);
        else bad(c.name, c.text);
        if (!c.fix.empty()) std::printf("       %-10s %s\n", "", c.fix.c_str());
    }
    bool failed() const { return failed_; }
private:
    static void line(const char* mark, const std::string& what, const std::string& text) {
        std::printf("[%s] %-10s %s\n", mark, what.c_str(), text.c_str());
    }
    bool failed_ = false;
};

int doctor(bool json) {
    const std::string root = core::resolve_wsm_root();
    const auto report = core::probe_host_system(root);
    const auto kvm = platform::probe_hypervisor();
    if (json) {
        std::string text = core::host_report_to_json(report);
        if (const auto end = text.rfind('}'); end != std::string::npos)
            text.insert(end, ",\"checks\":" + runtime::host_checks_json(runtime::host_checks(root)));
        std::cout << text << "\n";
        return kvm.ready() && report.primary_gpu.vulkan_supported ? 0 : 1;
    }
    std::error_code ec;
    Report r;
    std::printf("WSM %s on %s\n%s, %u threads, %s of memory\n\n", kWsmVersion, platform::os_name().c_str(), platform::cpu_name().c_str(),
                platform::logical_cpus(), gb(static_cast<double>(platform::memory().total_bytes)).c_str());

    const auto checks = runtime::host_checks(root);
    for (const auto& c : checks) r.add(c);
    const bool installed = fs::exists(fs::path(root) / "runtime" / "config" / "runtime-ready.json", ec);
    r.check(installed, false, "macOS", "set up", "not set up yet: wsm setup --installer <file>");
    const std::string conflict = runtime::service_listening() ? "" : runtime::port_conflict_message();
    if (!conflict.empty()) r.bad("Service", "Another program uses WSM's port " + std::to_string(runtime::service_port()) + ".");
    else r.good("Service", runtime::service_listening() ? "running" : "not running (it starts with the first app)");
    std::cout << std::flush;
    std::fflush(stdout);
    return r.failed() ? 1 : 0;
}

} // namespace

bool run_linux_command(const std::string& cmd, const std::vector<std::string>& args, int& code) {
    const bool one = args.size() == 1;
    code = 0;
    if (cmd == "help" || cmd == "--help" || cmd == "-h") print_linux_usage();
    else if (cmd == "version" || cmd == "--version") std::cout << "WSM " << kWsmVersion << "\n";
    else if (cmd == "setup") code = setup(args);
    else if (cmd == "status") code = status();
    else if (cmd == "start") code = start();
    else if (cmd == "stop") code = stop(one && args[0] == "--service");
    else if (cmd == "doctor") code = doctor(one && args[0] == "--json");
    else if ((cmd == "install" || cmd == "open") && one) code = install(args[0]);
    else if (cmd == "launch" && one) code = launch(args[0]);
    else if (cmd == "remove-shortcuts") std::cout << "Removed " << runtime::remove_all_desktop_integration() << " file(s).\n";
    else if (cmd == "register-shell") {
        std::string note;
        const bool ok = runtime::make_default_for_installers(note);
        if (!ok) code = say(note);
        else std::cout << "WSM opens .dmg and .pkg files now." << (note.empty() ? "" : " " + note) << "\n";
    } else if (cmd == "snap-manager" || cmd == "hide-runtime-windows")
        code = say(cmd == "snap-manager" ? "This isn't available on Linux. \"wsm qmp-dump <file>\" saves macOS's screen." : "Not needed on Linux: the runtime has no window of its own.");
    else return false;
    return true;
}
