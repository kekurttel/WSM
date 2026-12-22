#pragma once
// What kind of drive a folder of this PC sits on, for the setup wizard's speed advice. macOS's
// install (and later every app launch) is thousands of small reads and writes: on a USB stick or
// a hard disk the 92 % step took 80 minutes instead of about 25 on NVMe (D: test, 2026-12-05).
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#else
#include "wsm/platform/dirs.hpp"
#include "wsm/platform/system.hpp"

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <vector>
#endif

#include <cstdint>
#include <string>

namespace wsm::runtime {

inline bool drive_kind_is_fast(const std::string& kind) { return kind == "nvme" || kind == "ssd"; }

#ifdef _WIN32

// "nvme", "ssd", "hdd", "usb" or "" (unknown). drive: "C:" (or a path starting with it).
inline std::string drive_kind(const std::string& drive) {
    if (drive.size() < 2 || drive[1] != ':') return {};
    const std::string device = std::string("\\\\.\\") + drive.substr(0, 2);
    // No access rights needed for storage property queries (works without admin).
    HANDLE h = CreateFileA(device.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string kind;
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = StorageDeviceProperty;
    q.QueryType = PropertyStandardQuery;
    alignas(8) unsigned char buf[1024] = {};
    DWORD got = 0;
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf, sizeof(buf), &got, nullptr) &&
        got >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        const auto* d = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(buf);
        if (d->BusType == BusTypeUsb || d->BusType == BusTypeSd || d->BusType == BusTypeMmc) kind = "usb";
        else if (d->BusType == BusTypeNvme) kind = "nvme";
    }
    if (kind.empty()) {
        q.PropertyId = StorageDeviceSeekPenaltyProperty;
        DEVICE_SEEK_PENALTY_DESCRIPTOR seek{};
        if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &seek, sizeof(seek), &got, nullptr) &&
            got >= sizeof(seek))
            kind = seek.IncursSeekPenalty ? "hdd" : "ssd";
    }
    CloseHandle(h);
    return kind;
}

// The fastest other fixed drive with at least `needed` bytes free ("" if none): NVMe before
// SATA SSD, then the most free space.
inline std::string faster_drive_with_space(const std::string& current, uint64_t needed, std::string* kind_out = nullptr,
                                           uint64_t* free_out = nullptr) {
    std::string best, best_kind;
    uint64_t best_free = 0;
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        const std::string drive = std::string(1, static_cast<char>('A' + i)) + ":";
        if (current.size() >= 2 && (current[0] & ~0x20) == drive[0]) continue;
        if (GetDriveTypeA((drive + "\\").c_str()) != DRIVE_FIXED) continue;
        ULARGE_INTEGER free_bytes{};
        if (!GetDiskFreeSpaceExA((drive + "\\").c_str(), &free_bytes, nullptr, nullptr) || free_bytes.QuadPart < needed) continue;
        const std::string kind = drive_kind(drive);
        if (!drive_kind_is_fast(kind)) continue;
        const bool better = best.empty() || (kind == "nvme" && best_kind != "nvme") ||
                            (kind == best_kind && free_bytes.QuadPart > best_free);
        if (better) { best = drive; best_kind = kind; best_free = free_bytes.QuadPart; }
    }
    if (kind_out) *kind_out = best_kind;
    if (free_out) *free_out = best_free;
    return best;
}

#else

// One line of /proc/self/mountinfo.
struct MountedVolume {
    std::string point, type, source;   // "/home", "btrfs", "/dev/nvme0n1p5"
    unsigned major_no = 0, minor_no = 0;
    bool read_only = false;
};

