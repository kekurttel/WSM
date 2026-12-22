#pragma once
// Which macOS a runtime with both macOS 26 and 27 starts. Both are on the one disk; what differs is
// the OpenCore image vm.toml names in [q35]: 27's hides 26's boot entry, 26's own starts 26. Used by
// Settings ("Go back to macOS 26" and back) and for Recovery boots, which need 26's image.
//
// reims-ctl writes "opencore.img" (and "opencore.qcow2") itself when it updates the GPU drivers in
// the image vm.toml names, and refuses to start a VM whose folder has an opencore.img that isn't
// that image. So each system's image is kept under a name of its own while the other one runs:
// opencore-26.* and opencore-27.* (.img raw, .qcow2 qcow2).
//
// Order of writes: the parked copy is complete before vm.toml names the other image, and vm.toml
// is replaced in one step. A crash at any point leaves a vm.toml that names a whole image.
#include "wsm/macos27.hpp"
#include "wsm/platform/path.hpp"
#ifndef _WIN32
#include "wsm/sparse_copy.hpp"
#endif

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

namespace wsm::runtime {

using wsm::platform::np;

inline constexpr const char* kMacos26Active = "macos26-active";   // in the VM's folder: 27's runtime runs 26

// vm.toml with [q35]'s `key = "..."` set to `value`; unchanged when [q35] has no such line.
inline std::string set_q35_string(const std::string& toml, const std::string& key, const std::string& value) {
    std::string out;
    bool in_q35 = false, done = false;
    for (size_t at = 0; at < toml.size();) {
        const size_t nl = toml.find('\n', at);
        const size_t end = nl == std::string::npos ? toml.size() : nl;
        std::string line = toml.substr(at, end - at);
        const bool cr = !line.empty() && line.back() == '\r';
        if (cr) line.pop_back();
        const auto first = line.find_first_not_of(" \t");
        if (first != std::string::npos) {
            if (line[first] == '[') in_q35 = line.compare(first, 6, "[q35]") == 0;
            else if (in_q35 && !done && line.compare(first, key.size(), key) == 0) {
                const auto eq = line.find_first_not_of(" \t", first + key.size());
                if (eq != std::string::npos && line[eq] == '=') {
                    line = line.substr(0, first) + key + " = \"" + value + "\"";
                    done = true;
                }
            }
        }
        out += line;
        if (cr) out += '\r';
        if (nl == std::string::npos) break;
        out += '\n';
        at = nl + 1;
    }
    return done ? out : toml;
}

inline bool opencore_is_raw(const std::string& file) {
    return file.size() > 4 && file.compare(file.size() - 4, 4, ".img") == 0;
}

// vm.toml naming `file` with its format, or "" when it has no line for either: a raw image opened
// as qcow2 (or the other way round) doesn't start.
inline std::string toml_with_opencore(const std::string& toml, const std::string& file) {
    const std::string format = opencore_is_raw(file) ? "raw" : "qcow2";
    const std::string t = set_q35_string(set_q35_string(toml, "opencore", file), "opencore_format", format);
    if (toml_opencore(t) != file || t.find("opencore_format = \"" + format + "\"") == std::string::npos) return {};
    return t;
}

inline std::string read_vm_toml(const std::string& vm_dir) {
    std::ifstream f(vm_dir + np("\\vm.toml"), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

// Whether a runtime that has macOS 27 starts 26 now.
inline bool macos26_active(const std::string& vm_dir) {
    const std::string file = toml_opencore(read_vm_toml(vm_dir));
    if (file.rfind("opencore-27", 0) == 0) return false;
    if (file.rfind("opencore-26", 0) == 0) return true;
    return std::filesystem::exists(vm_dir + np("\\") + kMacos26Active);   // reims-ctl renamed 26's image since
}

// The kept image of a system ("26" or "27"), or "". Raw first: reims-ctl only turns qcow2 into raw.
inline std::string kept_opencore(const std::string& vm_dir, const std::string& system) {
    for (const char* ext : {".img", ".qcow2"})
        if (std::filesystem::exists(vm_dir + np("\\opencore-") + system + ext)) return "opencore-" + system + ext;
    if (system == "26" && std::filesystem::exists(vm_dir + np("\\") + kRecoveryOpenCore)) return kRecoveryOpenCore;
    return {};
}

// A whole copy under `to`, replacing it in one step.
inline bool copy_whole(const std::string& from, const std::string& to) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string tmp = to + ".tmp";
#ifdef _WIN32
    fs::copy_file(from, tmp, fs::copy_options::overwrite_existing, ec);
#else
    if (!copy_file_sparse(from, tmp)) ec = std::make_error_code(std::errc::io_error);
#endif
    if (!ec) fs::rename(tmp, to, ec);
    if (!ec) return true;
    std::error_code ignored;
    fs::remove(tmp, ignored);
    return false;
}

// Makes the runtime start macOS 26 (to26) or 27. macOS must be shut down. Doing nothing because it
// already starts that one is a success.
inline bool switch_opencore(const std::string& vm_dir, bool to26, std::string& err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string marker = vm_dir + np("\\") + kMacos26Active;
    if (macos26_active(vm_dir) == to26) return true;
    const std::string toml = read_vm_toml(vm_dir), active = toml_opencore(toml);
    const std::string now = to26 ? "27" : "26", then = to26 ? "26" : "27";
    if (active.empty() || active.find_first_of("\\/:") != std::string::npos || !fs::exists(vm_dir + np("\\") + active)) {
        err = "WSM couldn't read which start-up files macOS uses."; return false;
    }
    std::string next = kept_opencore(vm_dir, then);
    if (next.empty()) { err = "macOS " + then + "'s start-up files aren't there."; return false; }
    if (next == kRecoveryOpenCore) {   // stays as it is: reims-ctl may change the one that starts
        if (!copy_whole(vm_dir + np("\\") + next, vm_dir + np("\\opencore-26.qcow2"))) {
            err = "WSM couldn't copy macOS 26's start-up files."; return false;
        }
        next = "opencore-26.qcow2";
    }
    const std::string parked = "opencore-" + now + (opencore_is_raw(active) ? ".img" : ".qcow2");
    if (active != parked && !copy_whole(vm_dir + np("\\") + active, vm_dir + np("\\") + parked)) {
        err = "WSM couldn't keep a copy of macOS " + now + "'s start-up files."; return false;
    }
    // An older raw image of this system would be taken before the qcow2 one just kept.
    if (!opencore_is_raw(parked) && fs::exists(vm_dir + np("\\opencore-") + now + ".img")) {
        fs::rename(vm_dir + np("\\opencore-") + now + ".img", vm_dir + np("\\opencore-") + now + ".older", ec);
        if (ec) { err = "WSM couldn't set an older start-up file aside."; return false; }
    }
    const std::string text = toml_with_opencore(toml, next), tmp = vm_dir + np("\\vm.toml.tmp");
    if (text.empty()) { err = "WSM couldn't change which macOS starts."; return false; }
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        o << text;
        o.close();
        if (!o) { err = "WSM couldn't write the runtime's settings."; return false; }
    }
    fs::rename(tmp, vm_dir + np("\\vm.toml"), ec);
    if (ec) { err = "WSM couldn't write the runtime's settings."; return false; }
    if (to26) std::ofstream(marker, std::ios::trunc) << "26\n";
    else fs::remove(marker, ec);
    // Its copy is kept; reims-ctl wants no opencore.img here that vm.toml doesn't name.
    if (active == "opencore.img") fs::remove(vm_dir + np("\\") + active, ec);
    return true;
}

} // namespace wsm::runtime
