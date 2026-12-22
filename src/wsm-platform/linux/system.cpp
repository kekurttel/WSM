#include "wsm/platform/system.hpp"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <sched.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace wsm::platform {
namespace fs = std::filesystem;

std::string env(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}
void set_env(const char* name, const std::string& value) { ::setenv(name, value.c_str(), 1); }
uint32_t process_id() { return static_cast<uint32_t>(::getpid()); }

uint32_t logical_cpus() {
    const long n = ::sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<uint32_t>(n) : 1;
}

std::string read_text(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

MemoryInfo memory() {
    MemoryInfo m;
    const std::string info = read_text("/proc/meminfo");
    auto kib = [&](const char* key) -> uint64_t {
        const auto p = info.find(key);
        return p == std::string::npos ? 0 : std::strtoull(info.c_str() + p + std::strlen(key), nullptr, 10);
    };
    m.total_bytes = kib("MemTotal:") << 10;
    m.available_bytes = kib("MemAvailable:") << 10;
    m.commit_available_bytes = m.available_bytes + (kib("SwapFree:") << 10);
    return m;
}

uint64_t disk_free_bytes(const std::string& path) {
    std::error_code ec;
    fs::path p = path.empty() ? fs::path("/") : fs::absolute(path, ec);
    for (;;) {
        struct statvfs v {};
        if (::statvfs(p.c_str(), &v) == 0) return static_cast<uint64_t>(v.f_bavail) * v.f_frsize;
        const fs::path up = p.parent_path();
        if (up.empty() || up == p) return 0;
        p = up;
    }
}

std::string kernel_release() {
    utsname u{};
    return ::uname(&u) == 0 ? u.release : "";
}

std::string os_name() {
    std::string name;
    std::istringstream in(read_text("/etc/os-release"));
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("PRETTY_NAME=", 0) != 0) continue;
        name = line.substr(12);
        if (name.size() >= 2 && (name.front() == '"' || name.front() == '\'')) name = name.substr(1, name.size() - 2);
    }
    return (name.empty() ? "Linux" : name) + " (Linux " + kernel_release() + ")";
}

std::string cpu_name() {
    std::istringstream in(read_text("/proc/cpuinfo"));
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("model name", 0) != 0) continue;
        const auto colon = line.find(':');
        if (colon != std::string::npos && colon + 2 < line.size()) return line.substr(colon + 2);
    }
    return "Unknown x86_64 CPU";
}

} // namespace wsm::platform
