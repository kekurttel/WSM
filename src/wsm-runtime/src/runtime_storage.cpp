#include "wsm/runtime_storage.hpp"
#include "wsm/event_log.hpp"
#include "wsm/platform/path.hpp"
#include "wsm/platform/system.hpp"
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#else
#include "wsm/ssh_private_key.hpp"
#endif
#include <fstream>
#include <stdexcept>
#include <vector>
#include <cstring>
#include <cctype>
#include <algorithm>
#include <cwctype>
#include <iterator>

namespace wsm::runtime {
namespace fs = std::filesystem;
#ifndef _WIN32
namespace detail {   // linux/runtime_storage.cpp
std::string storage_folder_problem(const fs::path& folder);
bool holds_sockets(const fs::path& folder);
bool drive_away(const fs::path& target, const std::string& mount);
}
#endif
namespace {
#ifndef _WIN32
// `link`, an empty folder, becomes a link to `target`.
bool junction(const fs::path& link, const fs::path& target) {
    std::error_code ec;
    fs::remove(link, ec);
    if (ec) return false;
    fs::create_directory_symlink(fs::absolute(target), link, ec);
    if (!ec) return true;
    std::error_code ignored;
    fs::create_directory(link, ignored);
    return false;
}
bool is_link(const fs::path& path) {
    std::error_code ec;
    return fs::is_symlink(path, ec);
}
bool empty_plain_directory(const fs::path& path) {
    std::error_code ec;
    if (fs::symlink_status(path, ec).type() == fs::file_type::not_found) return true;
    return !is_link(path) && fs::is_directory(path) && fs::is_empty(path);
}
bool reachable(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec);
}
// A link or an empty folder, never what a link leads to or a folder's files.
bool remove_link(const fs::path& path) {
    std::error_code ec;
    return fs::remove(path, ec) && !ec;
}
#else
bool remove_link(const fs::path& path) { return RemoveDirectoryW(path.c_str()) != FALSE; }
bool junction(const fs::path& link, const fs::path& target) {
    const std::wstring substitute = L"\\??\\" + fs::absolute(target).wstring();
    const std::wstring print = fs::absolute(target).wstring();
    const size_t substitute_bytes = substitute.size() * sizeof(wchar_t);
    const size_t print_bytes = print.size() * sizeof(wchar_t);
    const size_t path_bytes = substitute_bytes + print_bytes + 4;
    if (path_bytes + 16 > MAXIMUM_REPARSE_DATA_BUFFER_SIZE) return false;
    std::vector<unsigned char> buffer(16 + path_bytes, 0);
    const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
    const WORD fields[] = {static_cast<WORD>(8 + path_bytes), 0, 0,
        static_cast<WORD>(substitute_bytes), static_cast<WORD>(substitute_bytes + 2),
        static_cast<WORD>(print_bytes)};
    std::memcpy(buffer.data(), &tag, 4);
    std::memcpy(buffer.data() + 4, fields, sizeof(fields));
    std::memcpy(buffer.data() + 16, substitute.c_str(), substitute_bytes + 2);
    std::memcpy(buffer.data() + 18 + substitute_bytes, print.c_str(), print_bytes + 2);
    HANDLE h = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD returned = 0;
    const bool ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, buffer.data(),
        static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr) != FALSE;
    CloseHandle(h);
    return ok;
}
bool empty_plain_directory(const fs::path& path) {
    const auto attrs = GetFileAttributesW(path.c_str());
    return attrs == INVALID_FILE_ATTRIBUTES ||
        (!(attrs & FILE_ATTRIBUTE_REPARSE_POINT) && fs::is_directory(path) && fs::is_empty(path));
}
// The link (or folder) at `path` can be opened through: false for a link whose folder is gone.
bool reachable(const fs::path& path) {
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}
bool is_link(const fs::path& path) {
    const auto attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT);
}
#endif
// A small file can be written, read back and removed in `dir`.
bool writable(const fs::path& dir) {
    const auto probe = dir / ".wsm-write-test";
    {
        std::ofstream f(probe, std::ios::binary | std::ios::trunc);
        if (!(f << "wsm")) return false;
    }
    std::ifstream in(probe, std::ios::binary);
    std::string back; in >> back; in.close();
    std::error_code ec;
    fs::remove(probe, ec);
    return back == "wsm" && !ec;
}
const char* kNames[] = {"vms", "installers", "tmp"};
std::vector<fs::path> link_sources(const fs::path& root) {
    return {root / "runtime/reims-ctl/vms", root / "runtime/reims-ctl/installers", root / "cache/tmp"};
}
// The location stops being the selected one; the file is kept (renamed) for diagnostics.
void forget_selected_location(const fs::path& root) {
    std::error_code ec;
    const auto file = root / "runtime/config/storage-path.txt";
#ifndef _WIN32
    fs::remove(root / "runtime/config/storage-mount.txt", ec);
#endif
    if (fs::exists(file, ec)) fs::rename(file, root / ("runtime/config/storage-path.txt.unused-" + std::to_string(wsm::platform::tick_ms())), ec);
}
#ifndef _WIN32
// Two names of one folder compare equal: links on the way are followed.
fs::path::string_type folded(const fs::path& path) {
    std::error_code ec;
    const auto real = fs::weakly_canonical(fs::absolute(path), ec);
    return (ec ? fs::absolute(path) : real).lexically_normal().native();
}
// Where the drive of the chosen folder was mounted, so a missing folder on a drive that isn't there
// is told from a deleted one.
void remember_mount(const fs::path& root, const fs::path& target) {
    std::error_code ec;
    fs::create_directories(root / "runtime/config", ec);
    std::ofstream(root / "runtime/config/storage-mount.txt", std::ios::binary | std::ios::trunc) << runtime_storage_volume(target) << "\n";
}
#else
std::wstring folded(const fs::path& path) {
    auto value = fs::absolute(path).lexically_normal().make_preferred().wstring();
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return value;
}
#endif
}

