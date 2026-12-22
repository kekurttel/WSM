#include "wsm/vm_manager.hpp"

#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"
#ifndef _WIN32
#include "wsm/platform/hypervisor.hpp"
#include "wsm/platform/process.hpp"
#endif

#include <deque>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace wsm::core {

#ifdef _WIN32
VmManager::~VmManager() {
    if (process_handle_) {
        CloseHandle(static_cast<HANDLE>(process_handle_));
        process_handle_ = nullptr;
    }
    if (log_file_handle_) {
        CloseHandle(static_cast<HANDLE>(log_file_handle_));
        log_file_handle_ = nullptr;
    }
}
#else
namespace {
platform::Process* child(void* handle) { return static_cast<platform::Process*>(handle); }
} // namespace

VmManager::~VmManager() { delete child(process_handle_); }   // QEMU goes on, as on Windows
#endif

std::string VmManager::build_qemu_command(const VmConfig& cfg) const {
    std::ostringstream cmd;
    // QEMU reads "," in an option's value as the next option: a path's own comma is written twice.
    auto opt = [](std::string path) {
        for (size_t i = 0; (i = path.find(',', i)) != std::string::npos; i += 2) path.insert(i, 1, ',');
        return path;
    };
    cmd << "\"" << cfg.qemu_binary << "\" "
        << "-name \"" << cfg.name << "\" "
        << "-machine q35,memory-backend=ram,max-ram-below-4g=1G "
        << "-object memory-backend-ram,id=ram,size=" << cfg.ram_mb << "M,share=on ";

#ifdef _WIN32
    if (cfg.enable_whpx) {
        cmd << "-accel whpx ";
    }
#else
    // Asked now, not left to QEMU's own "-accel kvm -accel tcg": macOS on TCG is many times slower,
    // so status and logs must know which one runs. A thread per vCPU, 1 GiB of translated code.
    const bool kvm = cfg.enable_whpx && platform::probe_hypervisor(true).ready();
    cmd << (kvm ? "-accel kvm " : "-accel tcg,thread=multi,tb-size=1024 ");
#endif

    // Verified macOS Tahoe 26 CPU + PCI topology (matches reims-ctl slot assignments)
    cmd << "-m " << cfg.ram_mb << "M "
        << "-cpu Skylake-Client-noTSX-IBRS,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,"
           "+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,+xsaveopt,check "
        << "-smp " << cfg.vcpus << ",sockets=1,cores=" << cfg.vcpus << ",threads=1 "
        << "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
        << "-global ICH9-LPC.disable_s3=1 "
        << "-device pcie-root-port,bus=pcie.0,addr=0x1,slot=1,speed=16,width=32 ";

    if (!cfg.smc_osk.empty()) {
        cmd << "-device isa-applesmc,osk=\"" << cfg.smc_osk << "\" ";
    }

    cmd << "-smbios type=2 "
        << "-smbios type=17,speed=2666,memory_type=26 "
        << "-drive if=pflash,format=raw,readonly=on,file=\"" << opt(cfg.ovmf_code_path) << "\" "
        << "-drive if=pflash,format=raw,file=\"" << opt(cfg.ovmf_vars_path) << "\" ";

    // Storage on explicit PCI slot 0x2 (avoids collision with pcie-root-port at 0x1)
    cmd << "-device ich9-ahci,id=sata,addr=0x2 ";
    if (std::filesystem::exists(cfg.opencore_disk)) {
        cmd << "-drive id=OpenCore,if=none,format=qcow2,file=\"" << opt(cfg.opencore_disk) << "\" "
            << "-device ide-hd,bus=sata.2,drive=OpenCore,bootindex=1 ";
    }
    if (std::filesystem::exists(cfg.system_disk)) {
        cmd << "-drive id=MacHDD,if=none,format=qcow2,cache.no-flush=on,file=\"" << opt(cfg.system_disk) << "\" "
            << "-device ide-hd,bus=sata.3,drive=MacHDD,rotation_rate=1 ";
    }

    // Paravirtualized GPU (reims-graphics-pci, PCI 1234:5247 -> Metal2Vulkan)
    // CRITICAL: -vga none prevents QEMU from attaching default VGA to pcie.0 slot 0x1!
    if (cfg.enable_reims_vgpu) {
        cmd << "-vga none "
            << "-device reims-graphics-pci,id=gfx,bus=pcie.0,addr=0x4,resolution="
            << cfg.display_width << "x" << cfg.display_height;
        if (std::filesystem::exists(cfg.reims_rom_path)) {
            cmd << ",romfile=\"" << opt(cfg.reims_rom_path) << "\"";
        }
        cmd << " ";
    } else {
        cmd << "-vga std ";
    }

    if (cfg.headless) {
        cmd << "-display none ";
    }

    // USB HID for keyboard & pointer injection on explicit PCI slot 0x5
    cmd << "-device qemu-xhci,id=xhci,addr=0x5,conditional-intr-mapping=on,p2=7,p3=7 "
        << "-device usb-kbd,bus=xhci.0 "
        << "-device usb-tablet,bus=xhci.0 ";

    // Networking on explicit PCI slot 0x3 with hostfwd for WSM agent (4445) & SSH (2222)
    cmd << "-netdev user,id=net0,ipv6=off,"
        << "hostfwd=tcp:127.0.0.1:" << cfg.agent_port << "-:" << cfg.agent_port << ","
        << "hostfwd=tcp:127.0.0.1:" << cfg.ssh_forward_port << "-:22 "
        << "-device virtio-net-pci,netdev=net0,addr=0x3 ";

    // The host's sound + VirtIO audio on explicit PCI slot 0x7
#ifdef _WIN32
    cmd << "-audiodev dsound,id=snd0 "
#else
    cmd << "-audiodev pipewire,id=snd0 "
#endif
        << "-device virtio-sound-pci,id=audio,audiodev=snd0,addr=0x7,streams=1 ";

    // QMP control socket on localhost TCP + guest serial log
    cmd << "-qmp tcp:127.0.0.1:" << cfg.qmp_port << ",server=on,wait=off "
        << "-serial file:\"" << opt(cfg.log_dir) << platform::kPathSep << opt(cfg.name) << "-serial.log\"";

    return cmd.str();
}

