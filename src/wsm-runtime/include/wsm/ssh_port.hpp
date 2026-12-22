#pragma once
// The runtime's SSH forward (127.0.0.1:<port> -> macOS :22) lives in vm.toml ([network] ssh_port).
// It used to be 2222 everywhere; another program already listening on 2222 (a dev container,
// another VM, Docker, WSL port proxy, ...) made QEMU fail to start or WSM talk to the wrong server.
// Everything now reads the port from vm.toml, and RuntimeHost/Provisioner move it to a free port
// before starting the runtime when the configured one is taken.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include "wsm/platform/socket.hpp"
#endif
#include "wsm/platform/path.hpp"

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

namespace wsm::runtime {

inline constexpr int kDefaultSshPort = 2222;

inline std::string runtime_vm_toml_path(const std::string& root, const std::string& vm = "wsm-default") {
    using wsm::platform::np;
    return root + np("\\runtime\\reims-ctl\\vms\\") + vm + np("\\vm.toml");
}

// Reads `ssh_port = N` from vm.toml; 2222 when the file or key is missing.
inline int runtime_ssh_port(const std::string& root, const std::string& vm = "wsm-default") {
    std::ifstream in(runtime_vm_toml_path(root, vm), std::ios::binary);
    if (!in) return kDefaultSshPort;
    std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    size_t at = 0;
    while ((at = all.find("ssh_port", at)) != std::string::npos) {
        const bool line_start = at == 0 || all[at - 1] == '\n' || all[at - 1] == ' ' || all[at - 1] == '\t';
        size_t p = at + 8;
        at = p;
        if (!line_start) continue;
        while (p < all.size() && (all[p] == ' ' || all[p] == '\t')) ++p;
        if (p >= all.size() || all[p] != '=') continue;
        ++p;
        while (p < all.size() && (all[p] == ' ' || all[p] == '\t')) ++p;
        const int v = std::atoi(all.c_str() + p);
        if (v > 0 && v < 65536) return v;
    }
    return kDefaultSshPort;
}

// True when nothing listens on 127.0.0.1:<port> (and nothing holds it exclusively).
#ifndef _WIN32
// Bound without SO_REUSEADDR: that also refuses a port something listens on at every address, and
// one a connection that just closed still holds, which QEMU's own bind may not get either.
inline bool tcp_port_free(int port) {
    const auto s = wsm::platform::open_socket(AF_INET);
    if (s == wsm::platform::kInvalidSocket) return false;
    // As QEMU binds it: without this the closed connections of a runtime that just stopped
    // (TIME_WAIT) made its own port look taken, and a quick restart moved SSH to another one. A
    // program that listens there still refuses the bind.
    const int on = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool free_port = ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    wsm::platform::close_socket(s);
    return free_port;
}
#else
inline bool tcp_port_free(int port) {
    WSADATA wsa{};
    const bool started = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bool free_port = false;
    if (s != INVALID_SOCKET) {
        BOOL excl = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<u_short>(port));
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        free_port = bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
        closesocket(s);
    }
    if (started) WSACleanup();
    return free_port;
}
#endif

// A free loopback port for the SSH forward: the preferred one, 2222, then a WSM range, then one
// the system hands out. 0 only if the system has no ports at all.
inline int pick_free_ssh_port(int preferred) {
    if (preferred > 0 && tcp_port_free(preferred)) return preferred;
    if (tcp_port_free(kDefaultSshPort)) return kDefaultSshPort;
    for (int p = 52222; p < 52322; ++p) if (tcp_port_free(p)) return p;
    int got = 0;
#ifndef _WIN32
    const auto s = wsm::platform::open_socket(AF_INET);
    if (s != wsm::platform::kInvalidSocket) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 &&
            ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) == 0)
            got = ntohs(a.sin_port);
        wsm::platform::close_socket(s);
    }
#else
    WSADATA wsa{};
    const bool started = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s != INVALID_SOCKET) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        int len = sizeof(a);
        if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 &&
            getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) == 0)
            got = ntohs(a.sin_port);
        closesocket(s);
    }
    if (started) WSACleanup();
#endif
    return got;
}

} // namespace wsm::runtime
