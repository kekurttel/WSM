#pragma once
// macOS 27 runtimes (built from macOS 26 with Liberator's kit, see src/wsm-guest/macos27).
//
// Two things WSM does differently for them:
// - "Remove macOS 26": macOS 27 is laid down next to the 26 it was built from, in the same APFS
//   container. Once 27 has booted to its desktop, the user can delete 26 (about 60 GB). The work
//   runs inside 27 (wsm27-remove-26.sh); WSM only reads its "WSM27-REMOVE26:" lines.
// - Recovery: 26's Recovery is the only one on the disk, and it only starts under 26's OpenCore
//   configuration (under 27's it stops on the verbose text screen). A 27 runtime therefore keeps
//   opencore-recovery.qcow2 (26's configuration) next to opencore.qcow2, and WSM points the VM at
//   it for Recovery boots only.
#include "wsm/qemu_extra_args.hpp"

#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

namespace wsm::runtime {

inline constexpr const char* kRecoveryOpenCore = "opencore-recovery.qcow2";
inline constexpr const char* kRemove26Script = "wsm27-remove-26.sh";

struct Remove26Report {
    bool ok = false;            // DONE, or NOTHING (26 was already gone)
    bool nothing = false;       // no macOS 26 on the disk
    bool dry_run = false;       // the script only listed what it would delete
    bool recovery_kept = false; // 26's Recovery folder was put back
    uint64_t frees_mb = 0;      // from GROUP (dry run) or DONE
    std::vector<std::string> volumes;
    std::string error;          // FAIL's text, or why the output made no sense
};

inline Remove26Report parse_remove26_output(const std::string& out) {
    Remove26Report r;
    std::istringstream lines(out);
    const std::string tag = "WSM27-REMOVE26: ";
    bool done = false, any = false;
    auto number = [](const std::string& s, size_t from) -> uint64_t {
        uint64_t v = 0; bool seen = false;
        for (size_t i = from; i < s.size(); ++i) {
            if (s[i] >= '0' && s[i] <= '9') { v = v * 10 + static_cast<uint64_t>(s[i] - '0'); seen = true; }
            else if (seen) break;
        }
        return v;
    };
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto at = line.find(tag);
        if (at == std::string::npos) continue;
        any = true;
        const std::string body = line.substr(at + tag.size());
        auto starts = [&](const char* word) { return body.rfind(word, 0) == 0; };
        if (starts("FAIL")) { r.error = body.size() > 5 ? body.substr(5) : "macOS 26 couldn't be removed."; }
        else if (starts("NOTHING")) { r.nothing = true; }
        else if (starts("VOLUME ")) { r.volumes.push_back(body.substr(7)); }
        else if (starts("GROUP ")) { const auto f = body.find(" frees "); if (f != std::string::npos) r.frees_mb = number(body, f + 7); }
        else if (starts("DRYRUN")) { r.dry_run = true; }
        else if (starts("RECOVERY restored")) { r.recovery_kept = true; }
        else if (starts("DONE")) { done = true; const auto f = body.find("freed "); if (f != std::string::npos) r.frees_mb = number(body, f + 6); }
    }
    if (!r.error.empty()) return r;
    if (!any) { r.error = "macOS didn't run WSM's removal script."; return r; }
    r.ok = r.nothing || done || (r.dry_run && !r.volumes.empty());
    if (!r.ok) r.error = "The removal stopped before it finished.";
    return r;
}

// vm.toml with [q35]'s `opencore = "..."` set to `file` (a name in the VM's folder). Returns the
// text unchanged when there is no such line, so a caller can tell nothing was switched.
inline std::string set_toml_opencore(const std::string& toml, const std::string& file) {
    std::string out; out.reserve(toml.size() + file.size());
    std::istringstream lines(toml);
    bool in_q35 = false, done = false;
    for (std::string line; std::getline(lines, line);) {
        const bool cr = !line.empty() && line.back() == '\r';
        std::string text = cr ? line.substr(0, line.size() - 1) : line;
        const auto first = text.find_first_not_of(" \t");
        if (first != std::string::npos && text[first] == '[') in_q35 = text.compare(first, 6, "[q35]") == 0;
        if (in_q35 && !done && first != std::string::npos && text.compare(first, 8, "opencore") == 0) {
            const auto rest = text.find_first_not_of(" \t", first + 8);
            if (rest != std::string::npos && text[rest] == '=') {
                text = text.substr(0, first) + "opencore = \"" + file + "\"";
                done = true;
            }
        }
        out += text;
        if (cr) out += '\r';
        out += '\n';
    }
    if (!toml.empty() && toml.back() != '\n' && !out.empty()) out.pop_back();
    return done ? out : toml;
}

