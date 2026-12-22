// What a Linux file system can hold of the macOS runtime, for runtime_storage.cpp.
#include "wsm/runtime_storage.hpp"

#include "wsm/platform/system.hpp"

#include <algorithm>
#include <cstring>
#include <sstream>

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>

namespace wsm::runtime {
namespace fs = std::filesystem;
namespace {

struct Mount { std::string point, type, source; };

// mountinfo writes a space, tab, newline or backslash of a path as \ooo.
std::string unescaped(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 3 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '3') {
            out += static_cast<char>((s[i + 1] - '0') * 64 + (s[i + 2] - '0') * 8 + (s[i + 3] - '0'));
            i += 3;
        } else out += s[i];
    }
    return out;
}

fs::path nearest_existing(const fs::path& path) {
    std::error_code ec;
    fs::path p = fs::absolute(path, ec).lexically_normal();
    while (!fs::exists(p, ec) && p.has_relative_path()) p = p.parent_path();
    const fs::path real = fs::canonical(p, ec);
    return ec ? p : real;
}

// The mount that holds `path`: the longest mount point above it, the last one mounted there.
Mount mount_of(const fs::path& path) {
    const std::string where = nearest_existing(path).string();
    Mount best;
    std::istringstream in(wsm::platform::read_text("/proc/self/mountinfo"));
    for (std::string line; std::getline(in, line);) {
        // 36 35 98:0 /root /mount/point options... - type source super-options
        std::istringstream words(line);
        std::string id, parent, device, root, point, word;
        Mount m;
        words >> id >> parent >> device >> root >> point;
        while (words >> word && word != "-") {}
        words >> m.type >> m.source;
        m.point = unescaped(point);
        m.source = unescaped(m.source);
        const bool above = m.point == "/" || where == m.point ||
                           (where.size() > m.point.size() && where.compare(0, m.point.size(), m.point) == 0 && where[m.point.size()] == '/');
        if (above && m.point.size() >= best.point.size()) best = m;
    }
    return best;
}

bool one_of(const std::string& type, std::initializer_list<const char*> types) {
    return std::any_of(types.begin(), types.end(), [&](const char* t) { return type == t; });
}

// A USB stick or memory card, as the kernel sees it. A USB SSD or hard disk isn't one.
bool removable(const Mount& m) {
    struct stat st{};
    if (m.source.empty() || m.source[0] != '/' || ::stat(m.source.c_str(), &st) != 0 || !S_ISBLK(st.st_mode)) return false;
    std::error_code ec;
    fs::path device = fs::canonical("/sys/dev/block/" + std::to_string(major(st.st_rdev)) + ":" + std::to_string(minor(st.st_rdev)), ec);
    if (ec) return false;
    if (!fs::exists(device / "removable", ec)) device = device.parent_path();   // a partition: its disk
    return wsm::platform::read_text((device / "removable").string()).rfind("1", 0) == 0;
}

} // namespace

std::string runtime_storage_volume(const fs::path& path) {
    const auto m = mount_of(path);
    return m.point.empty() ? "/" : m.point;
}

