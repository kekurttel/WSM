// What macOS needs of this PC (host_checks.hpp).
#include "wsm/host_checks.hpp"

#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/platform/hypervisor.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"
#include "wsm/runtime_storage.hpp"
#include "wsm/ssh_tools.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>

#include <unistd.h>

namespace wsm::runtime {
namespace {
namespace fs = std::filesystem;

std::string gb(double bytes) {
    char t[32];
    std::snprintf(t, sizeof(t), "%.1f GB", bytes / 1e9);
    return t;
}

// The distribution's package tool: ID, then the ones it says it is like ("arch" on CachyOS).
enum class Packages { Unknown, Pacman, Dnf, Apt, Zypper };
Packages packages() {
    std::string ids = " ";
    std::istringstream in(platform::read_text("/etc/os-release"));
    for (std::string line; std::getline(in, line);)
        if (line.rfind("ID=", 0) == 0 || line.rfind("ID_LIKE=", 0) == 0)
            for (const char c : line.substr(line.find('=') + 1) + " ") if (c != '"' && c != '\'') ids += c;
    auto is = [&](const char* id) { return ids.find(" " + std::string(id) + " ") != std::string::npos; };
    if (is("arch")) return Packages::Pacman;
    if (is("debian") || is("ubuntu")) return Packages::Apt;
    if (is("fedora") || is("rhel")) return Packages::Dnf;
    if (is("suse") || is("opensuse")) return Packages::Zypper;
    return Packages::Unknown;
}

std::string install_command(const char* pacman, const char* dnf, const char* apt, const char* zypper) {
    switch (packages()) {
        case Packages::Pacman: return *pacman ? std::string("sudo pacman -S --needed ") + pacman : "";
        case Packages::Dnf: return *dnf ? std::string("sudo dnf install ") + dnf : "";
        case Packages::Apt: return *apt ? std::string("sudo apt install ") + apt : "";
        case Packages::Zypper: return *zypper ? std::string("sudo zypper install ") + zypper : "";
        case Packages::Unknown: break;
    }
    return {};
}

// The Vulkan driver of the graphics card that is there.
std::string vulkan_command() {
    bool nvidia = false, amd = false, intel = false;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/class/drm", ec)) {
        const std::string vendor = platform::read_text((e.path() / "device" / "vendor").string());
        nvidia = nvidia || vendor.rfind("0x10de", 0) == 0;
        amd = amd || vendor.rfind("0x1002", 0) == 0;
        intel = intel || vendor.rfind("0x8086", 0) == 0;
    }
    if (nvidia) return install_command("nvidia-utils", "", "", "");   // elsewhere the driver's own setup
    if (amd) return install_command("vulkan-radeon", "mesa-vulkan-drivers", "mesa-vulkan-drivers", "libvulkan_radeon");
    if (intel) return install_command("vulkan-intel", "mesa-vulkan-drivers", "mesa-vulkan-drivers", "libvulkan_intel");
    return {};
}

std::string build_command(const std::string& root) {
    const std::string script = core::wsm_asset(root, "scripts/build-reims-vgpu.sh");
    std::error_code ec;
    return fs::exists(script, ec) ? shell_word(script) + " --root " + shell_word(root) : "";
}

// The interfaces the Wayland compositor offers, asked in the wire protocol itself: get_registry,
// then a sync whose answer ends the list. Creates nothing on the screen.
std::vector<std::string> wayland_globals(bool& connected) {
    std::vector<std::string> names;
    std::string display = platform::env("WAYLAND_DISPLAY");
    connected = false;
    if (display.empty()) return names;
    if (display[0] != '/') display = platform::env("XDG_RUNTIME_DIR") + "/" + display;
    const platform::Socket s = platform::connect_unix(display, 3000);
    if (s == platform::kInvalidSocket) return names;
    const uint32_t hello[] = {1, (12u << 16) | 1, 2,    // wl_display.get_registry -> object 2
                              1, (12u << 16) | 0, 3};   // wl_display.sync -> object 3
    std::string in;
    char buf[4096];
    if (platform::send_all(s, hello, sizeof(hello)))
        for (long n; (n = platform::recv_some(s, buf, sizeof(buf))) > 0;) {
            in.append(buf, static_cast<size_t>(n));
            size_t at = 0;
            bool last = false;
            while (in.size() - at >= 8) {
                uint32_t head[2];
                std::memcpy(head, in.data() + at, 8);
                const size_t size = head[1] >> 16;
                if (size < 8 || in.size() - at < size) break;
                if (head[0] == 3) last = true;
                uint32_t length = 0;
                if (head[0] == 2 && (head[1] & 0xffff) == 0 && size >= 16) std::memcpy(&length, in.data() + at + 12, 4);   // global(name, interface, version)
                if (length > 1 && length <= size - 16) names.emplace_back(in.data() + at + 16, length - 1);
                at += size;
            }
            in.erase(0, at);
            if (last) { connected = true; break; }
        }
    platform::close_socket(s);
    return names;
}

} // namespace

