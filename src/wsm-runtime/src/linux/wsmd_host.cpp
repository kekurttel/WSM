// What WSM runs on, for logs/system.txt, logs/wsm.log and diagnostic reports.
#include "wsm/vm_guest_detect.hpp"

#include "wsm/platform/display.hpp"
#include "wsm/platform/hypervisor.hpp"
#include "wsm/platform/system.hpp"

#include <cstdio>
#include <filesystem>
#include <sstream>
#include <string>

namespace wsm::daemon {
namespace {
namespace fs = std::filesystem;
using wsm::platform::env;
using wsm::platform::read_text;

std::string first_line(const std::string& path) {
    const std::string t = read_text(path);
    return t.substr(0, t.find('\n'));
}

// The efivarfs file is four bytes of attributes and the value.
std::string secure_boot() {
    const std::string v = read_text("/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c");
    std::error_code ec;
    std::string s = v.size() >= 5 ? (v[4] ? "on" : "off") : fs::exists("/sys/firmware/efi", ec) ? "unknown" : "no (not a UEFI start)";
    // Locked down, the kernel takes no unsigned modules (NVIDIA's own driver).
    const std::string lockdown = first_line("/sys/kernel/security/lockdown");
    const auto a = lockdown.find('['), b = lockdown.find(']');
    if (a != std::string::npos && b != std::string::npos && b > a) s += ", kernel lockdown " + lockdown.substr(a + 1, b - a - 1);
    return s;
}

// "nvidia 1002:744c": each graphics card's kernel driver, which decides more than its name.
std::string graphics_drivers() {
    std::string out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/class/drm", ec)) {
        const std::string name = e.path().filename().string();
        if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) continue;
        std::error_code lec;
        const std::string driver = fs::read_symlink(e.path() / "device" / "driver", lec).filename().string();
        auto id = [&](const char* file) {
            const std::string t = first_line((e.path() / "device" / file).string());
            return t.rfind("0x", 0) == 0 ? t.substr(2) : t;
        };
        const std::string vendor = id("vendor");   // a virtual card (evdi) has none
        out += (out.empty() ? "" : ", ") + (driver.empty() ? std::string("no driver") : driver) +
               (vendor.empty() ? "" : " " + vendor + ":" + id("device"));
    }
    if (const std::string nvidia = first_line("/sys/module/nvidia/version"); !nvidia.empty()) out += " (NVIDIA " + nvidia + ")";
    return out.empty() ? "none" : out;
}

} // namespace

std::string cpu_text() {
    const auto info = wsm::platform::probe_hypervisor(false);
    return (info.vendor.empty() ? std::string("?") : info.vendor) + " / " + wsm::platform::cpu_name() + " / " +
           std::to_string(wsm::platform::logical_cpus()) + " logical processors";
}

std::string host_text() {
    std::ostringstream r;
    r << "Linux: " << wsm::platform::os_name() << ", x64\n";
    const std::string outer_vm = wsm::runtime::windows_vm_product();
    r << "Linux in a virtual machine: " << (outer_vm.empty() ? "no" : outer_vm) << "\n";
    r << "CPU: " << cpu_text() << "\n";
    const auto m = wsm::platform::memory();
    r << "Memory: " << (m.total_bytes >> 20) << " MiB, " << (m.available_bytes >> 20) << " MiB free; with swap "
      << (m.commit_available_bytes >> 20) << " MiB available\n";
    const auto kvm = wsm::platform::probe_hypervisor(true);
    r << "KVM: " << (kvm.ready() ? "ready" : "not usable (" + kvm.failed_step + (kvm.error.empty() ? "" : ": " + kvm.error) + ")")
      << ", API " << kvm.api_version << ", ignore_msrs " << (kvm.ignore_msrs ? "on" : "off") << "\n";
    r << "Secure Boot: " << secure_boot() << "\n";
    r << "Graphics drivers: " << graphics_drivers() << "\n";
    const std::string desktop = env("XDG_CURRENT_DESKTOP"), type = env("XDG_SESSION_TYPE");
    r << "Desktop: " << (desktop.empty() ? "?" : desktop) << ", session " << (type.empty() ? "?" : type)
      << (env("WAYLAND_DISPLAY").empty() ? "" : ", Wayland") << (env("DISPLAY").empty() ? "" : ", X11") << "\n";
    const auto monitors = wsm::platform::monitors();
    r << "Monitors:";
    if (monitors.empty()) r << " none found";
    for (const auto& s : monitors) {
        char scale[16];
        std::snprintf(scale, sizeof(scale), "%.2f", s.scale);
        r << (&s == &monitors.front() ? " " : "; ") << s.name << " " << s.width << "x" << s.height << " at " << scale << "x, "
          << (s.refresh_mhz + 500) / 1000 << " Hz" << (s.primary ? " (primary)" : "");
    }
    return r.str() + "\n";
}

} // namespace wsm::daemon
