#pragma once
// The few socket differences between Winsock and POSIX, so the HTTP, WebDAV, SSH-port and QMP code
// is written once. Sockets made here are never inherited by a child process.
#include <cstdint>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace wsm::platform {

#ifdef _WIN32
using Socket = SOCKET;
inline constexpr Socket kInvalidSocket = INVALID_SOCKET;
#else
using Socket = int;
inline constexpr Socket kInvalidSocket = -1;
#endif

inline bool net_init() {
#ifdef _WIN32
    static const bool ok = [] { WSADATA w{}; return WSAStartup(MAKEWORD(2, 2), &w) == 0; }();
    return ok;
#else
    return true;
#endif
}

inline int net_error() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

inline void close_socket(Socket s) {
    if (s == kInvalidSocket) return;
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
}

inline void shutdown_socket(Socket s) {
#ifdef _WIN32
    ::shutdown(s, SD_BOTH);
#else
    ::shutdown(s, SHUT_RDWR);
#endif
}

inline Socket open_socket(int family, int type = SOCK_STREAM) {
    if (!net_init()) return kInvalidSocket;
#ifdef _WIN32
    return WSASocketW(family, type, 0, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#else
    return ::socket(family, type | SOCK_CLOEXEC, 0);
#endif
}

inline Socket accept_socket(Socket listener, sockaddr* addr = nullptr, socklen_t* len = nullptr) {
#ifdef _WIN32
    const Socket s = ::accept(listener, addr, len);
    if (s != kInvalidSocket) SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0);
    return s;
#else
    Socket s;
    do { s = ::accept4(listener, addr, len, SOCK_CLOEXEC); } while (s < 0 && errno == EINTR);
    return s;
#endif
}

// 0 = no limit.
inline void set_recv_timeout(Socket s, uint32_t ms) {
#ifdef _WIN32
    const DWORD t = ms;
#else
    const timeval t{static_cast<time_t>(ms / 1000), static_cast<suseconds_t>((ms % 1000) * 1000)};
#endif
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&t), sizeof(t));
}
inline void set_send_timeout(Socket s, uint32_t ms) {
#ifdef _WIN32
    const DWORD t = ms;
#else
    const timeval t{static_cast<time_t>(ms / 1000), static_cast<suseconds_t>((ms % 1000) * 1000)};
#endif
    ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&t), sizeof(t));
}
inline void set_no_delay(Socket s) {
    const int on = 1;
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
}

// recv/send that never raise SIGPIPE and go on after a signal.
inline long recv_some(Socket s, void* data, size_t size) {
#ifdef _WIN32
    return ::recv(s, static_cast<char*>(data), static_cast<int>(size), 0);
#else
    ssize_t n;
    do { n = ::recv(s, data, size, 0); } while (n < 0 && errno == EINTR);
    return static_cast<long>(n);
#endif
}
inline long send_some(Socket s, const void* data, size_t size) {
#ifdef _WIN32
    return ::send(s, static_cast<const char*>(data), static_cast<int>(size), 0);
#else
    ssize_t n;
    do { n = ::send(s, data, size, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    return static_cast<long>(n);
#endif
}
inline bool send_all(Socket s, const void* data, size_t size) {
    const char* p = static_cast<const char*>(data);
    while (size) {
        const long n = send_some(s, p, size);
        if (n <= 0) return false;
        p += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

// >0 readable (or closed), 0 timeout, <0 error.
inline int wait_readable(Socket s, int timeout_ms) {
#ifdef _WIN32
    WSAPOLLFD p{s, POLLRDNORM, 0};
    return WSAPoll(&p, 1, timeout_ms);
#else
    pollfd p{s, POLLIN, 0};
    int n;
    do { n = ::poll(&p, 1, timeout_ms); } while (n < 0 && errno == EINTR);
    return n;
#endif
}

inline Socket connect_loopback(uint16_t port, uint32_t timeout_ms = 0) {
    const Socket s = open_socket(AF_INET);
    if (s == kInvalidSocket) return s;
    if (timeout_ms) { set_recv_timeout(s, timeout_ms); set_send_timeout(s, timeout_ms); }
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { close_socket(s); return kInvalidSocket; }
    return s;
}

// Listens on 127.0.0.1:port (0 = any free one). Two programs never share it: Windows needs
// SO_EXCLUSIVEADDRUSE for that; on Linux SO_REUSEADDR only skips a closed connection's TIME_WAIT.
inline Socket listen_loopback(uint16_t port, int backlog = 64) {
    const Socket s = open_socket(AF_INET);
    if (s == kInvalidSocket) return s;
    const int on = 1;
#ifdef _WIN32
    ::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on), sizeof(on));
#else
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(s, backlog) != 0) {
        close_socket(s);
        return kInvalidSocket;
    }
    return s;
}

inline uint16_t local_port(Socket s) {
    sockaddr_in a{};
    socklen_t n = sizeof(a);
    return ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &n) == 0 ? ntohs(a.sin_port) : static_cast<uint16_t>(0);
}

inline Socket connect_unix(const std::string& path, uint32_t timeout_ms = 0) {
    const Socket s = open_socket(AF_UNIX);
    if (s == kInvalidSocket) return s;
    if (timeout_ms) { set_recv_timeout(s, timeout_ms); set_send_timeout(s, timeout_ms); }
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::string name = path;
#ifndef _WIN32
    // sun_path holds 107 bytes: a socket in a deeper folder is reached through that folder's
    // descriptor instead.
    int dir = -1;
    const auto slash = path.rfind('/');
    if (name.size() >= sizeof(a.sun_path) && slash != std::string::npos) {
        dir = ::open(path.substr(0, slash + 1).c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (dir >= 0) name = "/proc/self/fd/" + std::to_string(dir) + path.substr(slash);
    }
#endif
    bool ok = name.size() < sizeof(a.sun_path);
    if (ok) {
        std::memcpy(a.sun_path, name.c_str(), name.size() + 1);
        ok = ::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    }
#ifndef _WIN32
    if (dir >= 0) ::close(dir);
#endif
    if (!ok) { close_socket(s); return kInvalidSocket; }
    return s;
}

} // namespace wsm::platform
