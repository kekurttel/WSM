#include "wsm/child_processes.hpp"
#include "wsm/event_log.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/qemu_extra_args.hpp"
#include "wsm/process_identity.hpp"
#include "wsm/vm_health.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/graphics_fallback.hpp"
#include "wsm/macos27.hpp"
#include "wsm/opencore_switch.hpp"
#include "wsm/service_port.hpp"

#include "wsm/paths.hpp"
#include "wsm/platform/system.hpp"

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include "wsm/platform/process.hpp"
#include <sys/resource.h>
#endif

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace fs = std::filesystem;

namespace wsm::runtime {

using wsm::core::np;
using wsm::platform::sleep_ms;

const char* rt_state_name(RtState s) {
    switch (s) {
        case RtState::NotInstalled: return "not_installed";
        case RtState::Off: return "stopped";
        case RtState::Starting: return "starting";
        case RtState::Running: return "ready";
        case RtState::Paused: return "paused";
        case RtState::Stopping: return "stopping";
    }
    return "unknown";
}

RuntimeHost::RuntimeHost(std::string root, std::string vm) : root_(std::move(root)), vm_(std::move(vm)) {
    vm_dir_ = root_ + np("\\runtime\\reims-ctl\\vms\\") + vm_;
    reims_ctl_ = wsm::core::wsm_tool(root_, "reims-ctl");
}

int RuntimeHost::reims(const std::string& args, std::string* out) const {
#ifdef _WIN32
    SetEnvironmentVariableA("XDG_DATA_HOME", (root_ + "\\runtime").c_str());
    SetEnvironmentVariableA("XDG_CACHE_HOME", (root_ + "\\cache").c_str());
#endif
    if (args.rfind("start ", 0) == 0) wsm::core::keep_previous_run_logs(root_, vm_dir_);
#ifndef _WIN32
    std::string acc;
    const int code = run_reims_ctl(root_, args, acc);
#else
    std::string cmd = "\"" + reims_ctl_ + "\" " + args;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    CreatePipe(&rd, &wr, &sa, 0);
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = nul;   // never wait on an input nobody gives
    PROCESS_INFORMATION pi{};
    std::vector<char> buf(cmd.begin(), cmd.end()); buf.push_back(0);
    BOOL started = wsm::runtime::create_owned_process_a(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, root_.c_str(), &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
        CloseHandle(rd); CloseHandle(wr); return -1;
    }
    CloseHandle(wr);
    std::string acc; char chunk[2048]; DWORD n = 0;
    while (ReadFile(rd, chunk, sizeof(chunk), &n, nullptr) && n) acc.append(chunk, n);
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
#endif
    wsm::core::LogTo(root_, "runtime.log") << "reims-ctl " << args << " -> " << code << "\n" << acc << "\n";
    if (code != 0) wsm::core::log_command_failure(root_, "runtime", args, static_cast<int>(code), acc);
    if (out) *out = acc;
    return static_cast<int>(code);
}

uint32_t RuntimeHost::pid() const {
    std::ifstream f(vm_dir_ + np("\\qemu.pid"));
    uint32_t p = 0;
    if (!(f >> p) || !p) return 0;
    return process_runs_executable(p, wsm::core::runtime_qemu(root_)) ? p : 0;
}

bool RuntimeHost::qmp(const std::string& json, std::string& resp, uint32_t timeout_ms) const {
    return wsm::core::QmpUnixClient(qmp_socket()).execute(json, resp, timeout_ms);
}

#ifndef _WIN32
// QEMU's memory without macOS's RAM. reims-ctl gives a VM its RAM as a memfd, which the kernel counts
// as shared memory: what a leak grows is the rest. Where the RAM isn't shared (another QEMU
// profile), macOS's configured size is taken off instead.
static uint64_t qemu_own_memory(uint32_t pid, uint64_t guest_bytes) {
    const std::string status = wsm::platform::read_text("/proc/" + std::to_string(pid) + "/status");
    auto bytes = [&](const char* key) -> uint64_t {
        const auto p = status.find(key);
        return p == std::string::npos ? 0 : std::strtoull(status.c_str() + p + std::strlen(key), nullptr, 10) << 10;
    };
    const uint64_t own = bytes("RssAnon:") + bytes("VmSwap:");
    if (bytes("RssShmem:") >= 256ull << 20) return own;
    return own > guest_bytes ? own - guest_bytes : 0;
}
#endif

// A vCPU stopped for good, which "cont" can't start again: only a new QEMU does.
static bool vcpu_failed(const std::string& qemu_log) {
#ifdef _WIN32
    return qemu_log.find("WHPX: Unexpected VP exit code 4") != std::string::npos;
#else
    return qemu_log.find("KVM internal error") != std::string::npos || qemu_log.find("error: kvm run failed") != std::string::npos;
#endif
}

RtStatus RuntimeHost::status() const {
    RtStatus s;
    if (!fs::exists(vm_dir_ + np("\\vm.toml"))) { s.state = RtState::NotInstalled; return s; }
    s.pid = pid();
    if (!s.pid) { s.state = RtState::Off; return s; }
    std::string r;
    s.qmp_reachable = qmp("{\"execute\":\"query-status\"}", r, 1500);
    if (!s.qmp_reachable) s.state = RtState::Starting;
    else if (r.find("\"running\": true") != std::string::npos || r.find("\"running\":true") != std::string::npos) s.state = RtState::Running;
    else if (r.find("\"paused\"") != std::string::npos) s.state = RtState::Paused;
    else if (r.find("shutdown") != std::string::npos) s.state = RtState::Stopping;
#ifndef _WIN32
    else if (qmp_status_name(r) == "internal-error") s.state = RtState::Paused;   // KVM gave up on a vCPU: nothing runs
#endif
    else s.state = RtState::Starting;
#ifndef _WIN32
    const auto memory = wsm::platform::process_memory(s.pid);
    s.working_set_mb = memory.resident_bytes >> 20;
    s.private_mb = [&] { int cpus; uint64_t mib; resources(cpus, mib); return qemu_own_memory(s.pid, mib << 20); }() >> 20;
#else
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, s.pid);
    if (h) {
        PROCESS_MEMORY_COUNTERS_EX pmc{}; pmc.cb = sizeof(pmc);
        if (GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
            s.working_set_mb = pmc.WorkingSetSize >> 20;
            s.private_mb = pmc.PrivateUsage >> 20;
        }
        CloseHandle(h);
    }
#endif
    return s;
}

