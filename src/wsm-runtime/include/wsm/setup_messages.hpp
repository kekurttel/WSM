#pragma once
// What setup tells the user when `reims-ctl create` fails, from what reims-ctl printed. Most
// such failures are a server the PC can't reach (#196: Apple's catalog, #181: OpenCore on
// GitHub), and "save a diagnostic report" left people retrying the same thing for days.
#include <string>

namespace wsm::runtime {

inline bool output_has(const std::string& out, const char* what) { return out.find(what) != std::string::npos; }

// Windows itself refused to run one of WSM's programs: Smart App Control or a company's App
// Control (WDAC) policy (os error 4551, #284), a Group Policy (1260) or Defender (225). Retrying
// can't help, so say which switch it is. Empty when nothing was blocked.
inline std::string blocked_by_windows_text(const std::string& out) {
    if (output_has(out, "os error 4551") || output_has(out, "Application Control policy"))
        return "Windows blocked one of WSM's programs (Smart App Control or an App Control policy). Turn Smart App "
               "Control off in Windows Security > App & browser control > Smart App Control settings, or on a work "
               "PC ask its administrator to allow WSM, then try again.";
    if (output_has(out, "os error 1260") || output_has(out, "blocked by group policy"))
        return "A Windows policy on this PC blocks WSM's programs. On a work or school PC ask its administrator to "
               "allow WSM, then try again.";
    if (output_has(out, "os error 225") || output_has(out, "contains a virus"))
        return "Windows Security stopped one of WSM's programs as a threat. Allow it in Windows Security > Virus & "
               "threat protection > Protection history, then try again.";
    return {};
}

#ifdef _WIN32
inline constexpr const char* kDiskFullCode = "os error 112";   // ERROR_DISK_FULL
#else
inline constexpr const char* kDiskFullCode = "os error 28";    // ENOSPC (112 is "host is down" here)
#endif

inline std::string create_failure_text(const std::string& out) {
    if (auto blocked = blocked_by_windows_text(out); !blocked.empty()) return blocked;
    const bool unreachable = output_has(out, "timeout") || output_has(out, "connection refused") ||
                             output_has(out, "Connection refused") || output_has(out, "dns error") ||
                             output_has(out, "failed to lookup address") || output_has(out, "certificate");
    if (unreachable && output_has(out, "apple.com"))
        return "WSM couldn't reach Apple's download server (swscan.apple.com). Check the internet connection. If this "
               "network blocks Apple's servers or needs a proxy, connect through a VPN, or choose \"Use an installer "
               "I already have…\". Downloaded parts are kept.";
    if (unreachable && (output_has(out, "github.com") || output_has(out, "OpenCore")))
        return "WSM couldn't download OpenCore from GitHub (github.com). Check the internet connection, or connect "
               "through a VPN if this network blocks GitHub, then try again. The macOS download is kept.";
    if (output_has(out, "No space left") || output_has(out, "not enough space") || output_has(out, kDiskFullCode))
        return "The runtime's drive is full. Free some space or choose another storage location, then try again. "
               "Downloaded parts are kept.";
    if (unreachable)
        return "WSM lost the connection while downloading. Check the internet connection and try again; the download "
               "carries on where it stopped.";
    return "macOS couldn't be prepared. Save a diagnostic report to check what went wrong, then try again.";
}

// The setup's GPU check: reims-vgpu's runtime needs Vulkan 1.3. Older drivers (#199: Intel UHD
// 615, Vulkan 1.1) are refused at the first start, so setup picks compatible graphics at once.
inline bool vulkan_below_floor(bool supported, int major, int minor) {
    return supported && (major < 1 || (major == 1 && minor < 3));
}

// A file the user picked as an existing installer (#191): a complete reims-ctl offline image.
inline bool usable_installer_name(const std::string& filename) {
    const std::string tail = "-offline-installer.img";
    return filename.size() > tail.size() && filename.compare(filename.size() - tail.size(), tail.size(), tail) == 0 &&
           filename.rfind("macOS-", 0) == 0;
}

} // namespace wsm::runtime
