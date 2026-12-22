#pragma once
#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#else
#include "wsm/platform/dirs.hpp"
#include "wsm/platform/system.hpp"
#endif
#include "wsm/platform/path.hpp"
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

namespace wsm::core {

using wsm::platform::np;

#ifdef _WIN32

// Portable, machine-agnostic WSM path resolver.
// Priority:
//   1. %WSM_ROOT% environment variable (if set)
//   2. %LOCALAPPDATA%\WSM\root.txt (user-selected storage folder in WSM Manager)
//   3. Directory containing the executable if it contains a `runtime` or `ui` sibling
//   4. %LOCALAPPDATA%\WSM (universal default on any Windows 10/11 PC)
inline std::string resolve_wsm_root() {
    namespace fs = std::filesystem;

    // 1. Environment variable override
    char env_buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableA("WSM_ROOT", env_buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::string(env_buf, n);
    }

    // 2. Persistent user-chosen storage path (%LOCALAPPDATA%\WSM\root.txt)
    char local_app[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local_app))) {
        fs::path cfg = fs::path(local_app) / "WSM" / "root.txt";
        if (fs::exists(cfg)) {
            std::ifstream f(cfg);
            std::string line;
            if (std::getline(f, line) && !line.empty()) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
                if (!line.empty()) return line;
            }
        }
    }

    // 3. Portable layout relative to exe (e.g. <root>\bin\wsmd.exe or <root>\build\native\bin\wsmd.exe)
    char exe_buf[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, exe_buf, MAX_PATH) > 0) {
        fs::path p = fs::path(exe_buf).parent_path();
        for (int up = 0; up < 4; ++up) {
            if (fs::exists(p / "src" / "wsm-manager") || fs::exists(p / "ui")) {
                return p.string();
            }
            if (!p.has_parent_path() || p == p.parent_path()) break;
            p = p.parent_path();
        }
    }

    // 4. Universal fallback: %LOCALAPPDATA%\WSM
    if (local_app[0] != '\0') {
        return (fs::path(local_app) / "WSM").string();
    }
    return "C:\\WSM";
}

inline bool save_wsm_root(const std::string& new_root) {
    namespace fs = std::filesystem;
    char local_app[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local_app))) return false;
    fs::path dir = fs::path(local_app) / "WSM";
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::ofstream f(dir / "root.txt", std::ios::trunc);
    if (!f) return false;
    f << new_root << "\n";
    return true;
}

// Auto-tunes guest vCPUs & RAM dynamically for ANY host PC (8 GB / 16 GB / 32 GB / 64 GB+)
inline void compute_recommended_guest_resources(uint32_t& out_vcpus, uint32_t& out_ram_mb) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    uint32_t threads = si.dwNumberOfProcessors;
    out_vcpus = (threads >= 12) ? 6 : (threads >= 8 ? 4 : (threads >= 4 ? 2 : 2));

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    uint64_t total_mb = 8192;
    if (GlobalMemoryStatusEx(&ms)) {
        total_mb = ms.ullTotalPhys / (1024ULL * 1024ULL);
    }
    // Use ~33% of host RAM, clamped to [4096 MB, 12288 MB] so Windows never swap-thrashes
    uint64_t target = (total_mb / 3ULL / 1024ULL) * 1024ULL;
    if (target < 4096) target = 4096;
    if (target > 12288) target = 12288;
    out_ram_mb = static_cast<uint32_t>(target);
}

#else