std::string drive_format_message(const std::string& drive, const std::string& format) {
    std::string f = format;
    std::transform(f.begin(), f.end(), f.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string advice = " Move the WSM folder to an internal drive with a Linux file system such as ext4, btrfs or XFS, or "
                               "choose a folder on one in Setup > Storage location, then try again.";
    if (one_of(f, {"vfat", "msdos", "fat", "fat32", "exfat", "fuse.exfat", "umsdos"}))
        return "WSM's runtime folder is on " + drive + ", which is formatted " + format + ". macOS needs a Linux file system: "
               "FAT files can't grow past 4 GB, and neither FAT nor exFAT can hold QEMU's control sockets." + advice;
    if (one_of(f, {"nfs", "nfs4", "cifs", "smb3", "smbfs", "9p", "afs", "ceph", "ncpfs", "davfs", "coda", "fuse.sshfs", "fuse.rclone",
                   "fuse.glusterfs", "fuse.s3fs", "fuse.gvfsd-fuse", "fuse.davfs2", "fuse.curlftpfs", "fuse.google-drive-ocamlfuse"}))
        return "WSM's runtime folder is on " + drive + ", a network folder (" + format + "). The macOS disk is written to all the time and "
               "a lost connection would damage it." + advice;
    if (one_of(f, {"tmpfs", "ramfs", "rootfs", "devtmpfs"}))
        return "WSM's runtime folder is on " + drive + ", which is kept in memory (" + format + ") and is empty after a restart." + advice;
    if (one_of(f, {"overlay", "aufs", "squashfs", "iso9660", "erofs", "fuse.squashfuse"}))
        return "WSM's runtime folder is on " + drive + ", a live system's or container's file system (" + format + "), which doesn't keep "
               "files of the macOS disk's size." + advice;
    return {};
}

std::string runtime_drive_problem(const fs::path& root) {
    const auto m = mount_of(runtime_storage_path(root));
    return drive_format_message(m.point, m.type);
}

namespace detail {

std::string storage_folder_problem(const fs::path& folder) {
    const auto m = mount_of(folder);
    if (const std::string why = drive_format_message(m.point, m.type); !why.empty())
        return "Choose a folder on an internal drive with a Linux file system (ext4, btrfs, XFS). " + m.point + " is " + m.type +
               ", which can't hold the macOS runtime.";
    if (removable(m)) return "Choose a folder on an internal drive. USB sticks and memory cards can't hold the macOS runtime.";
    return {};
}

// QEMU's control sockets are files next to the macOS disk.
bool holds_sockets(const fs::path& folder) {
    const int dir = ::open(folder.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    const int s = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    // Through the folder's descriptor: a deep folder's own path can be longer than a socket's may be.
    const std::string name = "/proc/self/fd/" + std::to_string(dir) + "/.wsm-socket-test";
    std::memcpy(a.sun_path, name.c_str(), name.size() + 1);
    if (dir >= 0) ::unlinkat(dir, ".wsm-socket-test", 0);
    const bool ok = dir >= 0 && s >= 0 && ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    if (ok) ::unlinkat(dir, ".wsm-socket-test", 0);
    if (s >= 0) ::close(s);
    if (dir >= 0) ::close(dir);
    return ok;
}

// Whether the drive that held `target` (a folder that is gone) isn't mounted now. `mount` is where
// it was mounted when the folder was chosen, "" when that wasn't kept.
bool drive_away(const fs::path& target, const std::string& mount) {
    const std::string now = runtime_storage_volume(target);
    if (!mount.empty()) return now != mount;
    // The places removable and second drives are mounted by desktops and by hand.
    const std::string t = target.lexically_normal().string();
    for (const std::string place : {"/run/media/", "/media/", "/mnt/"})
        if (t.rfind(place, 0) == 0) return now.rfind(place, 0) != 0;
    return false;
}

} // namespace detail

// btrfs writes every changed block to a new place, which breaks a disk image that macOS writes to all
// day into millions of pieces. Files made in a folder with this flag are changed in place. It only
// works for new files, so before the VM is made.
std::string prepare_vm_folder(const fs::path& vms) {
    std::error_code ec;
    fs::create_directories(vms, ec);
    if (ec || mount_of(vms).type != "btrfs" || !fs::is_empty(vms, ec) || ec) return {};
    const int fd = ::open(vms.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int flags = 0;
    bool ok = fd >= 0 && ::ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0;
    if (ok && !(flags & FS_NOCOW_FL)) {
        flags = (flags | FS_NOCOW_FL) & ~FS_COMPR_FL;   // the two exclude each other
        ok = ::ioctl(fd, FS_IOC_SETFLAGS, &flags) == 0;
    }
    if (fd >= 0) ::close(fd);
    return ok ? "btrfs: copy-on-write is off for the macOS disk's folder"
              : "btrfs: copy-on-write couldn't be turned off for the macOS disk's folder (" + std::string(std::strerror(errno)) +
                "); the disk will get slower as it fragments";
}

} // namespace wsm::runtime