bool RuntimeHost::pause(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    std::string r;
    if (!qmp("{\"execute\":\"stop\"}", r)) { err = "The runtime isn't running."; return false; }
    return true;
}

bool RuntimeHost::resume(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    std::string r;
    if (!qmp("{\"execute\":\"cont\"}", r)) { err = "The runtime isn't running."; return false; }
    return true;
}

bool RuntimeHost::ensure_running(std::string& err, uint64_t* took_ms) {
    auto t0 = std::chrono::steady_clock::now();
    auto done = [&] {
        if (took_ms) *took_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        return true;
    };
    auto st = status();
    if (st.state == RtState::NotInstalled) { err = "The macOS runtime isn't installed."; return false; }
    // Setup drives the runtime itself (stops, boots Recovery, restarts): never start it alongside
    // (two QEMUs on one disk) or change its options meanwhile.
    if (std::filesystem::exists(root_ + np("\\runtime\\config\\setup-running"))) { err = "macOS is still being set up."; return false; }
    if (st.state == RtState::Running || st.state == RtState::Starting) return done();
    if (st.state == RtState::Paused) {
        const bool resumed = resume(err);
        // QMP refuses "cont" after a KVM internal error: that QEMU is started again below.
        if (!resumed && !vcpu_failed(qemu_log_tail(8192))) return false;
        sleep_ms(250);
        if (resumed && status().state != RtState::Paused) return done();
        const std::string tail = qemu_log_tail(8192);
        if (!vcpu_failed(tail)) {
            err = "The macOS runtime remains paused. Save a diagnostic report in Settings.";
            return false;
        }
        std::lock_guard<std::mutex> l(mu_);
        if (reims("stop " + vm_ + " --force") != 0 || reims("start " + vm_) != 0) {
            err = "The stopped macOS runtime couldn't be restarted."; return false;
        }
        return done();
    }
    std::lock_guard<std::mutex> l(mu_);
    // A PID may now belong to another program. Preserve its file for diagnostics, and
    // never let a stale PID prevent startup or cause an unrelated process to be stopped.
    if (!pid() && fs::exists(vm_dir_ + np("\\qemu.pid"))) {
        std::string reply;
        if (qmp("{\"execute\":\"query-status\"}", reply, 500)) {
            err = "The runtime process identity couldn't be verified. Save a diagnostic report."; return false;
        }
        std::error_code ec;
        fs::rename(vm_dir_ + np("\\qemu.pid"), vm_dir_ + np("\\qemu.pid.stale-") + std::to_string(wsm::platform::tick_ms()), ec);
        if (ec) { err = "WSM couldn't preserve the stale runtime process record."; return false; }
    }
    if (!link_runtime_tools(root_, err)) return false;
#ifndef _WIN32
    if (!link_socket_dir(vm_dir_, err)) return false;
    if (gpu_desktop())
        if (err = desktop_session_missing(); !err.empty()) return false;
#endif
    apply_profile();
    ensure_free_ssh_port();
    std::string out;
    if (reims("start " + vm_, &out) != 0) {
        // A GPU below reims-vgpu's floor makes QEMU exit at once (Intel Iris Xe, #193): start
        // on VMware SVGA instead, which every PC can draw (graphics_fallback.hpp).
        const auto fault = gpu_fault_in_log(out + qemu_log_tail(64 * 1024));
        if (fault == GpuFault::BelowFloor && graphics() == "reims-vgpu" &&
            gpu_action(fault, 0, is_macos27()) == GpuAction::UseCompatible &&
            reims("set " + vm_ + " --graphics vmware-svga") == 0) {
            record_graphics_fallback(gpu_fault_name(fault));
            if (reims("start " + vm_, &out) == 0) return done();
        }
        err = fault == GpuFault::BelowFloor && is_macos27()
                  ? "This PC's graphics can't run macOS 27, which needs GPU acceleration (the GPU lacks Vulkan features WSM's runtime needs)."
                  : "The macOS runtime didn't start.";
#ifndef _WIN32
        // Emulation is so slow that a missing permission reads as "macOS never starts".
        if (const auto kvm = wsm::core::probe_whpx(true); !kvm.partition_create_verified) {
            const std::string why = wsm::core::whpx_unavailable_message(kvm);
            if (!why.empty()) err += " " + why;
        }
#endif
        return false;
    }
    return done();
}