// The `opencore = "..."` file named in [q35], or "" when there is none.
inline std::string toml_opencore(const std::string& toml) {
    std::istringstream lines(toml);
    bool in_q35 = false;
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        if (line[first] == '[') { in_q35 = line.compare(first, 6, "[q35]") == 0; continue; }
        if (!in_q35 || line.compare(first, 8, "opencore") != 0) continue;
        const auto eq = line.find('=', first + 8);
        if (eq == std::string::npos || line.find_first_not_of(" \t", first + 8) != eq) continue;
        const auto a = line.find('"', eq), b = a == std::string::npos ? a : line.find('"', a + 1);
        if (b != std::string::npos) return line.substr(a + 1, b - a - 1);
    }
    return {};
}

// A product version string from `sw_vers -productVersion` that is macOS 27 or later.
inline bool is_macos27_or_later(const std::string& version) {
    size_t i = version.find_first_not_of(" \t\r\n");
    if (i == std::string::npos) return false;
    int major = 0; bool seen = false;
    for (; i < version.size() && version[i] >= '0' && version[i] <= '9'; ++i) { major = major * 10 + (version[i] - '0'); seen = true; if (major > 1000) return false; }
    return seen && major >= 27;
}

// ---- Building macOS 27 from a running macOS 26 (Settings > macOS 27 > Build).
// wsm27-build.sh does the work inside 26, one step per call, and prints
// "WSM27-BUILD: OK|STARTED|RUNNING|FAIL <step> [detail]" lines; the host (macos27_build.cpp)
// runs the steps in this order, reboots after "sip" said REBOOT and after "activate", and keeps
// the step it reached in runtime\config\macos27-build.json, so a restart of WSM or Windows
// carries on where it stopped. 27 then starts by itself with 26 still installed: its OpenCore
// config is named WSM27 and 26's boot entry is hidden for that name only (.contentVisibility
// "WSM27:Disabled", tested 2026-12-08), so 26's own config, kept for Recovery, still starts 26.
inline constexpr const char* kBuildScript = "wsm27-build.sh";
inline constexpr const char* kBuildState = "macos27-build.json";
inline constexpr const char* kBuildMarker = "macos27-building";     // in runtime\config while a build runs
inline constexpr const char* kWorkDisk = "wsm27-work.qcow2";
inline constexpr uint64_t kWorkDiskGiB = 120;
inline constexpr uint64_t kBuildFreeGiB = 100;    // on the runtime's drive: IPSW, unpacked OS, 27's volumes

struct BuildStep {
    const char* id;
    const char* label;     // what Settings shows while it runs
    bool guest;            // a wsm27-build.sh step (else done by WSM on Windows)
    bool background;       // started, then polled with "status <step>"
    int minutes;           // give up after this long
};

inline const std::vector<BuildStep>& build_steps() {
    static const std::vector<BuildStep> steps = {
        {"preflight", "Checking this PC", false, false, 5},
        {"workdisk", "Adding a temporary work disk", false, false, 15},
        {"prepare", "Preparing macOS 26", true, false, 15},
        {"sip", "Changing macOS 26's start-up settings", true, false, 30},
        {"fetch", "Downloading Liberator", true, true, 180},
        {"collections", "Building macOS 27's kernel files", true, true, 360},
        {"stage", "Preparing macOS 27's start-up files", true, false, 30},
        {"laydown", "Downloading and installing macOS 27 (27 GB)", true, true, 900},
        {"install", "Installing Liberator into macOS 27", true, true, 180},
        {"fixconfig", "Setting up WSM's graphics for macOS 27", true, false, 15},
        {"data", "Setting up sign-in for macOS 27", true, false, 30},
        {"activate", "Switching the start-up disk to macOS 27", true, false, 15},
        {"firstboot", "Starting macOS 27 for the first time", false, false, 90},
        {"finish", "Finishing", false, false, 60},
    };
    return steps;
}

inline int build_step_index(const std::string& id) {
    const auto& s = build_steps();
    for (size_t i = 0; i < s.size(); ++i) if (id == s[i].id) return static_cast<int>(i);
    return -1;
}

struct BuildLine {
    enum Kind { None, Ok, Started, Running, Fail } kind = None;
    bool reboot = false;     // OK ... REBOOT: macOS has to restart before the next step
    std::string detail;
};