// Linux: the same order with XDG folders.
//   1. $WSM_ROOT
//   2. $XDG_CONFIG_HOME/wsm/root.txt (the storage folder chosen in WSM Manager)
//   3. A portable folder: the executable's, or one above it, holding `ui/index.html` or `src/wsm-manager`
//   4. $XDG_DATA_HOME/wsm (~/.local/share/wsm)
inline std::string resolve_wsm_root() {
    namespace fs = std::filesystem;
    if (std::string root = wsm::platform::env("WSM_ROOT"); !root.empty()) return root;
    std::error_code ec;
    {
        std::ifstream f(wsm::platform::config_dir() / "root.txt");
        std::string line;
        if (std::getline(f, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) return line;
        }
    }
    fs::path p = wsm::platform::executable_path().parent_path();
    for (int up = 0; up < 4 && !p.empty() && p != p.root_path(); ++up, p = p.parent_path())
        if (fs::exists(p / "src" / "wsm-manager", ec) || fs::exists(p / "ui" / "index.html", ec)) return p.string();
    return wsm::platform::data_dir().string();
}

inline bool save_wsm_root(const std::string& new_root) {
    std::error_code ec;
    const auto dir = wsm::platform::config_dir();
    std::filesystem::create_directories(dir, ec);
    std::ofstream f(dir / "root.txt", std::ios::trunc);
    f << new_root << "\n";
    return static_cast<bool>(f.flush());
}

// The same shares of the host as on Windows: a third of its memory, 4 to 12 GiB.
inline void compute_recommended_guest_resources(uint32_t& out_vcpus, uint32_t& out_ram_mb) {
    const uint32_t threads = wsm::platform::logical_cpus();
    out_vcpus = threads >= 12 ? 6 : threads >= 8 ? 4 : 2;
    const uint64_t total = wsm::platform::memory().total_bytes >> 20;
    uint64_t target = ((total ? total : 8192) / 3 / 1024) * 1024;
    if (target < 4096) target = 4096;
    if (target > 12288) target = 12288;
    out_ram_mb = static_cast<uint32_t>(target);
}

#endif

// A file WSM ships (`ui`, `src/wsm-guest/...`), given relative to the WSM folder with '/'. A
// portable folder and the Windows setup keep these in the WSM folder itself; a Linux package puts
// them in <prefix>/share/wsm, away from the user's data. WSM_SHARE_DIR overrides that folder.
inline std::string wsm_asset(const std::string& root, const std::string& relative) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path own = fs::path(root) / fs::path(relative).make_preferred();
#ifndef _WIN32
    if (fs::exists(own, ec)) return own.string();
    if (const std::string share = wsm::platform::env("WSM_SHARE_DIR"); !share.empty() && fs::exists(fs::path(share) / relative, ec))
        return (fs::path(share) / relative).string();
    fs::path p = wsm::platform::executable_path().parent_path();
    for (int up = 0; up < 4 && !p.empty(); ++up, p = p.parent_path()) {
        if (fs::exists(p / "share" / "wsm" / relative, ec)) return (p / "share" / "wsm" / relative).string();
        if (fs::exists(p / "src" / "wsm-manager", ec) && fs::exists(p / relative, ec)) return (p / relative).string();
        if (p == p.root_path()) break;
    }
#endif
    return own.string();
}

// reims-ctl and reims-util, which own the macOS runtime. On Linux also a package's copy
// (<prefix>/lib/wsm) and upstream's own install (~/.cargo/bin).
inline std::string wsm_tool(const std::string& root, const std::string& name) {
    namespace fs = std::filesystem;
    const fs::path own = fs::path(root) / "cache" / "cargo" / "bin" / (name + wsm::platform::kExeSuffix);
#ifndef _WIN32
    std::error_code ec;
    if (fs::exists(own, ec)) return own.string();
    const fs::path bin = wsm::platform::executable_path().parent_path();
    for (const fs::path& c : {bin.parent_path() / "lib" / "wsm" / name, bin / name, wsm::platform::home_dir() / ".cargo" / "bin" / name})
        if (fs::is_regular_file(c, ec)) return c.string();
#endif
    return own.string();
}

// A program of the runtime's own QEMU ("qemu-system-x86_64", "qemu-img").
inline std::string runtime_qemu(const std::string& root, const std::string& program = "qemu-system-x86_64") {
    return root + np("\\runtime\\reims-ctl\\qemu\\current\\bin\\") + program + wsm::platform::kExeSuffix;
}

} // namespace wsm::core