void RuntimeHost::resources(int& cpus, uint64_t& memory_mib) const {
    cpus = 4; memory_mib = 5120;
    std::ifstream toml(vm_dir_ + np("\\vm.toml"));
    for (std::string line; std::getline(toml, line);) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        key.erase(0, key.find_first_not_of(" \t"));
        key.erase(key.find_last_not_of(" \t") + 1);
        const long long v = std::atoll(line.c_str() + eq + 1);
        if (key == "cpus" && v > 0 && v <= 64) cpus = static_cast<int>(v);
        if (key == "memory_mib" && v >= 1024) memory_mib = static_cast<uint64_t>(v);
    }
}

bool RuntimeHost::set_resources(int cpus, uint64_t memory_mib, std::string& err) {
    if (!fs::exists(vm_dir_ + np("\\vm.toml"))) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + np("\\runtime\\config\\setup-running"))) { err = "macOS is still being set up."; return false; }
    std::lock_guard<std::mutex> l(mu_);
    if (reims("set " + vm_ + " --cpus " + std::to_string(cpus) + " --memory " + std::to_string(memory_mib) + "M") != 0) {
        err = "WSM couldn't save the runtime's resources."; return false;
    }
    return true;
}

std::string RuntimeHost::display_resolution() const {
    std::ifstream toml(vm_dir_ + np("\\vm.toml"));
    bool in_display = false;
    for (std::string line; std::getline(toml, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line[0] == '[') { in_display = line == "[display]"; continue; }
        const auto eq = line.find('=');
        if (!in_display || eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        key.erase(0, key.find_first_not_of(" \t"));
        key.erase(key.find_last_not_of(" \t") + 1);
        if (key != "resolution") continue;
        const auto a = line.find('"', eq), b = line.rfind('"');
        if (a != std::string::npos && b > a) return line.substr(a + 1, b - a - 1);
    }
    return "1920x1080";
}

bool RuntimeHost::set_display_resolution(const std::string& resolution, std::string& err) {
    if (!fs::exists(vm_dir_ + np("\\vm.toml"))) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + np("\\runtime\\config\\setup-running"))) { err = "macOS is still being set up."; return false; }
    std::lock_guard<std::mutex> l(mu_);
    if (reims("set " + vm_ + " --resolution " + resolution + " --env REIMS_VGPU_HEADLESS_MODE=" + resolution) != 0) { err = "WSM couldn't save the Mac screen size."; return false; }
    return true;
}

