#pragma once
// RuntimeHost — the single owner of the macOS runtime's lifecycle.
//
// Every start and stop goes through reims-ctl, so there is exactly one definition of the
// runtime (vm.toml) and one QEMU command line. (The older VmManager built a second, different
// command line; two launch paths let a second runtime start on the same disk.)
//
// Fast app start. A full RAM snapshot (QMP savevm/loadvm) is not available: the GPU device,
// reims-graphics-pci, registers a migration blocker because its state lives in the host GPU.
// So WSM keeps the runtime warm instead:
//   - Running: an app is open.
//   - Paused (QMP "stop"): no app open; vCPUs stop, so no CPU is used. Resume is instant.
//   - Off: after a longer idle period, the runtime shuts down cleanly and its memory is freed.
//     The next app start boots macOS (cold start).
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include "wsm/platform/path.hpp"
#include "wsm/restore_points.hpp"

namespace wsm::runtime {

enum class RtState { NotInstalled, Off, Starting, Running, Paused, Stopping };

struct RtStatus {
    RtState state = RtState::Off;
    uint32_t pid = 0;
    uint64_t working_set_mb = 0;
    uint64_t private_mb = 0;     // QEMU's own memory (macOS's RAM is mapped apart): what a leak grows
    bool qmp_reachable = false;
};

class RuntimeHost {
public:
    explicit RuntimeHost(std::string wsm_root, std::string vm = "wsm-default");

    RtStatus status() const;
    // Running afterwards (resumes a paused runtime or boots one). Returns ms taken.
    bool ensure_running(std::string& err, uint64_t* took_ms = nullptr);
    bool pause(std::string& err);
    bool resume(std::string& err);
    bool shutdown(std::string& err);           // graceful, falls back to power-off after timeout
    // Runtime stopped: rewrites its disk image without the free space (and compressed), which
    // takes a 128 GB-sized image of ~25 GB of data down to roughly 10 GB. Minutes; keeps the
    // old file until the new one is complete and checked.
    bool compact(std::string& err, uint64_t* before_bytes = nullptr, uint64_t* after_bytes = nullptr);
    // Restore points (reims-ctl snapshot). action: "take", "restore" (everything since is lost) or
    // "delete"; macOS must be shut down. The disk keeps them inside itself, so compact() refuses
    // while there are any: the rewritten disk would hold none.
    bool restore_points(std::vector<RestorePoint>& out, std::string& err) const;
    bool restore_point(const std::string& action, const std::string& name, std::string& err);
    bool has_restore_points() const;
    // WSM's QEMU profile for this runtime ("1", "2-trial", "2", "2-ahci"; see apply_profile).
    std::string profile_state() const;
    // After a boot on a trial profile: keep it when macOS came up, else go back to SATA.
    void confirm_disk_profile(bool came_up);
    bool qmp(const std::string& json, std::string& resp, uint32_t timeout_ms = 3000) const;
    std::string vm_dir() const { return vm_dir_; }
    // Settings > Resources: CPU cores and memory for the runtime, from vm.toml.
    void resources(int& cpus, uint64_t& memory_mib) const;
    // Saves new values; they apply at the runtime's next start.
    bool set_resources(int cpus, uint64_t memory_mib, std::string& err);
    // The Mac screen's size, "<width>x<height>" (vm.toml [display] resolution), applied at the
    // next start. macOS draws a sharp HiDPI desktop on its own from 3840 pixels wide. The runtime's
    // display has no window, so the size also goes to reims-vgpu as REIMS_VGPU_HEADLESS_MODE.
    std::string display_resolution() const;
    bool set_display_resolution(const std::string& resolution, std::string& err);
    // Graphics (graphics_fallback.hpp): "reims-vgpu" (GPU acceleration) or "vmware-svga"
    // (compatible, no GPU). Switching stops a running runtime; it starts again on the next app.
    std::string graphics() const;
    // ask_macos shuts macOS down over SSH first: the power button alone can wait forever on an
    // unsaved-document dialog, and QEMU is ended by force when macOS is still up after it.
    bool set_graphics(const std::string& mode, std::string& err, const std::function<void()>& ask_macos = {});
    // GPU desktop mode (Linux; runtime\config\gpu-desktop): the engine shows the whole macOS desktop
    // in its own window, drawn by the GPU, and WSM makes no windows for the Mac apps. True only while
    // it can apply: macOS installed, with GPU acceleration.
    bool gpu_desktop() const;
    // VNC for other devices on the network, with the password in that file (off without it).
    bool lan_vnc() const;
    bool lan_vnc_open() const;   // the same without a password
    std::string lan_vnc_password_file() const;
    // Shuts macOS down first (ask_macos as in set_graphics); it applies at the next start. False, with
    // the reason in `err`, without a desktop session the engine could open its window in.
    bool set_gpu_desktop(bool on, std::string& err, const std::function<void()>& ask_macos = {});
    // A macOS 27 runtime (it keeps 26's OpenCore image for Recovery): GPU only.
    bool is_macos27() const;
    // Which of the two starts (opencore_switch.hpp). macOS must be shut down.
    bool switch_macos(bool to26, std::string& err);
    // The newest GPU fault in the current QEMU log, a wsm::runtime::GpuFault.
    int gpu_fault() const;
    std::string qemu_log_tail(size_t bytes) const;
    // runtime\config\graphics-fallback.json: WSM chose VMware SVGA by itself, and why.
    void record_graphics_fallback(const std::string& reason) const;
    std::string qmp_socket() const { return vm_dir_ + wsm::platform::np("\\qmp.sock"); }
    // Building macOS 27 (macos27_build.cpp): a temporary second disk, created empty and attached
    // (attach true) or detached and deleted (attach false). The runtime must be off.
    bool set_work_disk(bool attach, std::string& err);
    bool has_work_disk() const;

private:
    int reims(const std::string& args, std::string* out = nullptr) const;
    void apply_profile();
    std::string wsm_extra_args() const;   // WSM's QEMU options, plus the work disk while it is attached          // once per runtime: WSM's QEMU options (VNC frames, zero detection)
    // Moves the SSH forward to a free port when another program holds the configured one.
    void ensure_free_ssh_port();
    uint32_t pid() const;

    std::string root_, vm_, vm_dir_, reims_ctl_;
    mutable std::mutex mu_;
};

const char* rt_state_name(RtState s);

// Linux: a package or upstream's install-ctl.sh can keep the runtime's QEMU outside the WSM folder
// (<prefix>/lib/wsm/reims-ctl, ~/.local/share/reims-ctl). Links it into <root>/runtime/reims-ctl when
// it is missing there. False, and what to install in `err`, when there are none
// anywhere. On Windows they are always in the WSM folder: true.
bool link_runtime_tools(const std::string& root, std::string& err);

#ifndef _WIN32
// Runs `reims-ctl <args>` for this WSM folder; the exit code, or -1 when it couldn't start (`output`
// then says why). `on_output` gets everything printed so far, each time there is more.
int run_reims_ctl(const std::string& root, const std::string& args, std::string& output,
                  const std::function<void(const std::string&)>& on_output = {});
// reims-ctl's path, "" when it isn't installed.
std::string find_reims_ctl(const std::string& root);
// Whether a program started from here can open a window: "" or what is missing. The engine only runs
// without its window then, which nobody would see.
std::string desktop_session_missing();
// The folder of reims-ctl's list of VMs (vms.toml): this WSM folder's own, unless
// REIMS_CTL_CONFIG_DIR names another.
std::string reims_registry_dir(const std::string& root);
#endif

} // namespace wsm::runtime
