#include "wsm/runtime_storage.hpp"
#ifdef _WIN32
#include <windows.h>
#else
#include "wsm/platform/path.hpp"
#include "wsm/platform/system.hpp"
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <filesystem>
#include <fstream>
#include <iostream>
#include <cstdlib>
#include <string>
#include <vector>

namespace {
// What Explorer calls a link: a junction on Windows, a symbolic link on Linux.
bool is_link(const std::filesystem::path& p) {
#ifdef _WIN32
    const auto attrs = GetFileAttributesW(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    return std::filesystem::is_symlink(p);
#endif
}
// The link itself, never what it leads to.
bool remove_link(const std::filesystem::path& p) {
#ifdef _WIN32
    return RemoveDirectoryW(p.c_str()) != FALSE;
#else
    return std::filesystem::is_symlink(p) && std::filesystem::remove(p);
#endif
}
unsigned own_pid() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return wsm::platform::process_id();
#endif
}
}

int main() {
#ifndef _WIN32
    // The same on Linux: FAT, exFAT, network folders and folders kept in memory can't hold macOS.
    using wsm::runtime::drive_format_message;
    for (const char* fine : {"ext4", "btrfs", "xfs", "zfs", "f2fs", ""})
        if (!drive_format_message("/data", fine).empty()) { std::cerr << "drive_format_message " << fine << "\n"; return 1; }
    for (const char* bad : {"vfat", "exfat", "nfs4", "cifs", "fuse.sshfs", "tmpfs", "overlay"})
        if (drive_format_message("/run/media/a/USB", bad).find("/run/media/a/USB") == std::string::npos ||
            drive_format_message("/run/media/a/USB", bad).find("Windows") != std::string::npos) { std::cerr << "drive_format_message " << bad << "\n"; return 1; }
    if (drive_format_message("/run/media/a/USB", "exfat").find("/run/media/a/USB, which is formatted exfat") == std::string::npos) return 1;
#else
    // #273: a portable WSM on an exFAT drive. NTFS and ReFS are fine, an unknown format isn't judged.
    if (!wsm::runtime::drive_format_message("E:", "NTFS").empty() || !wsm::runtime::drive_format_message("D:", "ReFS").empty() ||
        !wsm::runtime::drive_format_message("D:", "").empty() ||
        wsm::runtime::drive_format_message("E:", "exFAT").find("E:, which is formatted exFAT") == std::string::npos) {
        std::cerr << "drive_format_message\n"; return 1;
    }
#endif
    if (!wsm::runtime::runtime_drive_problem(std::filesystem::current_path()).empty()) { std::cerr << "build folder on a drive that can't hold macOS?\n"; return 1; }
    namespace fs = std::filesystem;
    const auto parent = fs::current_path();
    const auto base = parent / ("wsm-storage-test-" + std::to_string(own_pid()));
    const auto root = base / "app", target = base / "data with spaces";
    fs::create_directories(root);
    std::string error;
    if (!wsm::runtime::select_runtime_storage(root, target, error)) {
        std::cerr << error << '\n'; return 1;
    }
    const auto vms = root / "runtime/reims-ctl/vms";
    std::ofstream(vms / "disk-test.txt") << "preserve";
    std::ofstream(root / "runtime/reims-ctl/installers/download-test.txt") << "download";
    std::ofstream(root / "cache/tmp/temporary-test.txt") << "temporary";
    if (!fs::exists(target / "vms/disk-test.txt") || !fs::exists(target / "installers/download-test.txt") ||
        !fs::exists(target / "tmp/temporary-test.txt") || wsm::runtime::runtime_storage_path(root) != target) return 2;
    if (wsm::runtime::select_runtime_storage(root, base / "other", error)) return 3;
    if (!fs::exists(target / "vms/disk-test.txt")) return 4;
    const auto other_root = base / "existing-app";
    fs::create_directories(other_root / "runtime/reims-ctl/vms");
    std::ofstream(other_root / "runtime/reims-ctl/vms/existing.qcow2") << "untouched";
    if (wsm::runtime::select_runtime_storage(other_root, base / "refused", error)) return 5;
    if (!fs::exists(other_root / "runtime/reims-ctl/vms/existing.qcow2")) return 6;
    if (wsm::runtime::select_runtime_storage(base / "unsafe", base / "unsafe/cache/tmp/child", error)) return 7;
#ifndef _WIN32
    {   // Folders that can't hold the runtime are refused, each with its reason.
        struct statfs_probe { const char* folder; const char* type; };
        for (const auto& [folder, type] : {statfs_probe{"/dev/shm", "tmpfs"}, statfs_probe{"/dev", "devtmpfs"}}) {
            if (wsm::platform::read_text("/proc/self/mountinfo").find(std::string(" ") + folder + " ") == std::string::npos) continue;
            const auto in_memory = fs::path(folder) / ("wsm-storage-test-" + std::to_string(own_pid()));
            error.clear();
            if (wsm::runtime::select_runtime_storage(base / "memory-app", in_memory, error) || error.find(type) == std::string::npos ||
                fs::exists(in_memory)) { std::cerr << folder << ": " << error << '\n'; return 42; }
        }
        if (wsm::runtime::select_runtime_storage(base / "root-app", "/", error)) return 43;
        // A link on the way back into WSM's own folders is seen through.
        fs::create_directories(base / "sly");
        fs::create_directories(base / "sly-app/cache/tmp");
        fs::create_directory_symlink(base / "sly-app/cache/tmp", base / "sly/link");
        if (wsm::runtime::select_runtime_storage(base / "sly-app", base / "sly/link/child", error)) return 44;
        // btrfs: the macOS disk's folder has copy-on-write off, and so have the files made in it.
        if (wsm::platform::read_text("/proc/self/mountinfo").find(wsm::runtime::runtime_storage_volume(target) + " ") == std::string::npos) return 45;
        const auto nocow = [](const fs::path& p) {
            const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
            int flags = 0;
            const bool ok = fd >= 0 && ::ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0 && (flags & FS_NOCOW_FL);
            if (fd >= 0) ::close(fd);
            return ok;
        };
        const auto plain = base / "plain-vms";
        const std::string note = wsm::runtime::prepare_vm_folder(plain);
        if (note.find("btrfs: copy-on-write is off") == 0) {
            { std::ofstream(plain / "disk.qcow2") << "x"; }
            if (!nocow(plain) || !nocow(plain / "disk.qcow2") || !nocow(target / "vms/disk-test.txt")) return 46;
            std::cout << note << '\n';
        }
        if (!wsm::runtime::prepare_vm_folder(plain).empty() && fs::exists(plain / "disk.qcow2")) return 47;   // never a used folder
    }
#endif
    // Exercise a genuinely different volume, rather than only two folders on the same drive.
#ifdef _WIN32
    const std::vector<std::string> drives = {"D:\\", "E:\\"};
#else
    // Named by whoever runs the tests: a writable folder on another file system.
    std::vector<std::string> drives;
    if (const auto other = wsm::platform::env("WSM_TEST_OTHER_DRIVE"); !other.empty()) drives.push_back(other);
#endif
    for (const auto& drive : drives) {
        std::error_code ec;
        if (!fs::exists(drive, ec) || fs::space(drive, ec).available < 59700000000ull || ec ||
            wsm::runtime::runtime_storage_volume(drive) == wsm::runtime::runtime_storage_volume(parent)) continue;
        const auto external = fs::path(drive) / ("WSM-Storage-Test-" + std::to_string(own_pid()));
        if (fs::exists(external)) return 10;
        const auto cross_root = base / "cross-volume";
        if (!wsm::runtime::select_runtime_storage(cross_root, external, error)) { std::cerr << error; return 11; }
        std::ofstream(cross_root / "runtime/reims-ctl/vms/cross-volume.txt") << "cross-volume";
        if (!fs::exists(external / "vms/cross-volume.txt")) return 12;
        for (auto suffix : {"runtime/reims-ctl/vms", "runtime/reims-ctl/installers", "cache/tmp"})
            if (!remove_link(cross_root / suffix)) return 13;
        if (external.parent_path() != fs::path(drive) || external.filename().string().rfind("WSM-Storage-Test-", 0) != 0) return 14;
        fs::remove_all(external);
        break;
    }
    // #148: the selected folder disappears (drive removed or reformatted). Startup must replace
    // the dangling links with local folders instead of crashing, and keep the old data alone.
    if (!wsm::runtime::repair_runtime_storage(root).empty()) return 15;   // healthy links stay
    const auto lost_root = base / "lost-app", lost = base / "lost-drive";
    if (!wsm::runtime::select_runtime_storage(lost_root, lost, error)) { std::cerr << error << '\n'; return 16; }
    fs::rename(lost, base / "lost-drive-elsewhere");
    fs::create_directories(lost);   // the drive is back, but read-only: simulate with a file in the way
    std::ofstream(lost / "vms") << "not a folder";
    const auto notice = wsm::runtime::repair_runtime_storage(lost_root);
    if (notice.empty()) return 17;
    for (auto suffix : {"runtime/reims-ctl/vms", "runtime/reims-ctl/installers", "cache/tmp"}) {
        // installers/tmp were made again in the returned folder, vms couldn't be: a local folder.
        if (!fs::is_directory(lost_root / suffix)) return 18;
    }
    if (is_link(lost_root / "runtime/reims-ctl/vms")) return 19;
    if (fs::exists(lost_root / "runtime/config/storage-path.txt")) return 20;
    if (!fs::exists(base / "lost-drive-elsewhere")) return 21;
    // Back to the default location: refused while a runtime's files are there, done when empty.
    if (wsm::runtime::reset_runtime_storage(root, error)) return 22;
    if (!fs::exists(target / "vms/disk-test.txt")) return 23;
    if (!wsm::runtime::reset_runtime_storage(lost_root, error)) { std::cerr << error << '\n'; return 24; }
    for (auto suffix : {"runtime/reims-ctl/vms", "runtime/reims-ctl/installers", "cache/tmp"})
        if (is_link(lost_root / suffix)) return 25;
    // The drive holding macOS isn't connected (an unplugged SSD): the link stays, so macOS is back as
    // soon as the drive is, and nothing that reads through it throws.
#ifndef _WIN32
    for (const std::string& kept_mount : {std::string("/mnt/wsm-test-not-mounted"), std::string()}) {
        const auto away_root = base / ("unplugged-app" + std::to_string(kept_mount.size()));
        const auto vms_link = away_root / "runtime/reims-ctl/vms";
        fs::create_directories(vms_link.parent_path());
        fs::create_directories(away_root / "runtime/config");
        fs::create_directory_symlink("/mnt/wsm-test-not-mounted/WSM-Runtime/vms", vms_link);
        { std::ofstream(away_root / "runtime/config/storage-path.txt") << "/mnt/wsm-test-not-mounted/WSM-Runtime\n"; }
        // Where the drive was mounted; without it, the usual places for a second drive tell.
        if (!kept_mount.empty()) std::ofstream(away_root / "runtime/config/storage-mount.txt") << kept_mount << "\n";
        const auto away = wsm::runtime::repair_runtime_storage(away_root);
        if (away.find("/mnt/wsm-test-not-mounted that holds macOS isn't connected") == std::string::npos) { std::cerr << away << '\n'; return 27; }
        if (!is_link(vms_link) || fs::exists("/mnt/wsm-test-not-mounted")) return 28;
        std::error_code ec;
        if (fs::exists(vms_link / "wsm-default/vm.toml", ec)) return 29;
        try { (void)fs::exists(vms_link / "wsm-default/vm.toml"); } catch (...) { return 30; }
        if (!remove_link(vms_link)) return 31;
    }
#else
    {
        wchar_t missing = 0;
        for (wchar_t d = L'Z'; d >= L'H' && !missing; --d) {
            const wchar_t r[] = {d, L':', L'\\', 0};
            if (GetDriveTypeW(r) == DRIVE_NO_ROOT_DIR) missing = d;
        }
        if (missing) {
            const auto away_root = base / "unplugged-app";
            const auto vms_link = away_root / "runtime/reims-ctl/vms";
            fs::create_directories(vms_link.parent_path());
            // A drive letter that exists only while the link is made: unplugging, in effect.
            const auto stand_in = base / "stand-in-drive";
            fs::create_directories(stand_in / "WSM/vms");
            const std::wstring letter = std::wstring(1, missing) + L":";
            const std::wstring map = L"subst " + letter + L" \"" + stand_in.wstring() + L"\"";
            const std::wstring link = L"cmd /c mklink /J \"" + vms_link.wstring() + L"\" " + letter + L"\\WSM\\vms >nul";
            const std::wstring unmap = L"subst " + letter + L" /d";
            if (_wsystem(map.c_str()) != 0) return 26;
            const int linked = _wsystem(link.c_str());
            _wsystem(unmap.c_str());
            if (linked != 0) return 41;
            const auto away = wsm::runtime::repair_runtime_storage(away_root);
            if (away.find("isn't connected") == std::string::npos) { std::cerr << away << '\n'; return 27; }
            if (!(GetFileAttributesW(vms_link.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)) return 28;
            std::error_code ec;
            if (fs::exists(vms_link / "wsm-default/vm.toml", ec)) return 29;
            try { (void)fs::exists(vms_link / "wsm-default/vm.toml"); } catch (...) { return 30; }
            if (!RemoveDirectoryW(vms_link.c_str())) return 31;
        }
    }
#endif
    // #235: open a runtime made by another WSM (a whole WSM folder with its key), then refuse a second one.
    {
        const auto old_wsm = base / "old-wsm";
        const auto vm = old_wsm / "runtime/reims-ctl/vms/wsm-default";
        fs::create_directories(vm);
        fs::create_directories(old_wsm / "runtime/config/guest");
        std::ofstream(vm / "vm.toml") << "name = \"wsm-default\"\nprofile = \"q35-x86_64\"\ndisk = \"disk.qcow2\"\n[q35]\nopencore = \"opencore.qcow2\"\n";
        std::ofstream(vm / "opencore.qcow2") << "oc";
        { std::ofstream(vm / "disk.qcow2") << "qcow"; }
        fs::resize_file(vm / "disk.qcow2", 2100000000ull);
        std::ofstream(old_wsm / "runtime/config/guest/id_ed25519") << "old key";
        const auto new_wsm = base / "new-wsm";
        fs::create_directories(new_wsm);
        std::string opened;
        if (wsm::runtime::open_existing_runtime(new_wsm, base / "nothing-here", error, opened)) return 32;
        fs::create_directories(base / "nothing-here");
        if (wsm::runtime::open_existing_runtime(new_wsm, base / "nothing-here", error, opened)) return 33;
        if (!wsm::runtime::open_existing_runtime(new_wsm, old_wsm, error, opened)) { std::cerr << error << '\n'; return 34; }
        if (!fs::exists(new_wsm / "runtime/reims-ctl/vms/wsm-default/vm.toml")) return 35;
        if (!fs::exists(new_wsm / "runtime/config/runtime-ready.json")) return 36;
        std::ifstream key(new_wsm / "runtime/config/guest/id_ed25519"); std::string k; std::getline(key, k);
        if (k != "old key") return 37;
#ifndef _WIN32
        struct stat mode{};   // ssh refuses a key others can read
        if (::stat((new_wsm / "runtime/config/guest/id_ed25519").c_str(), &mode) != 0 || (mode.st_mode & 077) != 0) return 48;
#endif
        if (wsm::runtime::open_existing_runtime(new_wsm, old_wsm, error, opened)) return 38;   // already has one
        if (!fs::exists(vm / "disk.qcow2")) return 39;                                       // nothing moved
        if (!remove_link(new_wsm / "runtime/reims-ctl/vms")) return 40;
    }
    // Delete the test junctions themselves before recursively cleaning this verified unique test directory.
    for (auto suffix : {"runtime/reims-ctl/vms", "runtime/reims-ctl/installers", "cache/tmp"})
        if (!remove_link(root / suffix)) return 8;
    if (base.parent_path() != parent || base.filename().string().rfind("wsm-storage-test-", 0) != 0) return 9;
    fs::remove_all(base);
    std::cout << "PASS: VM, installer and temporary files redirected; existing runtime and unsafe targets protected\n";
}