void RuntimeHost::ensure_free_ssh_port() {
    // Only while the runtime is off: QEMU itself holds the port while it runs.
    if (pid()) return;
    const int current = runtime_ssh_port(root_, vm_);
    if (tcp_port_free(current)) return;
    const int next = pick_free_ssh_port(current);
    if (next <= 0 || next == current) return;
    if (reims("set " + vm_ + " --ssh-port " + std::to_string(next)) == 0)
        wsm::core::LogTo(root_, "runtime.log", wsm::core::LogLevel::Info, "runtime")
            << "SSH port " << current << " is used by another program; the runtime now uses " << next << "\n";
}

void RuntimeHost::apply_profile() {
    // v1: frames pushed by QEMU's VNC server (key -> pixel ~46 ms instead of ~580 ms with
    // screendumps), and zero writes stored as nothing (so the image can shrink). Before this was
    // set here it existed only on the machine it was measured on.
    // v2: the installed system disk on virtio-blk instead of emulated SATA (AHCI is slow under
    // WHPX; boot 60 s -> 47 s). Tried once: "2-trial" until macOS is seen up on it
    // (confirm_disk_profile), "2-ahci" when it wasn't and SATA was put back.
    const std::string mark = vm_dir_ + np("\\wsm-profile");
    std::string all;
    {
        std::ifstream toml(vm_dir_ + np("\\vm.toml"));   // closed before reims-ctl rewrites it
        all.assign(std::istreambuf_iterator<char>(toml), std::istreambuf_iterator<char>());
    }
    // Always, once installed: no window for macOS's screen (setup leaves it on; it showed the
    // Apple logo and progress bar at every boot), unless GPU desktop mode asks for it.
    const std::string window = gpu_desktop() ? "1" : "0";
    if (std::filesystem::exists(root_ + np("\\runtime\\config\\runtime-ready.json")) &&
        all.find("REIMS_VGPU_WINDOW = \"" + window + "\"") == std::string::npos)
        reims("set " + vm_ + " --env REIMS_VGPU_WINDOW=" + window);
#ifndef _WIN32
    if (gpu_desktop()) {
        // The whole screen, as a Mac's; runtime/config/gpu-desktop-window keeps it a window. Ctrl+Alt+G
        // gives the keyboard back to the desktop (WSM's patch of the engine; another one ignores it).
        const bool full = !fs::exists(root_ + "/runtime/config/gpu-desktop-window");
        if ((all.find("\nborderless = true") != std::string::npos) != full)
            reims("set " + vm_ + " --borderless " + (full ? "true" : "false"));
        if (all.find("REIMS_VGPU_WINDOW_RELEASE_KEY = \"g\"") == std::string::npos)
            reims("set " + vm_ + " --env REIMS_VGPU_WINDOW_RELEASE_KEY=g");
        const std::string drop = "http://127.0.0.1:" + std::to_string(service_port()) + "/api/desktop/drop";
        if (all.find("REIMS_VGPU_WINDOW_HOST_DROP_URL = \"" + drop + "\"") == std::string::npos)
            reims("set " + vm_ + " --env REIMS_VGPU_WINDOW_HOST_DROP_URL=" + drop);
    }
#endif
    // WSM's QEMU options, checked against vm.toml itself (setup replaces the extra args, so a
    // marker file could claim options that are gone): frames pushed by QEMU's VNC server, zero
    // writes stored as nothing (so the image can shrink), and two QMP sockets of WSM's own,
    // held open for input and frame capture (QEMU serves one client per QMP socket).
    const std::string d = qemu_option_path(qemu_socket_dir(vm_dir_));
    if (all.find("unix:" + d + "/wsm-cap.sock") == std::string::npos ||
        all.find("l2-cache-size=32M") == std::string::npos ||
        !has_wsm_qmp(all, vm_dir_) ||
        (lan_vnc() || lan_vnc_open()) != (all.find("0.0.0.0:16,") != std::string::npos) ||
        lan_vnc() != (all.find("id=wsmvnc") != std::string::npos) ||
        has_work_disk() != (all.find("id=wsmwork") != std::string::npos)) {
        reims("set " + vm_ + " --extra-args " + command_argument(wsm_extra_args()));
    }
    // The QEMU log, kept small (warnings only): without it WSM can't see the GPU being lost.
    if (!toml_logs_enabled(all)) reims("set " + vm_ + " --logs true --log-level warn");
    std::string v = profile_state();
    if (v.empty() || v == "0") {
        v = "1";
        std::ofstream(mark, std::ios::trunc) << v << "\n";
    }
#ifndef _WIN32
    // Linux: the engine's own NVMe disk, which macOS was installed on. virtio was measured against
    // SATA on WHPX; here macOS sends no TRIM to a virtio disk ("scan took 0 s (no trims)"), so the
    // image kept the installer's 20 GB for good. An NVMe disk's TRIMs free them on this PC.
    if (v != "3-nvme") {
        if (std::filesystem::exists(root_ + "/runtime/config/runtime-ready.json") &&
            reims("set " + vm_ + " --disk-controller nvme") == 0)
            std::ofstream(mark, std::ios::trunc) << "3-nvme\n";
        return;
    }
#endif
    // Only once macOS is installed (setup ejects the installer first, as reims-ctl requires).
    if (v == "1" && std::filesystem::exists(root_ + np("\\runtime\\config\\runtime-ready.json")) &&
        reims("set " + vm_ + " --disk-controller virtio") == 0)
        std::ofstream(mark, std::ios::trunc) << "2-trial\n";
}