fs::path runtime_storage_path(const fs::path& root) {
    std::ifstream f(root / "runtime/config/storage-path.txt", std::ios::binary);
    std::string value; std::getline(f, value);
    return value.empty() ? root / "runtime/reims-ctl" : fs::path(std::u8string(value.begin(), value.end()));
}

#ifdef _WIN32   // the Linux host's are in linux/runtime_storage.cpp
std::string runtime_storage_volume(const fs::path& path) { return path.root_name().string(); }

std::string drive_format_message(const std::string& drive, const std::string& format) {
    std::string f = format;
    for (auto& c : f) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (f.empty() || f == "NTFS" || f == "REFS") return {};
    return "WSM's runtime folder is on " + drive + ", which is formatted " + format + ". macOS needs an NTFS drive: "
           "on " + format + " its disk can't grow past 4 GB and its controls can't be set up. Move the WSM folder to an "
           "NTFS drive (C: is one), or choose an NTFS folder in Setup > Storage location, then try again.";
}

std::string runtime_drive_problem(const fs::path& root) {
    std::error_code ec;
    fs::path where = runtime_storage_path(root);
    where = fs::absolute(where, ec);
    while (!where.empty() && !fs::exists(where, ec) && where.has_relative_path()) where = where.parent_path();
    wchar_t volume[MAX_PATH + 1] = {}, format[MAX_PATH + 1] = {};
    if (!GetVolumePathNameW(where.c_str(), volume, MAX_PATH)) return {};
    if (!GetVolumeInformationW(volume, nullptr, 0, nullptr, nullptr, nullptr, format, MAX_PATH)) return {};
    std::string drive = fs::path(volume).string();
    while (drive.size() > 2 && (drive.back() == '\\' || drive.back() == '/')) drive.pop_back();
    return drive_format_message(drive, fs::path(format).string());
}
#endif

