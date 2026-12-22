#pragma once
// Automated, invisible macOS provisioning for WSM.
//
// Apple offers no unattended install for non-Apple hardware, so the provisioner drives macOS
// Recovery itself over QMP (keyboard + screendump) inside a runtime whose window is parked
// off-screen. The user only ever sees the setup wizard's progress.
//
// Install target selection is by device identity, never by path guessing: the system disk is
// erased by identifier with a fixed volume name, and `installer`/`startosinstall` only run
// after `diskutil info` confirms that name is a mounted, writable volume. (Guessing
// /Volumes/Untitled is what made the old script install "at base path /" and fail with
// "can't create the folder //Install.XXXX".)
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wsm::runtime {

enum class ProvState {
    Idle, Preparing, Downloading, CreatingRuntime, BootingRecovery, PreparingDisk,
    CopyingInstaller, Installing, FirstBoot, Finishing, Ready, Failed
};

struct ProvSnapshot {
    ProvState state = ProvState::Idle;
    double percent = 0;
    std::string title, detail, error;
};

struct ProvPlan {
    bool reuse_installer = false;
    bool whpx_ready = false;
    std::string whpx_problem;                // what to tell the user when !whpx_ready
    bool emulated = false;                   // arm64 PC (or REIMS_ACCEL=tcg): macOS runs emulated, slower
    std::string installer_path, macos_name = "macOS Tahoe";
    uint64_t download_bytes = 0, disk_needed_bytes = 0, free_bytes = 0;
    std::string drive;
    std::string drive_kind;                  // "nvme", "ssd", "hdd", "usb" or "" (unknown)
    std::string fast_drive, fast_drive_kind;  // a faster drive with room for setup, if the chosen one is slow
    uint64_t fast_drive_free = 0;
    int minutes = 45;
    // Linux: no installer image yet. WSM never downloads one there: the user chooses a
    // macOS-*-offline-installer.img in setup or with `wsm setup --installer <file>`.
    bool installer_required = false;
};

class Provisioner {
public:
    explicit Provisioner(std::string wsm_root);
    ~Provisioner();

    ProvPlan plan() const;                        // discovery: reusable installers, space, sizes
    bool begin(bool license_accepted, std::string& err);
    ProvSnapshot snapshot() const;
    std::string to_json() const;
    bool busy() const { return running_.load(); }
    // Runs only the first-boot setup (WSM's user, SSH key, auto-login, sudo) against an installed
    // runtime, in the background: repairs a runtime WSM can't log in to, and tests the step on a
    // copy (vm/ssh_port of that copy). Progress and result come through snapshot().
    bool repair_first_boot(const std::string& vm, int ssh_port, std::string& err);

private:
    void run();
    void set(ProvState s, double pct, const std::string& title, const std::string& detail = {});
    void fail(const std::string& why);
    bool step_create_runtime();
    bool clear_broken_runtime(const std::string& create_output);
    bool step_boot_recovery(bool* setup_detected = nullptr);
    bool step_install();
    bool step_wait_first_boot();
    bool step_first_boot_setup();   // user, SSH, auto-login, sudo: from the disk's own Recovery
    bool step_finish();

    // first-boot setup helpers
    bool make_payload(std::string& dir, std::string& err);
    bool boot_into_recovery();      // OpenCore Cmd+R hotkey, then Terminal (Shift+Cmd+T)
    bool restart_vm();              // power off, wait for QEMU to be gone, start (retried)
    struct SetupLock {              // runtime\config\setup-running while setup drives the VM
        explicit SetupLock(const std::string& root);
        ~SetupLock();
        std::string path_;
    };
    bool ssh_ok(uint32_t timeout_ms, bool require_desktop = true) const;
    bool ssh_signin_status(uint32_t timeout_ms, std::string& summary) const;
    bool request_guest_restart() const;
    bool skip_setup_assistant_via_ssh() const;
    void apply_install_io_profile();
    bool wait_for_first_sign_in();
    bool click_blue_button(int* clicked_step = nullptr); // Apple's first-run "Get Started"/"Continue", if on screen

    // helpers
    int reims(const std::string& args, std::string* out = nullptr) const;
    void find_installer(ProvPlan& p) const;       // a complete image: reuse_installer, installer_path, macos_name
    bool installer_required() const;
    bool vm_running() const;
    bool vm_process_alive() const;
    uint64_t runtime_free_bytes() const;
    bool out_of_space(uint64_t reserve_bytes);
    bool recover_paused_setup_vm();
    bool screen_dump(std::vector<uint8_t>& rgb, int& w, int& h) const;
    double screen_fraction_nonblack() const;
    bool open_recovery_terminal();
    bool pass_recovery_language_picker();         // true when it was on screen and is gone now
    bool terminal_visible() const;                // Terminal's window is on the guest screen
    bool guest_shell(const std::string& cmd, const std::string& failure_log = {}); // types into Recovery Terminal
    bool wait_for_marker(const std::string& marker_file, int timeout_s, const std::function<void(int)>& tick);
    uint64_t disk_bytes() const;
public:
    const std::string& vm_dir() const { return vm_dir_; }
    void log(const std::string& line) const;
private:

    std::string root_, vm_dir_, reims_ctl_, qemu_img_, share_dir_;
    std::string vm_ = "wsm-default";
    int ssh_port_ = 2222;
    int setup_crash_restarts_ = 0;
    std::atomic<bool> recovery_failed_{false};   // the next retry starts Recovery afresh
    // How many times longer setup's waits are: 4 where the runtime is emulated (arm64 PCs, TCG),
    // which boots and installs macOS several times slower than WHPX; 1 otherwise.
    int slow_ = 1;
    bool install_interrupted_ = false;            // step_wait_first_boot found the guest back in Recovery
    // How many times slower Recovery Terminal typing is paced: raised when a typed command
    // arrived garbled (keystrokes lost to a guest that polled the keyboard late, #170).
    int type_pace_ = 1;
    mutable std::mutex mu_;
    mutable ProvSnapshot snap_;
    std::atomic<bool> running_{false};
    std::thread worker_;
};

const char* prov_state_name(ProvState s);

} // namespace wsm::runtime