std::string VmManager::read_qemu_log_tail(size_t max_lines) const {
    if (qemu_log_path_.empty() || !std::filesystem::exists(qemu_log_path_)) return {};
    std::ifstream f(qemu_log_path_);
    if (!f) return {};
    std::deque<std::string> lines;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        if (lines.size() > max_lines) lines.pop_front();
    }
    std::ostringstream oss;
    for (size_t i = 0; i < lines.size(); ++i) {
        oss << lines[i];
        if (i + 1 < lines.size()) oss << "\n";
    }
    return oss.str();
}

bool VmManager::start(const VmConfig& cfg, std::string& err) {
    // Check live process status first so stale crashed handles don't block restart
#ifdef _WIN32
    if (process_handle_) {
        DWORD code = 0;
        if (GetExitCodeProcess(static_cast<HANDLE>(process_handle_), &code) && code == STILL_ACTIVE) {
            err = "VM is already running (PID " + std::to_string(pid_) + ").";
            return false;
        }
        CloseHandle(static_cast<HANDLE>(process_handle_));
        process_handle_ = nullptr;
        pid_ = 0;
    }
    if (log_file_handle_) {
        CloseHandle(static_cast<HANDLE>(log_file_handle_));
        log_file_handle_ = nullptr;
    }
#else
    if (process_handle_) {
        if (child(process_handle_)->running()) {
            err = "VM is already running (PID " + std::to_string(pid_) + ").";
            return false;
        }
        delete child(process_handle_);
        process_handle_ = nullptr;
        pid_ = 0;
    }
#endif

    if (!std::filesystem::exists(cfg.qemu_binary)) {
        err = "QEMU binary not found: " + cfg.qemu_binary;
        last_error_ = err;
        return false;
    }
    if (!std::filesystem::exists(cfg.opencore_disk) || !std::filesystem::exists(cfg.system_disk)) {
        err = "macOS virtual disk or OpenCore image not found. Provision macOS in macOS Setup first.";
        last_error_ = err;
        state_ = VmState::NotInstalled;
        return false;
    }

    // Guard against duplicate instance already listening on QMP port
    {
        std::string probe;
        config_ = cfg;
        if (send_qmp_command("{\"execute\":\"query-status\"}", probe)) {
            err = "Another QEMU instance is already listening on QMP port " + std::to_string(cfg.qmp_port) + ".";
            last_error_ = err;
            return false;
        }
    }

    std::filesystem::create_directories(cfg.log_dir);
    qemu_log_path_ = cfg.log_dir + platform::kPathSep + cfg.name + "-qemu.log";
    last_cmdline_ = build_qemu_command(cfg);

#ifdef _WIN32
    if (cfg.headless) {
        SetEnvironmentVariableA("REIMS_VGPU_WINDOW", "0");
    } else {
        SetEnvironmentVariableA("REIMS_VGPU_WINDOW", "1");
    }
    SetEnvironmentVariableA("REIMS_VGPU_LOG", "info");

    // Redirect QEMU stdout and stderr directly to qemu_log_path_ for real crash diagnostics
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE hLog = CreateFileA(
        qemu_log_path_.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &sa,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    if (hLog != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hLog;
        si.hStdError = hLog;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }

    PROCESS_INFORMATION pi{};
    std::string mutable_cmd = last_cmdline_;
    BOOL ok = CreateProcessA(
        nullptr,
        mutable_cmd.data(),
        nullptr,
        nullptr,
        hLog != INVALID_HANDLE_VALUE ? TRUE : FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi
    );

    if (!ok) {
        DWORD e = GetLastError();
        if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
        err = "CreateProcessA failed for QEMU (Win32 error " + std::to_string(e) + ")";
        last_error_ = err;
        state_ = VmState::Crashed;
        return false;
    }

    CloseHandle(pi.hThread);
    process_handle_ = pi.hProcess;
    log_file_handle_ = (hLog != INVALID_HANDLE_VALUE) ? hLog : nullptr;
    pid_ = pi.dwProcessId;
    last_exit_code_ = 0;
    start_tick_ms_ = platform::tick_ms();
    state_ = VmState::Starting;
    last_error_.clear();

    // Wait briefly (600 ms) to catch immediate startup failures (bad args, locked disk, WHPX/GPU error)
    DWORD wait = WaitForSingleObject(pi.hProcess, 600);
    if (wait == WAIT_OBJECT_0) {
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        last_exit_code_ = code;
        state_ = VmState::Crashed;
        std::string tail = read_qemu_log_tail(12);
        err = "QEMU exited immediately (code " + std::to_string(code) + "): " +
              (tail.empty() ? "no stderr output" : tail);
        last_error_ = err;
        return false;
    }
#else
    platform::SpawnOptions spawn;
    spawn.argv = platform::split_command_line(last_cmdline_);
    spawn.env = {{"REIMS_VGPU_WINDOW", cfg.headless ? "0" : "1"}, {"REIMS_VGPU_LOG", "info"}};
    spawn.out_file = qemu_log_path_;
    spawn.merge_err = true;
    // The VM outlives this program, as it does on Windows.
    spawn.owned = false;
    spawn.die_with_parent = false;
    spawn.new_session = true;
    std::string why;
    platform::Process qemu = platform::Process::spawn(spawn, &why);
    if (!qemu) {
        err = "QEMU couldn't be started: " + why;
        last_error_ = err;
        state_ = VmState::Crashed;
        return false;
    }
    process_handle_ = new platform::Process(std::move(qemu));
    pid_ = static_cast<uint32_t>(child(process_handle_)->pid());
    last_exit_code_ = 0;
    start_tick_ms_ = platform::tick_ms();
    state_ = VmState::Starting;
    last_error_.clear();

    // Wait briefly (600 ms) to catch immediate startup failures (bad args, locked disk, KVM/GPU error)
    if (const auto code = child(process_handle_)->wait(600)) {
        last_exit_code_ = static_cast<uint32_t>(*code);
        state_ = VmState::Crashed;
        const std::string tail = read_qemu_log_tail(12);
        err = "QEMU exited immediately (code " + std::to_string(*code) + "): " + (tail.empty() ? "no stderr output" : tail);
        last_error_ = err;
        return false;
    }
#endif

    state_ = VmState::Booting;
    return true;
}

bool VmManager::send_qmp_command(const std::string& json_cmd, std::string& response) const {
    const platform::Socket sock = platform::connect_loopback(config_.qmp_port, 1500);
    if (sock == platform::kInvalidSocket) return false;

    char buf[4096];
    platform::recv_some(sock, buf, sizeof(buf) - 1);

    const std::string caps = "{\"execute\":\"qmp_capabilities\"}\n";
    platform::send_all(sock, caps.data(), caps.size());
    platform::recv_some(sock, buf, sizeof(buf) - 1);

    const std::string payload = json_cmd + "\n";
    platform::send_all(sock, payload.data(), payload.size());
    const long n = platform::recv_some(sock, buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        response = buf;
    }

    platform::close_socket(sock);
    return n > 0;
}

bool VmManager::stop_graceful(uint32_t timeout_ms) {
    if (!process_handle_) return true;
    state_ = VmState::Stopping;
    std::string resp;
    send_qmp_command("{\"execute\":\"system_powerdown\"}", resp);

#ifdef _WIN32
    DWORD wait = WaitForSingleObject(static_cast<HANDLE>(process_handle_), timeout_ms);
    if (wait == WAIT_OBJECT_0) {
        CloseHandle(static_cast<HANDLE>(process_handle_));
        process_handle_ = nullptr;
        if (log_file_handle_) {
            CloseHandle(static_cast<HANDLE>(log_file_handle_));
            log_file_handle_ = nullptr;
        }
        pid_ = 0;
        state_ = VmState::Stopped;
        return true;
    }
#else
    if (child(process_handle_)->wait(timeout_ms)) {
        delete child(process_handle_);
        process_handle_ = nullptr;
        pid_ = 0;
        state_ = VmState::Stopped;
        return true;
    }
#endif
    return force_terminate();
}

bool VmManager::force_terminate() {
    if (!process_handle_) {
        state_ = VmState::Stopped;
        return true;
    }
#ifdef _WIN32
    TerminateProcess(static_cast<HANDLE>(process_handle_), 1);
    WaitForSingleObject(static_cast<HANDLE>(process_handle_), 3000);
    CloseHandle(static_cast<HANDLE>(process_handle_));
    process_handle_ = nullptr;
    if (log_file_handle_) {
        CloseHandle(static_cast<HANDLE>(log_file_handle_));
        log_file_handle_ = nullptr;
    }
#else
    child(process_handle_)->kill();
    child(process_handle_)->wait(3000);
    delete child(process_handle_);
    process_handle_ = nullptr;
#endif
    pid_ = 0;
    state_ = VmState::Stopped;
    return true;
}

bool VmManager::save_snapshot(const std::string& tag, std::string& err) {
    std::string resp;
    std::string cmd = "{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"savevm " + tag + "\"}}";
    if (!send_qmp_command(cmd, resp)) {
        err = "QMP savevm failed";
        return false;
    }
    return true;
}

bool VmManager::load_snapshot(const std::string& tag, std::string& err) {
    std::string resp;
    std::string cmd = "{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"loadvm " + tag + "\"}}";
    if (!send_qmp_command(cmd, resp)) {
        err = "QMP loadvm failed";
        return false;
    }
    return true;
}

VmStatus VmManager::status(bool guest_agent_connected) const {
    VmStatus st{};
    st.state = state_;
    st.pid = pid_;
    st.last_exit_code = last_exit_code_;
    st.last_error = last_error_;
    st.qemu_log_path = qemu_log_path_;
    st.qemu_cmdline = last_cmdline_;

    if (!process_handle_) {
        if (!config_.system_disk.empty() && !std::filesystem::exists(config_.system_disk)) {
            st.state = VmState::NotInstalled;
        }
        return st;
    }

#ifdef _WIN32
    DWORD code = 0;
    const bool ended = GetExitCodeProcess(static_cast<HANDLE>(process_handle_), &code) && code != STILL_ACTIVE;
#else
    const auto exited = child(process_handle_)->wait(0);
    const bool ended = exited.has_value();
    const uint32_t code = static_cast<uint32_t>(exited.value_or(0));
#endif
    if (ended) {
        st.last_exit_code = code;
        st.state = (code == 0) ? VmState::Stopped : VmState::Crashed;
        if (code != 0 && st.last_error.empty()) {
            std::string tail = read_qemu_log_tail(10);
            st.last_error = "QEMU exited with code " + std::to_string(code) +
                            (tail.empty() ? "" : ": " + tail);
        }
    } else {
        st.uptime_ms = platform::tick_ms() - start_tick_ms_;
        std::string resp;
        st.qmp_reachable = send_qmp_command("{\"execute\":\"query-status\"}", resp);
        if (guest_agent_connected) {
            st.state = VmState::Ready;
        } else if (st.qmp_reachable) {
            st.state = VmState::WaitingForGuest;
        } else {
            st.state = VmState::Booting;
        }
    }
    return st;
}

} // namespace wsm::core
