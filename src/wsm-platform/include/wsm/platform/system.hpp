#pragma once
// Small host facts and waits.
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

namespace wsm::platform {

inline void sleep_ms(uint64_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
// Milliseconds on a clock that never steps back (GetTickCount64's role).
inline uint64_t tick_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::string env(const char* name);   // "" when unset
void set_env(const char* name, const std::string& value);

uint32_t process_id();
uint32_t logical_cpus();
struct MemoryInfo {
    uint64_t total_bytes = 0;
    uint64_t available_bytes = 0;
    uint64_t commit_available_bytes = 0;   // available memory and free swap together
};
MemoryInfo memory();
uint64_t disk_free_bytes(const std::string& path);   // of its nearest existing parent; 0 when unknown

std::string os_name();         // "CachyOS (Linux 7.3.9-1-cachyos)"
std::string kernel_release();
std::string cpu_name();

// A file's whole text, or "" (for /proc and /sys, whose files report no size).
std::string read_text(const std::string& path);

} // namespace wsm::platform
