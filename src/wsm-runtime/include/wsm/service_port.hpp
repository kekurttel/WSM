#pragma once
// Who answers on WSM's port. A plain connect() to 127.0.0.1:17421 also succeeds when another
// program listens there, so WSM took that program for its own service, never started wsmd and
// showed the browser's "didn't send any data" page (#258).
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#else
#include "wsm/platform/process.hpp"
#include "wsm/platform/system.hpp"

#include <arpa/inet.h>
#include <dirent.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sstream>
#endif

#include <string>
#include <vector>

#ifdef _WIN32
#pragma comment(lib, "iphlpapi.lib")
#endif

namespace wsm::runtime {

inline constexpr unsigned short kServicePort = 17421;

#ifdef _WIN32
inline constexpr const wchar_t* kServiceExe = L"wsmd.exe";
inline unsigned short service_port() { return kServicePort; }

// File name of a process ("360tray.exe"), or "". A snapshot, not OpenProcess: that one is refused
// for a protected or elevated program, the very kind that tends to sit on the port.
inline std::wstring process_file_name(DWORD pid) {
    std::wstring name;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return name;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    if (Process32FirstW(snap, &e)) do {
        if (e.th32ProcessID == pid) { name = e.szExeFile; break; }
    } while (Process32NextW(snap, &e));
    CloseHandle(snap);
    return name;
}

// Processes a connection to 127.0.0.1:port can reach: listening on 127.0.0.1 or on every address.
inline std::vector<DWORD> port_listeners(unsigned short port) {
    std::vector<DWORD> pids;
    std::vector<unsigned char> buf;
    DWORD size = 0, rc = ERROR_INSUFFICIENT_BUFFER;
    for (int i = 0; i < 5 && rc == ERROR_INSUFFICIENT_BUFFER; ++i) {   // the table can grow in between
        buf.resize(size);
        rc = GetExtendedTcpTable(buf.empty() ? nullptr : buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    }
    if (rc != NO_ERROR || buf.empty()) return pids;
    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (ntohs(static_cast<u_short>(row.dwLocalPort)) != port) continue;
        if (row.dwLocalAddr == htonl(INADDR_LOOPBACK) || row.dwLocalAddr == htonl(INADDR_ANY)) pids.push_back(row.dwOwningPid);
    }
    return pids;
}

// Is `exe` listening on the port? Windows gives a connection to 127.0.0.1 to the program bound to
// exactly that address, so wsmd is reached even while another one listens on 0.0.0.0.
inline bool service_listening(unsigned short port = kServicePort, const wchar_t* exe = kServiceExe) {
    for (DWORD pid : port_listeners(port))
        if (_wcsicmp(process_file_name(pid).c_str(), exe) == 0) return true;
    return false;
}

// What to tell the user when wsmd couldn't start because of another program on its port, or ""
// when none is in the way.
inline std::wstring port_conflict_message(unsigned short port = kServicePort, const wchar_t* exe = kServiceExe) {
    for (DWORD pid : port_listeners(port)) {
        const std::wstring name = process_file_name(pid);
        if (_wcsicmp(name.c_str(), exe) == 0) continue;
        return L"WSM couldn't start because another program is using port " + std::to_wstring(port) + L" on this PC:\n\n" +
               (name.empty() ? L"Process" : name) + L" (process ID " + std::to_wstring(pid) +
               L")\n\nClose that program, then open WSM again.";
    }
    return {};
}

#else
inline constexpr const char* kServiceExe = "wsmd";

// File name of a process ("nginx"), or "".
inline std::string process_file_name(uint32_t pid) { return pid ? wsm::platform::process_name(pid) : std::string(); }

// Processes a connection to 127.0.0.1:port can reach: listening on 127.0.0.1 or on every address,
// IPv4 or a dual-stack IPv6 socket. 0 stands for a listener whose process this user may not see
// (another user's or the system's).
inline std::vector<uint32_t> port_listeners(unsigned short port) {
    // The addresses as /proc/net prints them: each 32-bit word in this CPU's byte order.
    auto word = [](uint32_t network) { char b[9]; std::snprintf(b, sizeof(b), "%08X", network); return std::string(b); };
    const std::string loopback = word(htonl(INADDR_LOOPBACK)), any(8, '0'), mapped = any + any + word(htonl(0xffff));
    std::set<std::string> inodes;
    for (const char* table : {"/proc/net/tcp", "/proc/net/tcp6"}) {
        std::istringstream in(wsm::platform::read_text(table));
        std::string line;
        std::getline(in, line);   // the header
        while (std::getline(in, line)) {
            std::istringstream row(line);
            std::string slot, local, remote, state, queues, timer, retransmits, uid, timeout, inode;
            if (!(row >> slot >> local >> remote >> state >> queues >> timer >> retransmits >> uid >> timeout >> inode)) continue;
            const auto colon = local.find(':');
            if (state != "0A" || colon == std::string::npos) continue;   // 0A = LISTEN
            if (std::strtoul(local.c_str() + colon + 1, nullptr, 16) != port) continue;
            const std::string address = local.substr(0, colon);
            if (address == loopback || address == any || address == any + any + any + any ||
                address == mapped + loopback || address == mapped + any) inodes.insert(inode);
        }
    }
    std::vector<uint32_t> pids;
    if (inodes.empty()) return pids;
    std::set<std::string> seen;
    if (DIR* proc = ::opendir("/proc")) {
        while (const dirent* e = ::readdir(proc)) {
            char* end = nullptr;
            const unsigned long pid = std::strtoul(e->d_name, &end, 10);
            if (!pid || *end) continue;
            const std::string dir = std::string("/proc/") + e->d_name + "/fd";
            DIR* fds = ::opendir(dir.c_str());
            if (!fds) continue;
            while (const dirent* fd = ::readdir(fds)) {
                char target[64];
                const auto n = ::readlink((dir + "/" + fd->d_name).c_str(), target, sizeof(target));
                if (n < 10 || static_cast<size_t>(n) >= sizeof(target) || std::strncmp(target, "socket:[", 8) != 0) continue;
                const std::string inode(target + 8, static_cast<size_t>(n) - 9);
                if (!inodes.count(inode)) continue;
                seen.insert(inode);
                if (std::find(pids.begin(), pids.end(), pid) == pids.end()) pids.push_back(static_cast<uint32_t>(pid));
            }
            ::closedir(fds);
        }
        ::closedir(proc);
    }
    if (seen.size() < inodes.size()) pids.push_back(0);
    return pids;
}

// The port wsmd listens on. WSM_PORT is for tests, which must not meet a WSM that runs already.
inline unsigned short service_port() {
    const long port = std::strtol(wsm::platform::env("WSM_PORT").c_str(), nullptr, 10);
    return port > 0 && port < 65535 ? static_cast<unsigned short>(port) : kServicePort;
}

// Is `exe` listening on the port?
inline bool service_listening(unsigned short port = service_port(), const char* exe = kServiceExe) {
    for (uint32_t pid : port_listeners(port))
        if (process_file_name(pid) == exe) return true;
    return false;
}

// What to tell the user when wsmd couldn't start because of another program on its port, or ""
// when none is in the way.
inline std::string port_conflict_message(unsigned short port = service_port(), const char* exe = kServiceExe) {
    for (uint32_t pid : port_listeners(port)) {
        const std::string name = process_file_name(pid);
        if (name == exe) continue;
        const std::string who = !pid ? std::string("A program of another user (or of the system)")
                              : (name.empty() ? std::string("Process") : name) + " (process ID " + std::to_string(pid) + ")";
        return "WSM couldn't start because another program is using port " + std::to_string(port) + " on this PC:\n\n" +
               who + "\n\nClose that program, then open WSM again.";
    }
    return {};
}
#endif

}  // namespace wsm::runtime
