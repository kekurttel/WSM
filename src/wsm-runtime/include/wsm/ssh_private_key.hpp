#pragma once
#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#else
#include "wsm/platform/dirs.hpp"
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

namespace wsm::runtime {
// Restrict a file or directory to the current account, including inherited permissions.
#ifndef _WIN32
// ssh refuses a private key others can read. Mode 0600 (0700 for a folder) and this account as its
// owner; false where the drive doesn't keep modes (vfat, exFAT, some network folders) or the file
// belongs to somebody else.
inline bool restrict_to_current_account(const std::filesystem::path& path, bool directory = false) {
    // O_NOFOLLOW: a link planted in its place must not get another file's mode changed.
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | (directory ? O_DIRECTORY : 0));
    if (fd < 0 && errno == EACCES) {   // its own mode shuts even us out
        struct stat own{};
        if (::lstat(path.c_str(), &own) != 0 || S_ISLNK(own.st_mode) || own.st_uid != ::geteuid() ||
            ::chmod(path.c_str(), directory ? 0700 : 0600) != 0) return false;
        return restrict_to_current_account(path, directory);
    }
    if (fd < 0) return false;
    const mode_t wanted = directory ? 0700 : 0600;
    struct stat st{};
    bool ok = ::fstat(fd, &st) == 0 && st.st_uid == ::geteuid() && (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode));
    if (ok && (st.st_mode & 07777) != wanted)
        ok = ::fchmod(fd, wanted) == 0 && ::fstat(fd, &st) == 0 && (st.st_mode & 07777) == wanted;
    ::close(fd);
    return ok;
}
#else
inline bool restrict_to_current_account(const std::filesystem::path& path, bool directory = false) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> bytes(size);
    bool ok = size && GetTokenInformation(token, TokenUser, bytes.data(), size, &size);
    CloseHandle(token);
    if (!ok) return false;
    auto* sid = reinterpret_cast<TOKEN_USER*>(bytes.data())->User.Sid;
    EXPLICIT_ACCESSW entry{};
    entry.grfAccessPermissions = FILE_ALL_ACCESS;
    entry.grfAccessMode = SET_ACCESS;
    entry.grfInheritance = directory ? SUB_CONTAINERS_AND_OBJECTS_INHERIT : NO_INHERITANCE;
    entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entry.Trustee.TrusteeType = TRUSTEE_IS_USER;
    entry.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);
    PACL acl = nullptr;
    if (SetEntriesInAclW(1, &entry, nullptr, &acl) != ERROR_SUCCESS) return false;
    std::wstring name = path.wstring();
    DWORD rc = SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr);
    LocalFree(acl);
    if (rc != ERROR_SUCCESS) return false;
    PACL actual = nullptr; PSECURITY_DESCRIPTOR descriptor = nullptr;
    rc = GetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                               nullptr, nullptr, &actual, nullptr, &descriptor);
    if (rc != ERROR_SUCCESS) return false;
    ACL_SIZE_INFORMATION info{}; void* item = nullptr;
    SECURITY_DESCRIPTOR_CONTROL control{}; DWORD revision = 0;
    ok = actual && GetSecurityDescriptorControl(descriptor, &control, &revision) &&
         (control & SE_DACL_PROTECTED) && GetAclInformation(actual, &info, sizeof(info), AclSizeInformation) &&
         info.AceCount == 1 && GetAce(actual, 0, &item);
    if (ok) {
        auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(item);
        ok = ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && EqualSid(sid, &ace->SidStart) &&
             (ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS;
    }
    LocalFree(descriptor);
    return ok;
}
#endif

inline bool same_key_contents(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::ifstream x(a, std::ios::binary), y(b, std::ios::binary);
    if (!x || !y) return false;
    return std::string(std::istreambuf_iterator<char>(x), {}) == std::string(std::istreambuf_iterator<char>(y), {});
}

#ifndef _WIN32
// A copy only this account can read, complete and on disk before it gets its name.
inline bool copy_private_file(const std::filesystem::path& from, const std::filesystem::path& to) {
    static std::atomic<unsigned> count{0};
    std::ifstream in(from, std::ios::binary);
    if (!in) return false;
    const std::string bytes((std::istreambuf_iterator<char>(in)), {});
    if (in.bad() || bytes.empty()) return false;
    const auto temp = to.parent_path() / ("key-" + std::to_string(::getpid()) + "-" + std::to_string(++count) + ".tmp");
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool ok = ::fchmod(fd, 0600) == 0;
    for (size_t done = 0; ok && done < bytes.size();) {
        const ssize_t n = ::write(fd, bytes.data() + done, bytes.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) ok = false;
        else done += static_cast<size_t>(n);
    }
    ok = ok && ::fsync(fd) == 0;
    ok = ::close(fd) == 0 && ok;
    ok = ok && ::rename(temp.c_str(), to.c_str()) == 0;
    if (!ok) ::unlink(temp.c_str());
    return ok;
}
#endif

// The guest key remains in its install. If that drive cannot enforce ACLs, use a
// protected per-install copy on the Windows profile drive (on Linux in $XDG_DATA_HOME/wsm/ssh),
// never one shared by installs.
inline std::string ssh_private_key_path_impl(const std::string& root, bool force_profile_copy) {
    namespace fs = std::filesystem;
    const fs::path key = fs::path(root) / "runtime" / "config" / "guest" / "id_ed25519";
    std::error_code ec;
    if (!fs::is_regular_file(key, ec)) return {};
    if (!force_profile_copy && restrict_to_current_account(key)) return key.string();
#ifdef _WIN32
    char local[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
#endif
    // Stable FNV-1a identity, rather than the same filename for unrelated WSM roots.
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : fs::path(root).lexically_normal().string()) { h ^= c; h *= 1099511628211ull; }
    std::ostringstream id; id << std::hex << std::setw(16) << std::setfill('0') << h;
#ifdef _WIN32
    const fs::path dir = fs::path(local) / "WSM" / "ssh" / id.str();
#else
    const fs::path dir = wsm::platform::data_dir() / "ssh" / id.str();
#endif
    fs::create_directories(dir, ec);
    if (ec || !restrict_to_current_account(dir, true)) return {};
    const fs::path copy = dir / "id_ed25519";
    if (same_key_contents(key, copy) && restrict_to_current_account(copy)) return copy.string();
#ifndef _WIN32
    if (!copy_private_file(key, copy)) return {};
#else
    const fs::path temp = dir / ("key-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetCurrentThreadId()) + ".tmp");
    if (!CopyFileW(key.c_str(), temp.c_str(), TRUE)) return {};
    const bool safe = restrict_to_current_account(temp) &&
        MoveFileExW(temp.c_str(), copy.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!safe) { DeleteFileW(temp.c_str()); return {}; }
#endif
    return restrict_to_current_account(copy) ? copy.string() : std::string{};
}
inline std::string ssh_private_key_path(const std::string& root) {
    return ssh_private_key_path_impl(root, false);
}
}