std::string RuntimeHost::profile_state() const {
    std::ifstream in(vm_dir_ + np("\\wsm-profile"));
    std::string v;
    std::getline(in, v);
    while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
    return v;
}

void RuntimeHost::confirm_disk_profile(bool came_up) {
    if (profile_state() != "2-trial") return;
    const std::string mark = vm_dir_ + np("\\wsm-profile");
    if (came_up) { std::ofstream(mark, std::ios::trunc) << "2\n"; return; }
    // macOS didn't come up on virtio: back to SATA for good, and start again.
    std::string e;
    {
        std::lock_guard<std::mutex> l(mu_);
        reims("stop " + vm_ + " --force");
        reims("set " + vm_ + " --disk-controller ahci");
        std::ofstream(mark, std::ios::trunc) << "2-ahci\n";
    }
    ensure_running(e);
}

std::string RuntimeHost::wsm_extra_args() const {
    std::string a = first_boot_extra_args(vm_dir_);
    if (has_work_disk()) a += " " + work_disk_extra_args(vm_dir_ + np("\\") + kWorkDisk);
    // Beside the loopback server WSM itself uses: one for other devices, on port 5916, with a password.
    if (lan_vnc())
        a += " -object " + qemu_extra_arg("secret,id=wsmvnc,format=raw,file=" + qemu_option_path(lan_vnc_password_file())) +
             " -vnc 0.0.0.0:16,display=gfx,password-secret=wsmvnc";
    else if (lan_vnc_open())
        a += " -vnc 0.0.0.0:16,display=gfx";
    return a;
}

std::string RuntimeHost::lan_vnc_password_file() const { return root_ + np("\\runtime\\config\\guest\\vnc-password"); }

// On while its password file is there, which scripts/mac.sh makes.
// Without a password, for whoever is on the network: only by a file of its own, which the user asks
// for (scripts/mac.sh vnc-lan on), never because a password is missing or unreadable.
bool RuntimeHost::lan_vnc_open() const {
#ifdef _WIN32
    return false;
#else
    std::error_code ec;
    return !lan_vnc() && fs::exists(root_ + "/runtime/config/vnc-lan-open", ec);
#endif
}

bool RuntimeHost::lan_vnc() const {
#ifdef _WIN32
    return false;
#else
    std::error_code ec;
    const auto size = fs::file_size(lan_vnc_password_file(), ec);
    return !ec && size >= 6 && size <= 8;   // VNC's passwords end at 8 characters
#endif
}

#ifndef _WIN32
// qemu-img in the background: the PC's own programs come first. -1 when it couldn't start.
static int run_qemu_img(const std::string& command_line, int64_t timeout_ms) {
    wsm::platform::SpawnOptions o;
    o.argv = wsm::platform::split_command_line(command_line);
    auto p = wsm::platform::Process::spawn(o);
    if (!p) return -1;
    ::setpriority(PRIO_PROCESS, static_cast<id_t>(p.pid()), 10);
    const auto code = p.wait(timeout_ms);
    if (code) return *code;
    p.kill();
    p.wait();
    return 1;
}
#endif

bool RuntimeHost::has_work_disk() const {
    return std::filesystem::exists(vm_dir_ + np("\\") + kWorkDisk);
}

