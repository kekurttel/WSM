#pragma once
#include <fstream>
#include <iterator>
#include <string>
#ifndef _WIN32
#include "wsm/platform/dirs.hpp"
#include <cstdint>
#include <cstdio>
#include <system_error>
#endif

namespace wsm::runtime {
inline std::string qemu_extra_arg(const std::string& value) {
    std::string quoted = "'";
    for (char c : value) quoted += c == '\'' ? "'\\''" : std::string(1, c);
    return quoted + "'";
}
inline std::string qemu_option_path(std::string value) {
    std::string result;
    for (char c : value) {
#ifdef _WIN32
        if (c == '\\') c = '/';   // an ordinary character in a Linux file name
#endif
        result += c;
        if (c == ',') result += ',';
    }
    return result;
}
// The folder of the VM's sockets as QEMU gets it. Linux allows a socket's path 107 bytes and QEMU
// refuses a longer one, so a VM in a deep folder is reached through a short link to that folder
// (link_socket_dir makes it before each start). The sockets are in the VM's folder either way.
inline std::string qemu_socket_dir(const std::string& vm_dir) {
#ifndef _WIN32
    if (vm_dir.size() + sizeof("/wsm-cap.sock") > 108) {
        uint64_t h = 14695981039346656037ull;   // FNV-1a: the same folder always gets the same link
        for (unsigned char c : vm_dir) { h ^= c; h *= 1099511628211ull; }
        char name[24];
        std::snprintf(name, sizeof(name), "vm-%016llx", static_cast<unsigned long long>(h));
        return (wsm::platform::runtime_dir() / name).string();
    }
#endif
    return vm_dir;
}
#ifndef _WIN32
inline bool link_socket_dir(const std::string& vm_dir, std::string& err) {
    namespace fs = std::filesystem;
    const fs::path dir = qemu_socket_dir(vm_dir);
    if (dir == fs::path(vm_dir)) return true;
    std::error_code ec;
    if (fs::is_symlink(dir, ec) && fs::read_symlink(dir, ec) == fs::path(vm_dir)) return true;
    if (dir.string().size() + sizeof("/wsm-cap.sock") <= 108) {
        if (fs::is_symlink(dir, ec)) fs::remove(dir, ec);
        fs::create_directory_symlink(vm_dir, dir, ec);
        if (!ec) return true;
    }
    err = "The path of the macOS runtime's folder is too long for QEMU's control sockets (" + vm_dir +
          "). Move the WSM folder to a shorter path, then try again.";
    return false;
}
#endif
// The QMP socket WSM needs in every extra-args set it gives reims-ctl, at <vm_dir>\qmp.sock:
// reims-ctl since 2026-12-14 keeps its own in %TEMP%, and WSM's status, pause, shutdown, setup
// screenshots and clicks all use this one. (A one-display VM's device, displays=1 without a
// connected state, is WSM's patch in reims-ctl's qemu.rs.)
//
// Linux: reims-ctl makes <vm_dir>/qmp.sock itself while that path is shorter than 100 bytes, and two
// monitors on one path would leave the first unreachable. WSM adds one only for a deeper folder.
inline bool reims_ctl_makes_qmp(const std::string& vm_dir) {
#ifdef _WIN32
    (void)vm_dir;
    return false;
#else
    return vm_dir.size() + sizeof("/qmp.sock") - 1 < 100;
#endif
}
inline std::string wsm_base_extra_args(const std::string& vm_dir) {
    if (reims_ctl_makes_qmp(vm_dir)) return {};
    return " -qmp " + qemu_extra_arg("unix:" + qemu_option_path(qemu_socket_dir(vm_dir)) + "/qmp.sock,server=on,wait=off");
}
// The runtime's own options, from the 96 % first boot on (RuntimeHost keeps them up to date later).
inline std::string first_boot_extra_args(const std::string& vm_dir) {
    const std::string d = qemu_option_path(qemu_socket_dir(vm_dir));
    return "-vnc 127.0.0.1:15,display=gfx -set drive.disk.detect-zeroes=on -set drive.disk.l2-cache-size=32M"
           " -qmp " + qemu_extra_arg("unix:" + d + "/wsm-in.sock,server=on,wait=off") +
           " -qmp " + qemu_extra_arg("unix:" + d + "/wsm-cap.sock,server=on,wait=off") +
           wsm_base_extra_args(vm_dir);
}
// Does vm.toml give QEMU the QMP socket WSM talks to? One written by WSM 0.2.7 or older doesn't:
// reims-ctl made that socket itself then. Without it setup can't see a runtime that is running.
inline bool has_wsm_qmp(const std::string& toml, const std::string& vm_dir) {
    // The runtime's other sockets still name the folder it was in before it was moved here.
    if (reims_ctl_makes_qmp(vm_dir))
        return toml.find("/wsm-cap.sock") == std::string::npos ||
               toml.find("unix:" + qemu_option_path(qemu_socket_dir(vm_dir)) + "/wsm-cap.sock") != std::string::npos;
    return toml.find("unix:" + qemu_option_path(qemu_socket_dir(vm_dir)) + "/qmp.sock") != std::string::npos;
}
// The extra args to set before setup starts the VM, or "" when vm.toml's are right already.
inline std::string setup_extra_args(const std::string& toml, const std::string& vm_dir) {
    const bool account_stage = toml.find("wsmpayload") != std::string::npos || toml.find("wsm-cap.sock") != std::string::npos;
    const bool installing = toml.find("cache.no-flush=on") != std::string::npos;
    if ((account_stage || installing) && has_wsm_qmp(toml, vm_dir)) return {};
    // Past the install the disk holds macOS: options that flush, never the install's no-flush.
    if (account_stage) return first_boot_extra_args(vm_dir);
    return "-set drive.disk.l2-cache-size=32M -set drive.disk.cache.no-flush=on" + wsm_base_extra_args(vm_dir);
}
inline std::string payload_extra_args(const std::string& directory) {
    return "-drive " + qemu_extra_arg("if=none,id=wsmpayload,driver=vvfat,dir=" + qemu_option_path(directory) +
        ",fat-type=16,label=WSMPAYLOAD,read-only=on") +
        " -device usb-storage,bus=xhci.0,drive=wsmpayload,removable=on";
}
}
