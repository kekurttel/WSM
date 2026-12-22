#pragma once
#ifdef _WIN32
#include <windows.h>
#else
#include "wsm/platform/process.hpp"
#include <cstdint>
#include <string>
#include <sys/stat.h>
#endif
#include <filesystem>
namespace wsm::runtime {
#ifdef _WIN32
inline bool same_executable_file(const std::filesystem::path& a, const std::filesystem::path& b) {
    HANDLE first = CreateFileW(a.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    HANDLE second = CreateFileW(b.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    BY_HANDLE_FILE_INFORMATION x{}, y{};
    const bool same = first != INVALID_HANDLE_VALUE && second != INVALID_HANDLE_VALUE &&
        GetFileInformationByHandle(first, &x) && GetFileInformationByHandle(second, &y) &&
        x.dwVolumeSerialNumber == y.dwVolumeSerialNumber && x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
    if (first != INVALID_HANDLE_VALUE) CloseHandle(first);
    if (second != INVALID_HANDLE_VALUE) CloseHandle(second);
    return same;
}
inline bool process_runs_executable(DWORD pid, const std::filesystem::path& executable) {
    if (!pid) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    wchar_t image[32768]{}; DWORD length = 32768, code = 0;
    const bool alive = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE && QueryFullProcessImageNameW(process, 0, image, &length);
    CloseHandle(process);
    return alive && same_executable_file(image, executable);
}
#else
inline bool same_executable_file(const std::filesystem::path& a, const std::filesystem::path& b) {
    struct stat x{}, y{};
    return ::stat(a.c_str(), &x) == 0 && ::stat(b.c_str(), &y) == 0 && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}
inline bool process_runs_executable(uint32_t pid, const std::filesystem::path& executable) {
    if (executable.empty() || !wsm::platform::process_alive(pid)) return false;
    // The link reaches the running file itself, also when its name is gone.
    if (same_executable_file("/proc/" + std::to_string(pid) + "/exe", executable)) return true;
    // An update puts a new file under the same name while the old one still runs ("... (deleted)").
    const std::string running = wsm::platform::process_executable(pid);
    if (running.empty()) return false;
    std::error_code ec;
    const auto wanted = std::filesystem::weakly_canonical(executable, ec);
    return !ec && std::filesystem::path(running) == wanted;
}
#endif
}