bool RuntimeHost::set_work_disk(bool attach, std::string& err) {
    namespace fs = std::filesystem;
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) { err = "macOS must be shut down first."; return false; }
    const std::string disk = vm_dir_ + np("\\") + kWorkDisk;
    std::error_code ec;
    if (attach && !fs::exists(disk)) {
        // Sparse: it only takes the space macOS writes to it (about 50 GB at the peak).
        if (!link_runtime_tools(root_, err)) return false;
        std::string cl = command_argument(wsm::core::runtime_qemu(root_, "qemu-img")) + " create -f qcow2 -o cluster_size=2M " +
                         command_argument(disk) + " " + std::to_string(kWorkDiskGiB) + "G";
#ifndef _WIN32
        const int rc = run_qemu_img(cl, 120000);
#else
        STARTUPINFOA si{}; si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        DWORD rc = 1;
        if (wsm::runtime::create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                                  nullptr, nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 120000);
            GetExitCodeProcess(pi.hProcess, &rc);
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        }
#endif
        if (rc != 0 || !fs::exists(disk)) { fs::remove(disk, ec); err = "WSM couldn't create the work disk."; return false; }
    }
    if (!attach) fs::remove(disk, ec);
    if (!attach && fs::exists(disk)) { err = "WSM couldn't delete the work disk."; return false; }
    if (reims("set " + vm_ + " --extra-args " + command_argument(wsm_extra_args())) != 0) {
        err = attach ? "WSM couldn't attach the work disk." : "WSM couldn't detach the work disk.";
        return false;
    }
    return true;
}

bool RuntimeHost::compact(std::string& err, uint64_t* before_bytes, uint64_t* after_bytes) {
    namespace fs = std::filesystem;
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) { err = "The runtime must be stopped first."; return false; }
    if (has_restore_points()) { err = "The disk holds restore points, which compacting would lose."; return false; }
    if (!link_runtime_tools(root_, err)) return false;
    const std::string bin = command_argument(wsm::core::runtime_qemu(root_, "qemu-img"));
    const std::string disk = vm_dir_ + np("\\disk.qcow2"), tmp = vm_dir_ + np("\\disk.compact.qcow2"), old = vm_dir_ + np("\\disk.old.qcow2");
    std::error_code ec;
    // Follow a link: the runtime's folder may live on another drive.
    uint64_t before = fs::file_size(disk, ec);
    if (ec) { err = "The runtime's disk wasn't found."; return false; }
    // Enough room for the new file next to the old one (it ends up far smaller than this).
    auto space = fs::space(vm_dir_, ec);
    if (!ec && space.available < before / 2) { err = "Not enough free space to compact the runtime."; return false; }
    fs::remove(tmp, ec);
#ifndef _WIN32
    const auto run = run_qemu_img;
#else
    auto run = [](const std::string& cmdline, DWORD timeout_ms) {
        STARTUPINFOA si{}; si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::string cl = cmdline;
        if (!wsm::runtime::create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                            nullptr, nullptr, &si, &pi)) return -1;
        DWORD w = WaitForSingleObject(pi.hProcess, timeout_ms);
        if (w != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return static_cast<int>(code);
    };
#endif
    // Flattens any backing chain, skips unused and zero clusters, compresses the rest (zstd).
    int rc = run(bin + " convert -c -m 8 -W -O qcow2 -o compression_type=zstd " + command_argument(disk) + " " + command_argument(tmp),
                 3 * 60 * 60 * 1000);
    if (rc != 0 || run(bin + " check -q " + command_argument(tmp), 30 * 60 * 1000) != 0) {
        fs::remove(tmp, ec);
        err = "The runtime's disk couldn't be compacted.";
        return false;
    }
    fs::remove(old, ec);
    fs::rename(disk, old, ec);
    if (ec) { fs::remove(tmp, ec); err = "The runtime's disk is in use."; return false; }
    fs::rename(tmp, disk, ec);
    if (ec) { std::error_code e2; fs::rename(old, disk, e2); err = "The compacted disk couldn't be put in place."; return false; }
    fs::remove(old, ec);
    if (before_bytes) *before_bytes = before;
    if (after_bytes) *after_bytes = fs::file_size(disk, ec);
    return true;
}

bool RuntimeHost::shutdown(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    if (!pid()) return true;
    std::string r;
    qmp("{\"execute\":\"cont\"}", r);  // a paused guest can't hear the power button
    if (reims("stop " + vm_) != 0) { err = "The runtime didn't shut down cleanly."; return false; }
    return true;
}

#ifdef _WIN32
bool link_runtime_tools(const std::string&, std::string&) { return true; }
#endif