// The last "WSM27-BUILD:" line about `step` in a script's output.
inline BuildLine parse_build_output(const std::string& out, const std::string& step) {
    BuildLine r;
    std::istringstream lines(out);
    static const std::string tag = "WSM27-BUILD: ";
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto at = line.find(tag);
        if (at == std::string::npos) continue;
        std::istringstream w(line.substr(at + tag.size()));
        std::string kind, id;
        w >> kind >> id;
        if (id != step) continue;
        std::string rest;
        std::getline(w, rest);
        if (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
        BuildLine b;
        if (kind == "OK") b.kind = BuildLine::Ok;
        else if (kind == "STARTED") b.kind = BuildLine::Started;
        else if (kind == "RUNNING") b.kind = BuildLine::Running;
        else if (kind == "FAIL") b.kind = BuildLine::Fail;
        else continue;
        b.reboot = b.kind == BuildLine::Ok && (rest == "REBOOT" || rest.rfind("REBOOT ", 0) == 0);
        b.detail = rest;
        r = b;
    }
    return r;
}

// ---- Bringing 26's apps into 27 (wsm27-apps.sh).
inline constexpr const char* kAppsScript = "wsm27-apps.sh";
inline constexpr const char* kAppsState = "macos27-apps.json";   // in runtime\config once it ran
inline constexpr const char* kIpswName = "UniversalMac_27.2_26B123_Restore.ipsw";
inline constexpr uint64_t kIpswBytes = 25595669503ull;

struct AppsReport {
    enum Kind { None, Running, Done, Fail } kind = None;
    int brought = 0;
    std::string detail;      // Running: the app being copied; Fail: why
    std::string no_room;     // Done: apps left out for space
    std::string failed;      // Done: apps that couldn't be copied
};

inline AppsReport parse_apps_output(const std::string& out) {
    AppsReport r;
    std::istringstream lines(out);
    static const std::string tag = "WSM27-APPS: ";
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto at = line.find(tag);
        if (at == std::string::npos) continue;
        const std::string body = line.substr(at + tag.size());
        const auto sp = body.find(' ');
        const std::string word = body.substr(0, sp), rest = sp == std::string::npos ? "" : body.substr(sp + 1);
        AppsReport n;
        if (word == "RUNNING" || word == "STARTED") { n.kind = AppsReport::Running; n.detail = rest; }
        else if (word == "FAIL") { n.kind = AppsReport::Fail; n.detail = rest; }
        else if (word == "DONE") {
            n.kind = AppsReport::Done;
            const auto a = rest.find('|'), b = a == std::string::npos ? a : rest.find('|', a + 1);
            if (b == std::string::npos) continue;
            for (char c : rest.substr(0, a)) if (c >= '0' && c <= '9') n.brought = n.brought * 10 + (c - '0');
            n.no_room = rest.substr(a + 1, b - a - 1);
            n.failed = rest.substr(b + 1);
        } else continue;
        r = n;
    }
    return r;
}

// QEMU options that attach the work disk as a second virtio disk (macOS formats it "WSMWork").
inline std::string work_disk_extra_args(const std::string& qcow2_path) {
    return "-drive " + qemu_extra_arg("file=" + qemu_option_path(qcow2_path) + ",if=none,id=wsmwork,format=qcow2,cache=writeback") +
           " -device virtio-blk-pci,drive=wsmwork";
}

inline std::string build_json_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (c == '\n') o += "\\n";
        else if (static_cast<unsigned char>(c) >= 0x20) o += c;
    }
    return o;
}

// runtime\config\macos27-build.json: {"step":"laydown","state":"running|failed|done","error":"..."}
inline std::string build_state_json(const std::string& step, const std::string& state, const std::string& error,
                                    const std::string& detail = {}) {
    return "{\"step\":\"" + build_json_escape(step) + "\",\"state\":\"" + build_json_escape(state) +
           "\",\"error\":\"" + build_json_escape(error) + "\",\"detail\":\"" + build_json_escape(detail) + "\"}";
}

inline std::string build_state_field(const std::string& json, const std::string& key) {
    const std::string k = "\"" + key + "\":\"";
    const auto a = json.find(k);
    if (a == std::string::npos) return {};
    std::string v;
    for (size_t i = a + k.size(); i < json.size() && json[i] != '"'; ++i) {
        if (json[i] == '\\' && i + 1 < json.size()) { ++i; v += json[i] == 'n' ? '\n' : json[i]; }
        else v += json[i];
    }
    return v;
}

} // namespace wsm::runtime