std::string shell_word(const std::string& text) {
    if (!text.empty() && text.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/._-+:@%,") == std::string::npos)
        return text;
    std::string out = "'";
    for (const char c : text) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

std::string installer_command(const std::string& root) {
    const std::string tool = core::wsm_tool(root, "reims-util");
    if (::access(tool.c_str(), X_OK) != 0) return {};
    return shell_word(tool) + " offline-installer 26.7.3 -o " + shell_word(root + "/runtime/reims-ctl/installers");
}

std::vector<HostCheck> host_checks(const std::string& root) {
    std::vector<HostCheck> out;
    using State = HostCheck::State;
    auto check = [&](bool ok, bool needed, const std::string& name, const std::string& text, const std::string& problem, const std::string& fix = {}) {
        if (ok) out.push_back({State::Good, name, text, {}});
        else out.push_back({needed ? State::Bad : State::Note, name, problem, fix});
    };
    std::error_code ec;
    const std::string join_kvm = "sudo usermod -aG kvm \"$USER\"";

    const auto kvm = platform::probe_hypervisor();
    check(kvm.ready(), true, "KVM", "ready (" + kvm.vendor + ")", platform::hypervisor_message(kvm),
          kvm.failed_step == "device" ? (kvm.vendor == "AuthenticAMD" ? "sudo modprobe kvm_amd" : "sudo modprobe kvm_intel")
          : kvm.failed_step == "access" ? join_kvm : "");
    const auto gpu = core::probe_primary_gpu();
    check(gpu.vulkan_supported, true, "Vulkan",
          gpu.name + ", Vulkan " + std::to_string(gpu.vulkan_api_major) + "." + std::to_string(gpu.vulkan_api_minor),
          "No GPU with Vulkan was found. Install your GPU's Vulkan driver (nvidia-utils, vulkan-radeon or vulkan-intel on Arch).", vulkan_command());
    if (!fs::exists("/dev/udmabuf", ec)) check(false, false, "udmabuf", "", "/dev/udmabuf is missing. Frames are copied without it.", "sudo modprobe udmabuf");
    else check(::access("/dev/udmabuf", R_OK | W_OK) == 0, false, "udmabuf", "ready", "Your user may not open /dev/udmabuf (group kvm). Frames are copied without it.", join_kvm);

    const std::string ctl = core::wsm_tool(root, "reims-ctl"), qemu = core::runtime_qemu(root);
    check(::access(ctl.c_str(), X_OK) == 0, true, "reims-ctl", ctl, "reims-ctl, which runs macOS, is missing (looked for " + ctl + ").", build_command(root));
    check(::access(qemu.c_str(), X_OK) == 0, true, "QEMU", qemu, "The runtime's QEMU is missing (looked for " + qemu + ").", build_command(root));
    check(ssh_tools_available(), true, "OpenSSH", "ssh, scp and ssh-keygen found", ssh_tools_missing_message(),
          install_command("openssh", "openssh-clients", "openssh-client", "openssh-clients"));

    bool wayland = false;
    const auto globals = wayland_globals(wayland);
    const std::string x11 = platform::env("DISPLAY"), desktop = platform::env("XDG_CURRENT_DESKTOP");
    if (wayland) check(true, true, "Display", "Wayland (" + platform::env("WAYLAND_DISPLAY") + (desktop.empty() ? "" : ", " + desktop) + ")", "");
    else check(!x11.empty(), true, "Display", "X11 (" + x11 + ")", "No desktop session: neither WAYLAND_DISPLAY nor DISPLAY leads to one.");
    auto offers = [&](const char* name) { return std::find(globals.begin(), globals.end(), name) != globals.end(); };
    if (wayland)
        check(offers("ext_data_control_manager_v1") || offers("zwlr_data_control_manager_v1"), false, "Clipboard", "shared with macOS (data-control)",
              "This compositor has no data-control protocol: the clipboard goes through X11" + std::string(x11.empty() ? ", which isn't there either." : "."));
    else if (!x11.empty()) check(true, false, "Clipboard", "shared with macOS (X11)", "");

    std::string pipewire = platform::env("PIPEWIRE_REMOTE");
    if (pipewire.empty()) pipewire = "pipewire-0";
    if (pipewire[0] != '/') pipewire = platform::env("XDG_RUNTIME_DIR") + "/" + pipewire;
    const platform::Socket sound = platform::connect_unix(pipewire, 2000);
    check(sound != platform::kInvalidSocket, false, "PipeWire", "running", "PipeWire isn't running: Mac apps have no sound.",
          "systemctl --user enable --now pipewire.socket");
    platform::close_socket(sound);

    const std::string storage = runtime_storage_path(root).string();
    const auto free = static_cast<double>(platform::disk_free_bytes(storage));
    const bool installed = fs::exists(fs::path(root) / "runtime" / "config" / "runtime-ready.json", ec);
    check(free >= (installed ? 5e9 : 40e9), !installed, "Disk", gb(free) + " free in " + storage,
          "Only " + gb(free) + " free in " + storage + (installed ? "." : ": setup needs about 40 GB."));
    return out;
}

std::string host_checks_json(const std::vector<HostCheck>& checks) {
    auto text = [](const std::string& s) {
        std::string o = "\"";
        for (const char c : s) {
            if (c == '"' || c == '\\') o += '\\';
            o += static_cast<unsigned char>(c) < 0x20 ? ' ' : c;
        }
        return o + "\"";
    };
    std::string o = "[";
    for (const auto& c : checks)
        o += (o.size() > 1 ? "," : "") + std::string("{\"name\":") + text(c.name) + ",\"state\":\"" +
             (c.state == HostCheck::State::Good ? "ok" : c.state == HostCheck::State::Note ? "note" : "fail") + "\",\"text\":" + text(c.text) +
             ",\"fix\":" + text(c.fix) + "}";
    return o + "]";
}

} // namespace wsm::runtime