std::string RuntimeHost::qemu_log_tail(size_t bytes) const {
    for (const std::string& rel : {np("\\logs\\qemu.log"), np("\\qemu.log")}) {
        std::ifstream f(vm_dir_ + rel, std::ios::binary | std::ios::ate);
        if (!f) continue;
        const auto end = f.tellg();
        const auto want = static_cast<std::streamoff>(bytes);
        f.seekg(end > want ? end - want : std::streampos(0));
        return std::string(std::istreambuf_iterator<char>(f), {});
    }
    return {};
}

std::string RuntimeHost::graphics() const {
    std::ifstream toml(vm_dir_ + np("\\vm.toml"), std::ios::binary);
    return toml_graphics(std::string(std::istreambuf_iterator<char>(toml), {}));
}

bool RuntimeHost::switch_macos(bool to26, std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) { err = "macOS must be shut down first."; return false; }
    return switch_opencore(vm_dir_, to26, err);
}

bool RuntimeHost::is_macos27() const {
    if (macos26_active(vm_dir_)) return false;   // the user went back to 26
    if (fs::exists(vm_dir_ + np("\\") + kRecoveryOpenCore)) {
        // A build that hasn't switched to 27 yet, or stopped before it did: 26 is what runs.
        std::ifstream b(root_ + np("\\runtime\\config\\") + kBuildState, std::ios::binary);
        const std::string t(std::istreambuf_iterator<char>(b), {});
        const int step = build_step_index(build_state_field(t, "step"));
        return step < 0 || step >= build_step_index("activate");
    }
    std::ifstream f(root_ + np("\\runtime\\config\\macos27.json"), std::ios::binary);
    const std::string j(std::istreambuf_iterator<char>(f), {});
    return j.find("\"macos27\":true") != std::string::npos;
}

int RuntimeHost::gpu_fault() const {
    // The whole run's log (100-250 KB): after a loss the GPU library keeps logging failed work and
    // its statistics, which pushed the loss out of a 64 KB tail, and the loss was never acted on.
    return static_cast<int>(gpu_fault_in_log(qemu_log_tail(8 * 1024 * 1024)));
}

void RuntimeHost::record_graphics_fallback(const std::string& reason) const {
    std::ofstream(root_ + np("\\runtime\\config\\graphics-fallback.json"), std::ios::trunc)
        << "{\"reason\":\"" << reason << "\",\"time\":" << static_cast<long long>(time(nullptr)) << "}\n";
    wsm::core::LogTo(root_, "runtime.log", wsm::core::LogLevel::Warn, "graphics")
        << "graphics: switched to VMware SVGA (" << reason << ")\n";
}

bool RuntimeHost::has_restore_points() const {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(vm_dir_ + np("\\snapshots"), ec))
        if (e.path().filename().string().rfind('.', 0) != 0) return true;
    return false;
}

// Why reims-ctl failed, in one line for the user.
static std::string restore_point_error(const std::string& output) {
    if (output.find("No space left") != std::string::npos || output.find("not enough space") != std::string::npos)
        return "There isn't enough free space on the drive macOS is on.";
    std::istringstream in(output);
    std::string why;
    for (std::string line; std::getline(in, line);) {
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
        if (line.empty()) continue;
        why = line;
        if (line.rfind("error", 0) == 0 || line.rfind("Error", 0) == 0) break;   // its causes follow
    }
    return why.empty() ? "The runtime's tool didn't say why." : why;
}

bool RuntimeHost::restore_points(std::vector<RestorePoint>& out, std::string& err) const {
    out.clear();
    if (!fs::exists(vm_dir_ + np("\\vm.toml"))) { err = "The macOS runtime isn't installed."; return false; }
    std::string text;
    if (reims("snapshot list " + vm_, &text) != 0) { err = restore_point_error(text); return false; }
    out = parse_restore_points(text);
    return true;
}

bool RuntimeHost::restore_point(const std::string& action, const std::string& name, std::string& err) {
    if (action != "take" && action != "restore" && action != "delete") { err = "Unknown action."; return false; }
    if (!valid_restore_point_name(name)) {
        err = "A restore point's name has 1 to 64 characters, doesn't start with a dash and has no quotation marks or backslashes.";
        return false;
    }
    if (!fs::exists(vm_dir_ + np("\\vm.toml"))) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + np("\\runtime\\config\\setup-running"))) { err = "macOS is still being set up."; return false; }
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) { err = "macOS must be shut down first."; return false; }
    if (action == "take") {
        // The disk keeps a restore point inside itself and grows with every change after it.
        std::error_code ec;
        const auto space = fs::space(vm_dir_, ec);
        if (!ec && space.available < 2000000000ull) {
            err = "There isn't enough free space on the drive macOS is on: a restore point needs at least 2 GB.";
            return false;
        }
    }
    if (!link_runtime_tools(root_, err)) return false;
    std::string text;
    if (reims("snapshot " + action + " " + vm_ + " " + command_argument(name) + (action == "take" ? "" : " --yes"), &text) == 0) return true;
    err = restore_point_error(text);
    return false;
}