inline std::vector<MountedVolume> mounted_volumes() {
    // Spaces and backslashes in names are written as \040 and the like.
    auto plain = [](const std::string& s) {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            auto digit = [&](size_t at) { return at < s.size() && s[at] >= '0' && s[at] <= '7'; };
            if (s[i] == '\\' && digit(i + 1) && digit(i + 2) && digit(i + 3)) {
                out += static_cast<char>((s[i + 1] - '0') * 64 + (s[i + 2] - '0') * 8 + (s[i + 3] - '0'));
                i += 3;
            } else out += s[i];
        }
        return out;
    };
    std::vector<MountedVolume> list;
    std::istringstream in(wsm::platform::read_text("/proc/self/mountinfo"));
    for (std::string line; std::getline(in, line);) {
        std::istringstream row(line);
        std::string id, parent, device, root, point, options, word;
        if (!(row >> id >> parent >> device >> root >> point >> options)) continue;
        while (row >> word && word != "-") {}   // optional fields
        MountedVolume v;
        if (!(row >> v.type >> v.source)) continue;
        const auto colon = device.find(':');
        if (colon == std::string::npos) continue;
        v.major_no = static_cast<unsigned>(std::strtoul(device.c_str(), nullptr, 10));
        v.minor_no = static_cast<unsigned>(std::strtoul(device.c_str() + colon + 1, nullptr, 10));
        v.point = plain(point);
        v.source = plain(v.source);
        v.read_only = options == "ro" || options.rfind("ro,", 0) == 0;
        list.push_back(std::move(v));
    }
    return list;
}

// The mount a path is on (of the path's nearest existing parent). An empty point when unknown.
inline MountedVolume volume_of(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p = fs::absolute(path.empty() ? "." : path, ec);
    while (!fs::exists(p, ec) && p.has_relative_path()) p = p.parent_path();
    const std::string real = fs::canonical(p, ec).string();
    MountedVolume best;
    if (ec) return best;
    for (auto& v : mounted_volumes()) {
        const bool inside = v.point == "/" || real == v.point ||
                            (real.size() > v.point.size() && real.compare(0, v.point.size(), v.point) == 0 && real[v.point.size()] == '/');
        // The later one of two mounts at the same place covers the first.
        if (inside && v.point.size() >= best.point.size()) best = std::move(v);
    }
    return best;
}

struct BlockDrive {
    std::string kind;   // "nvme", "ssd", "hdd", "usb" or "" (unknown, or no drive at all: tmpfs, network)
    std::string bus;    // "nvme", "sata", "usb", "other" or ""
    bool spinning = false;
};

inline BlockDrive drive_of_path(const std::string& path, int depth = 0);

// The drive under a block device. LUKS, LVM and md devices are looked through to what they sit on;
// over several drives the slowest counts.
inline BlockDrive drive_of_block_device(unsigned major_no, unsigned minor_no, int depth = 0) {
    namespace fs = std::filesystem;
    BlockDrive out;
    std::error_code ec;
    fs::path dev = fs::canonical("/sys/dev/block/" + std::to_string(major_no) + ":" + std::to_string(minor_no), ec);
    if (ec || depth > 8) return out;
    if (fs::exists(dev / "partition", ec)) dev = dev.parent_path();
    auto text = [&](const char* name) {
        std::string t = wsm::platform::read_text((dev / name).string());
        while (!t.empty() && t.back() == '\n') t.pop_back();
        return t;
    };
    const std::string name = dev.filename().string(), where = dev.string();
    if (const std::string image = text("loop/backing_file"); !image.empty()) return drive_of_path(image, depth + 1);
    auto speed = [](const std::string& kind) { return kind == "nvme" ? 4 : kind == "ssd" ? 3 : kind == "hdd" ? 2 : kind == "usb" ? 1 : 5; };
    bool layered = false;
    for (const auto& below : fs::directory_iterator(dev / "slaves", ec)) {
        const std::string number = wsm::platform::read_text((below.path() / "dev").string());
        const auto colon = number.find(':');
        if (colon == std::string::npos) continue;
        const BlockDrive d = drive_of_block_device(static_cast<unsigned>(std::strtoul(number.c_str(), nullptr, 10)),
                                                   static_cast<unsigned>(std::strtoul(number.c_str() + colon + 1, nullptr, 10)), depth + 1);
        if (!layered || speed(d.kind) < speed(out.kind)) out = d;
        layered = true;
    }
    if (layered) return out;
    if (where.find("/virtual/") != std::string::npos) return out;   // zram, ram disks
    out.spinning = text("queue/rotational") == "1";
    const auto usb = where.find("/usb");
    if (usb != std::string::npos && usb + 4 < where.size() && where[usb + 4] >= '0' && where[usb + 4] <= '9') out.bus = "usb";
    else if (name.rfind("nvme", 0) == 0) out.bus = "nvme";
    else if (where.find("/ata") != std::string::npos) out.bus = "sata";
    else out.bus = "other";
    // An SD card is as slow for this as a USB stick.
    if (out.bus == "usb" || name.rfind("mmcblk", 0) == 0) out.kind = "usb";
    else if (out.bus == "nvme") out.kind = "nvme";
    else out.kind = out.spinning ? "hdd" : "ssd";
    return out;
}