bool select_runtime_storage(const fs::path& root, const fs::path& destination, std::string& error) {
    std::vector<fs::path> created_links;
    try {
        auto target = fs::absolute(destination).lexically_normal();
#ifdef _WIN32
        if (!target.has_root_name() || target.native().rfind(L"\\\\", 0) == 0 || target == target.root_path()) {
#else
        if (target == target.root_path()) {
#endif
            error = "Choose a folder on a local drive, rather than a drive root or network share."; return false;
        }
        const fs::path sources[] = {root / "runtime/reims-ctl/vms", root / "runtime/reims-ctl/installers", root / "cache/tmp"};
        for (const auto& source : sources) {
            const auto source_name = folded(source), target_name = folded(target);
            if (target_name == source_name || target_name.rfind(source_name + static_cast<fs::path::value_type>(fs::path::preferred_separator), 0) == 0) {
                error = "Choose a folder outside WSM's current runtime and temporary folders."; return false;
            }
            if (!empty_plain_directory(source)) {
                error = "Choose the storage location before downloading or creating a runtime. Existing runtime files have been kept."; return false;
            }
        }
        // macOS' disk is one file of up to ~140 GB that grows while macOS runs: only a fixed
        // drive with NTFS or ReFS keeps it (FAT32 stops at 4 GB; exFAT and removable drives lost
        // the folders and left WSM unable to start, #148).
#ifndef _WIN32
        if (error = detail::storage_folder_problem(target); !error.empty()) return false;
#else
        const auto volume = target.root_path();
        if (GetDriveTypeW(volume.c_str()) != DRIVE_FIXED) {
            error = "Choose a folder on an internal drive. Removable and network drives can't hold the macOS runtime."; return false;
        }
        wchar_t fs_name[MAX_PATH + 1] = {};
        if (GetVolumeInformationW(volume.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fs_name, MAX_PATH) &&
            _wcsicmp(fs_name, L"NTFS") != 0 && _wcsicmp(fs_name, L"ReFS") != 0) {
            error = "Choose a folder on an NTFS drive. This drive is formatted " + fs::path(fs_name).string() +
                    ", which can't hold the macOS runtime's disk."; return false;
        }
#endif
        fs::create_directories(target);
        if (!fs::is_empty(target)) { error = "Choose an empty folder for the new runtime."; return false; }
        if (!writable(target)) { error = "WSM can't write to this folder. Choose a writable folder on an internal drive."; return false; }
        const auto space = fs::space(target);
#ifdef _WIN32
        if (space.available < 59700000000ull) { error = "The selected drive needs about 59.7 GB of free space."; return false; }
#else
        if (!detail::holds_sockets(target)) {
            error = "This folder's drive can't hold QEMU's control sockets. Choose a folder on an internal drive with a Linux file system (ext4, btrfs, XFS)."; return false;
        }
        // The installer image stays where the user has it, so only macOS itself needs room.
        if (space.available < 40000000000ull) { error = "The selected drive needs about 40 GB of free space."; return false; }
        // Before any disk image is made there: btrfs gets copy-on-write turned off for them.
        if (const auto note = prepare_vm_folder(target / "vms"); !note.empty()) wsm::core::append_log(root.string(), "runtime.log", note);
#endif
        const char* names[] = {"vms", "installers", "tmp"};
        for (size_t i = 0; i < 3; ++i) {
            fs::create_directories(target / names[i]);
            fs::create_directories(sources[i]);
            if (!junction(sources[i], target / names[i])) throw std::runtime_error("junction");
            created_links.push_back(sources[i]);
            // The link must lead to a folder that keeps what is written through it.
            if (!reachable(sources[i]) || !writable(sources[i])) throw std::runtime_error("link");
        }
        fs::create_directories(root / "runtime/config");
        std::ofstream out(root / "runtime/config/storage-path.txt", std::ios::binary);
        const auto utf8 = target.u8string();
        out.write(reinterpret_cast<const char*>(utf8.data()), static_cast<std::streamsize>(utf8.size()));
        out << '\n'; out.close();
        if (!out) throw std::runtime_error("config");
#ifndef _WIN32
        remember_mount(root, target);
#endif
        return true;
    } catch (...) {
        // Remove only the junction itself; never traverse or remove its destination.
        for (const auto& link : created_links) remove_link(link);
        error = "WSM could not use this folder. Choose a writable local folder on another drive. Existing runtime files have been kept.";
        return false;
    }
}

std::string repair_runtime_storage(const fs::path& root) {
    std::string notice;
    try {
        const auto sources = link_sources(root);
        const auto selected = runtime_storage_path(root);
        bool reset = false;
        for (size_t i = 0; i < sources.size(); ++i) {
            if (!is_link(sources[i]) || reachable(sources[i])) continue;
            // The drive itself isn't connected (an external or second SSD unplugged, or Windows gave
            // it no letter): keep the link, so macOS is back as soon as the drive is. Replacing it
            // made WSM offer a fresh install while the runtime was only one plug away.
            std::error_code lec;
            const auto target = fs::read_symlink(sources[i], lec);
#ifndef _WIN32
            std::string mount;
            { std::ifstream f(root / "runtime/config/storage-mount.txt", std::ios::binary); std::getline(f, mount); }
            if (!lec && detail::drive_away(target, mount)) {
                if (i == 0) {
                    const auto drive = fs::path(mount.empty() ? target.parent_path().parent_path().string() : mount).u8string();
#else
            if (!lec && target.has_root_name() && GetDriveTypeW((target.root_name().wstring() + L"\\").c_str()) == DRIVE_NO_ROOT_DIR) {
                if (i == 0) {
                    const auto drive = target.root_name().u8string();
#endif
                    notice = "The drive " + std::string(drive.begin(), drive.end()) + " that holds macOS isn't connected. "
                             "Connect it and restart WSM; nothing on it was changed.";
                }
                continue;
            }
            // The drive may be back with the folder missing: make it again first.
            std::error_code ec;
            if (selected != root / "runtime/reims-ctl") fs::create_directories(selected / kNames[i], ec);
            if (reachable(sources[i]) && writable(sources[i])) continue;
            // Remove the link itself (never what it points to) and use a local folder.
            if (!remove_link(sources[i])) continue;
            fs::create_directories(sources[i], ec);
            reset = true;
        }
        if (reset) {
            forget_selected_location(root);
            const auto shown = selected.u8string();
            notice = "The storage location " + std::string(reinterpret_cast<const char*>(shown.data()), shown.size()) +
                     " is no longer available, so WSM went back to its default location. Choose another location on an "
                     "internal drive, or install there.";
        }
    } catch (...) {
        notice = "WSM couldn't check its storage location. If setup doesn't start, save a diagnostic report in Settings.";
    }
    return notice;
}

bool reset_runtime_storage(const fs::path& root, std::string& error) {
    try {
        const auto sources = link_sources(root);
        if (fs::exists(root / "runtime/reims-ctl/vms/wsm-default/vm.toml") ||
            (reachable(sources[0]) && fs::exists(sources[0]) && !fs::is_empty(sources[0]))) {
            error = "A macOS runtime already exists at this location. Its files have been kept.";
            return false;
        }
        for (const auto& source : sources) {
            if (!is_link(source)) continue;
            if (!remove_link(source)) { error = "WSM couldn't change its storage location."; return false; }
            fs::create_directories(source);
        }
        forget_selected_location(root);
        return true;
    } catch (...) {
        error = "WSM couldn't change its storage location.";
        return false;
    }
}

namespace {
std::string file_text(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
// `key = "value"` or `key = 'value'` from a small TOML file (the first match, any table).
std::string toml_value(const std::string& text, const std::string& key) {
    size_t pos = 0;
    while ((pos = text.find(key, pos)) != std::string::npos) {
        const bool line_start = pos == 0 || text[pos - 1] == '\n';
        size_t i = pos + key.size();
        while (i < text.size() && text[i] == ' ') ++i;
        if (line_start && i < text.size() && text[i] == '=') {
            ++i;
            while (i < text.size() && text[i] == ' ') ++i;
            if (i < text.size() && (text[i] == '"' || text[i] == '\'')) {
                const char q = text[i];
                const size_t end = text.find(q, i + 1);
                if (end != std::string::npos) return text.substr(i + 1, end - i - 1);
            }
        }
        pos += key.size();
    }
    return {};
}
bool same_file_bytes(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return fs::exists(a, ec) && fs::exists(b, ec) && file_text(a) == file_text(b);
}
}

bool open_existing_runtime(const fs::path& root, const fs::path& picked, std::string& error, std::string& opened) {
    try {
        std::error_code ec;
        const auto start = fs::absolute(picked).lexically_normal();
#ifdef _WIN32
        if (!start.has_root_name() || start.native().rfind(L"\\\\", 0) == 0) {
#else
        if (!start.is_absolute()) {
#endif
            error = "Choose a folder on a drive of this PC, not on a network share."; return false;
        }
        // Where the runtime folder (wsm-default) and its WSM folder (for the SSH key) are.
        fs::path vm_dir, wsm_dir;
        const fs::path candidates[][2] = {
            {start, start.parent_path().parent_path().parent_path().parent_path()},   // ...\runtime\reims-ctl\vms\wsm-default
            {start / "wsm-default", start.parent_path().parent_path()},             // ...\vms
            {start / "vms" / "wsm-default", fs::path()},                            // a storage location (WSM-Runtime)
            {start / "runtime" / "reims-ctl" / "vms" / "wsm-default", start},       // a whole WSM folder
        };
        for (const auto& c : candidates) {
            if (fs::exists(c[0] / "vm.toml", ec) && c[0].filename() == fs::path("wsm-default")) { vm_dir = c[0]; wsm_dir = c[1]; break; }
        }
        if (vm_dir.empty()) {
            error = "No WSM macOS runtime in this folder. Choose the folder that holds wsm-default (with its vm.toml and disk.qcow2), "
                    "its WSM-Runtime storage folder, or the whole WSM folder it came from.";
            return false;
        }
#ifndef _WIN32
        if (!detail::storage_folder_problem(vm_dir).empty()) {
#else
        if (GetDriveTypeW(vm_dir.root_path().c_str()) != DRIVE_FIXED) {
#endif
            error = "Choose a runtime on an internal drive. Removable and network drives can't keep it reliably."; return false;
        }
        const std::string toml = file_text(vm_dir / "vm.toml");
        const std::string disk = toml_value(toml, "disk");
        if (toml.find("profile = \"q35-x86_64\"") == std::string::npos || disk.empty()) {
            error = "This runtime's vm.toml isn't one WSM made (no q35-x86_64 profile or disk)."; return false;
        }
        const auto disk_path = vm_dir / fs::path(std::u8string(disk.begin(), disk.end()));
        if (!fs::exists(disk_path, ec) || fs::file_size(disk_path, ec) < 2ull * 1000 * 1000 * 1000) {
            error = "This runtime's disk (" + disk + ") is missing or too small to hold macOS."; return false;
        }
        for (const char* key : {"opencore", "firmware_code", "firmware_vars"}) {
            const std::string file = toml_value(toml, key);
            if (!file.empty() && !fs::exists(vm_dir / fs::path(std::u8string(file.begin(), file.end())), ec)) {
                error = "This runtime is incomplete: " + file + " is missing next to its vm.toml."; return false;
            }
        }
        // This WSM must not have a runtime of its own yet.
        const auto vms = root / "runtime/reims-ctl/vms";
        const auto vm_here = vms / "wsm-default";
        if (folded(vm_dir) == folded(vm_here)) {
            error = "That is this WSM's own runtime folder."; return false;
        }
        if (fs::exists(vm_here / "vm.toml", ec) || (fs::exists(vms, ec) && reachable(vms) && !fs::is_empty(vms, ec) && !is_link(vms))) {
            error = "This WSM already has a macOS runtime. Its files have been kept; uninstall macOS from Settings first to open another one.";
            return false;
        }
        // The runtime's SSH key: the one its WSM folder kept, else this WSM's own (a runtime copied
        // without it can only be used when both came from the same WSM).
        const auto guest_here = root / "runtime/config/guest";
        fs::path key_from;
        for (const auto& dir : {wsm_dir / "runtime/config/guest", vm_dir / "guest"}) {
            if (!dir.empty() && fs::exists(dir / "id_ed25519", ec)) { key_from = dir; break; }
        }
        if (key_from.empty() && !fs::exists(guest_here / "id_ed25519", ec)) {
            error = "WSM can't find this runtime's SSH key (" + wsm::platform::np("runtime\\config\\guest\\id_ed25519") + " in the WSM folder it came from). "
                    "Choose that whole WSM folder instead.";
            return false;
        }
        // Link it in, the way a storage location is (existing files are never moved).
        fs::create_directories(vms.parent_path());
        if (is_link(vms)) { if (!remove_link(vms)) { error = "WSM couldn't replace its runtime link."; return false; } }
        else if (fs::exists(vms, ec)) { if (!remove_link(vms)) { error = "WSM couldn't use its runtime folder."; return false; } }
        fs::create_directories(vms);
        if (!junction(vms, vm_dir.parent_path()) || !fs::exists(vm_here / "vm.toml", ec)) {
            remove_link(vms);
            fs::create_directories(vms, ec);
            error = "WSM couldn't link this runtime. Its files have been kept.";
            return false;
        }
        fs::create_directories(guest_here);
#ifndef _WIN32
        restrict_to_current_account(guest_here, true);   // before any key is copied into it
        remember_mount(root, vm_dir);
#endif
        if (!key_from.empty() && !same_file_bytes(key_from / "id_ed25519", guest_here / "id_ed25519")) {
            const auto stamp = std::to_string(wsm::platform::tick_ms());
            for (const char* f : {"id_ed25519", "id_ed25519.pub", "password"}) {
                if (fs::exists(guest_here / f, ec)) fs::rename(guest_here / f, guest_here / (std::string(f) + ".before-open-" + stamp), ec);
                if (fs::exists(key_from / f, ec)) fs::copy_file(key_from / f, guest_here / f, fs::copy_options::overwrite_existing, ec);
#ifndef _WIN32
                restrict_to_current_account(guest_here / f);
#endif
            }
        }
        // Register the VM with reims-ctl and mark the runtime ready, like a finished setup does.
        fs::create_directories(root / "runtime/config/reims-ctl");
        const auto registry = root / "runtime/config/reims-ctl/vms.toml";
        if (file_text(registry).find("name = \"wsm-default\"") == std::string::npos) {
            std::ofstream reg(registry, std::ios::binary | std::ios::app);
            const auto here = vm_here.u8string();
            std::string dir = "'" + std::string(here.begin(), here.end()) + "'";
            if (here.find(u8'\'') != std::u8string::npos) {   // TOML's '...' can't hold one
                dir = "\"";
                for (char8_t c : here) { if (c == u8'"' || c == u8'\\') dir += '\\'; dir += static_cast<char>(c); }
                dir += '"';
            }
            reg << "[[vm]]\nname = \"wsm-default\"\ndir = " << dir << "\n";
        }
        std::ofstream(root / "runtime/config/runtime-ready.json", std::ios::binary | std::ios::trunc) << "{\"runtime\":\"full\",\"vm\":\"wsm-default\"}\n";
        std::ofstream(root / "runtime/config/setup-cleaned", std::ios::binary | std::ios::trunc) << "opened existing runtime\n";
        const auto shown = vm_dir.u8string();
        opened = std::string(shown.begin(), shown.end());
        return true;
    } catch (...) {
        error = "WSM couldn't open this runtime. Its files have been kept.";
        return false;
    }
}
}