bool RuntimeHost::gpu_desktop() const {
#ifdef _WIN32
    return false;
#else
    return fs::exists(root_ + "/runtime/config/gpu-desktop") && fs::exists(root_ + "/runtime/config/runtime-ready.json") &&
           graphics() == "reims-vgpu";
#endif
}

bool RuntimeHost::set_gpu_desktop(bool on, std::string& err, const std::function<void()>& ask_macos) {
#ifdef _WIN32
    (void)on; (void)ask_macos;
    err = "This mode is only available on Linux."; return false;
#else
    const std::string marker = root_ + "/runtime/config/gpu-desktop";
    if (on) {
        if (!fs::exists(root_ + "/runtime/config/runtime-ready.json")) { err = "The macOS runtime isn't installed."; return false; }
        if (graphics() != "reims-vgpu") { err = "GPU desktop needs GPU acceleration. Turn it on in Performance first."; return false; }
        if (err = desktop_session_missing(); !err.empty()) return false;
    }
    if (fs::exists(root_ + "/runtime/config/setup-running")) { err = "macOS is still being set up."; return false; }
    if (fs::exists(marker) == on) return true;
    if (pid()) {
        std::string r;
        qmp("{\"execute\":\"cont\"}", r);   // paused, macOS hears neither SSH nor the power button
        if (ask_macos) ask_macos();
        if (!shutdown(err)) return false;     // never by force for a setting
    }
    std::error_code ec;
    if (on) std::ofstream(marker) << "on\n";
    else fs::remove(marker, ec);
    if (fs::exists(marker) != on) { err = "WSM couldn't save the setting."; return false; }
    return true;
#endif
}

bool RuntimeHost::set_graphics(const std::string& mode, std::string& err, const std::function<void()>& ask_macos) {
    if (mode != "reims-vgpu" && mode != "vmware-svga") { err = "Unknown graphics mode."; return false; }
    if (!fs::exists(vm_dir_ + np("\\vm.toml"))) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + np("\\runtime\\config\\setup-running"))) { err = "macOS is still being set up."; return false; }
    if (mode == "vmware-svga" && is_macos27()) { err = "macOS 27 only runs with GPU acceleration."; return false; }
    std::error_code ec;
    if (graphics() == mode) {
        if (mode == "reims-vgpu") fs::remove(root_ + np("\\runtime\\config\\graphics-fallback.json"), ec);
        return true;
    }
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) {
        std::string r;
        qmp("{\"execute\":\"cont\"}", r);
        if (ask_macos) ask_macos();
        if (reims("stop " + vm_) != 0) reims("stop " + vm_ + " --force");
    }
    // reims-ctl makes the OpenCore image again for the other graphics' drivers.
    std::string out;
    if (reims("set " + vm_ + " --graphics " + mode, &out) != 0) { err = "WSM couldn't change the graphics."; return false; }
    // When it can't, it only warns, and back on GPU acceleration macOS then has no driver for its GPU
    // (black or unaccelerated windows, #184). Make the image here, and say so if that fails too.
    if (mode == "reims-vgpu" && (out.find("update-opencore") != std::string::npos || out.find("lacks reims-vgpu") != std::string::npos)) {
        std::string again;
        if (reims("update-opencore " + vm_, &again) != 0) {
            wsm::core::LogTo(root_, "runtime.log", wsm::core::LogLevel::Error, "runtime") << "update-opencore failed:\n" << out << again << "\n";
            err = "GPU acceleration is set, but WSM couldn't add macOS's GPU drivers. Save a diagnostic report in Help.";
            return false;
        }
    }
    if (mode == "reims-vgpu") {
        fs::remove(root_ + np("\\runtime\\config\\graphics-fallback.json"), ec);
        fs::remove(root_ + np("\\runtime\\config\\gpu-lost"), ec);
    }
    return true;
}

} // namespace wsm::runtime