inline BlockDrive drive_of_volume(const MountedVolume& v, int depth = 0) {
    if (v.major_no) return drive_of_block_device(v.major_no, v.minor_no, depth);
    // btrfs gives its files a device number of no drive; the mount names the real device.
    struct stat st {};
    if (v.source.rfind("/dev/", 0) == 0 && ::stat(v.source.c_str(), &st) == 0 && S_ISBLK(st.st_mode))
        return drive_of_block_device(major(st.st_rdev), minor(st.st_rdev), depth);
    return {};
}

inline BlockDrive drive_of_path(const std::string& path, int depth) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p = path;
    while (!fs::exists(p, ec) && p.has_relative_path()) p = p.parent_path();
    struct stat st {};
    if (::stat(p.c_str(), &st) == 0 && major(st.st_dev)) return drive_of_block_device(major(st.st_dev), minor(st.st_dev), depth);
    return drive_of_volume(volume_of(path), depth);
}

// "nvme", "ssd", "hdd", "usb" or "" (unknown). drive: any path in the folder asked about; one that
// doesn't exist yet counts as its nearest existing parent.
inline std::string drive_kind(const std::string& drive) { return drive.empty() ? std::string() : drive_of_path(drive).kind; }

// The fastest other mounted drive with at least `needed` bytes free ("" if none), as its mount
// point: NVMe before SATA SSD, then the most free space. Only volumes this user can write to.
inline std::string faster_drive_with_space(const std::string& current, uint64_t needed, std::string* kind_out = nullptr,
                                           uint64_t* free_out = nullptr) {
    std::string best, best_kind;
    uint64_t best_free = 0;
    const MountedVolume own = volume_of(current);
    const std::string home = volume_of(wsm::platform::home_dir().string()).point;
    for (const auto& v : mounted_volumes()) {
        if (v.read_only || v.source.rfind("/dev/", 0) != 0 || v.source == own.source || v.point.rfind("/boot", 0) == 0) continue;
        // The home folder's volume counts even where only root may write to its top folder.
        if (v.point != home && ::access(v.point.c_str(), W_OK) != 0) continue;
        struct statvfs space {};
        if (::statvfs(v.point.c_str(), &space) != 0) continue;
        const uint64_t free_bytes = static_cast<uint64_t>(space.f_bavail) * space.f_frsize;
        if (free_bytes < needed) continue;
        const std::string kind = drive_of_volume(v).kind;
        if (!drive_kind_is_fast(kind)) continue;
        const bool better = best.empty() || (kind == "nvme" && best_kind != "nvme") ||
                            (kind == best_kind && free_bytes > best_free);
        if (better) { best = v.point; best_kind = kind; best_free = free_bytes; }
    }
    if (kind_out) *kind_out = best_kind;
    if (free_out) *free_out = best_free;
    return best;
}
#endif

}  // namespace wsm::runtime
