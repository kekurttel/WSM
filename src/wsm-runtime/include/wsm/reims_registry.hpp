#pragma once
#ifdef _WIN32
#include <cwchar>
#endif
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace wsm::runtime {
// Legacy installations use reims-ctl's shared registry. New installations get a registry
// under their own root, persisted by the directory so it survives the VM being created.
inline bool should_isolate_reims_registry(const std::filesystem::path& root) {
    std::error_code ec;
    const auto registry = root / "runtime" / "config" / "reims-ctl";
    if (std::filesystem::is_directory(registry, ec)) return true;
    ec.clear();
    return !std::filesystem::exists(root / "runtime" / "reims-ctl" / "vms" / "wsm-default" / "vm.toml", ec) && !ec;
}

// The same folder, as this system compares paths.
inline bool same_vm_folder(const std::filesystem::path& a, const std::filesystem::path& b) {
#ifdef _WIN32
    return _wcsicmp(a.lexically_normal().c_str(), b.lexically_normal().c_str()) == 0;
#else
    // Where the storage folder is a link, reims-ctl may have written the folder it leads to.
    std::error_code e1, e2;
    return a.lexically_normal() == b.lexically_normal() ||
           (std::filesystem::weakly_canonical(a, e1) == std::filesystem::weakly_canonical(b, e2) && !e1 && !e2);
#endif
}
// reims-ctl's list (vms.toml) names `vm` at exactly `vm_dir`, whose vm.toml is gone: reims-ctl
// calls that VM broken and refuses to create it again, so setup stopped at 2 % on every try (#303).
// Anything else (another folder, a drive that isn't there) isn't this installation's to clear.
inline bool registration_is_stale(const std::filesystem::path& registry, const std::string& vm,
                                  const std::filesystem::path& vm_dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (fs::exists(vm_dir / "vm.toml", ec) || ec) return false;
    if (!fs::is_directory(vm_dir.parent_path(), ec)) return false;
    std::ifstream in(registry, std::ios::binary);
    std::string line, name, dir;
    auto matches = [&] {
        return name == vm && !dir.empty() &&
               same_vm_folder(fs::path(std::u8string(dir.begin(), dir.end())), vm_dir);
    };
    // The quoted value of `key = "..."` or `key = '...'`, the two ways reims-ctl writes one.
    auto value = [&line](const char* key) {
        std::string out;
        if (line.rfind(std::string(key) + " = ", 0) != 0) return out;
        const size_t open = line.find_first_of("\"'");
        const size_t close = open == std::string::npos ? open : line.find_last_of(line[open]);
        if (close == std::string::npos || close == open) return out;
        out = line.substr(open + 1, close - open - 1);
        if (line[open] == '"')
            for (size_t i = 0; (i = out.find("\\\\", i)) != std::string::npos; ++i) out.erase(i, 1);
        return out;
    };
    while (std::getline(in, line)) {
        if (line.rfind("[[vm]]", 0) == 0) {
            if (matches()) return true;
            name.clear(); dir.clear();
        } else if (auto v = value("name"); !v.empty()) name = v;
        else if (auto d = value("dir"); !d.empty()) dir = d;
    }
    return matches();
}

// Moves what is left of a VM without its vm.toml out of the way: reims-ctl only creates a VM in an
// empty folder. Nothing is deleted (a disk.qcow2 in there can still hold someone's macOS).
// True when the folder is free; `kept` names the moved one, if there was anything to move.
inline bool set_aside_broken_vm(const std::filesystem::path& vm_dir, std::filesystem::path& kept) {
    namespace fs = std::filesystem;
    std::error_code ec;
    kept.clear();
    if (fs::exists(vm_dir / "vm.toml", ec) || ec) return false;
    if (!fs::exists(vm_dir, ec)) return !ec;
    if (fs::is_empty(vm_dir, ec)) return true;
    if (ec) return false;
    for (int i = 1; i < 100; ++i) {
        fs::path to = vm_dir;
        to += ".old-" + std::to_string(i);
        if (fs::exists(to, ec) || ec) continue;
        fs::rename(vm_dir, to, ec);
        if (ec) return false;
        kept = to;
        return true;
    }
    return false;
}
}
