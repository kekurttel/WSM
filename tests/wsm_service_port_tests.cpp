// Real sockets on this PC: who is listening on a port, as WSM's launchers ask it (#258).
#include "wsm/service_port.hpp"

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include "wsm/platform/socket.hpp"
#endif

#include <cstdio>
#include <filesystem>

#ifdef _WIN32
#pragma comment(lib, "ws2_32.lib")
#endif

using namespace wsm::runtime;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

#ifdef _WIN32
static SOCKET listen_on(u_long address, unsigned short& port, bool exclusive) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int on = 1;
    if (exclusive) setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on), sizeof(on));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(address);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(s, 4) != 0) { closesocket(s); return INVALID_SOCKET; }
    int len = sizeof(a);
    getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
    port = ntohs(a.sin_port);
    return s;
}

int main() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const std::wstring self = std::filesystem::path(path).filename().wstring();
    CHECK(_wcsicmp(process_file_name(GetCurrentProcessId()).c_str(), self.c_str()) == 0);

    // Another program on every address: it accepts connections to 127.0.0.1, but it isn't wsmd.
    unsigned short port = 0;
    SOCKET other = listen_on(INADDR_ANY, port, false);
    CHECK(other != INVALID_SOCKET);
    CHECK(!service_listening(port, L"wsmd.exe"));
    CHECK(service_listening(port, self.c_str()));
    const std::wstring message = port_conflict_message(port, L"wsmd.exe");
    CHECK(message.find(self) != std::wstring::npos);
    CHECK(message.find(std::to_wstring(port)) != std::wstring::npos);
    CHECK(port_conflict_message(port, self.c_str()).empty());

    // wsmd binds as it does in wsmd.cpp, beside it, and gets the connections.
    SOCKET service = listen_on(INADDR_LOOPBACK, port, true);
    CHECK(service != INVALID_SOCKET);
    SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(connect(client, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0);
    fd_set ready;
    FD_ZERO(&ready);
    FD_SET(service, &ready);
    timeval wait{2, 0};
    CHECK(select(0, &ready, nullptr, nullptr, &wait) == 1);
    closesocket(client);
    closesocket(service);
    closesocket(other);

    // Nobody there.
    CHECK(!service_listening(port, self.c_str()));
    CHECK(port_conflict_message(port, L"wsmd.exe").empty());
    WSACleanup();
    if (!failures) std::printf("service port tests passed\n");
    return failures ? 1 : 0;
}
#else
using namespace wsm::platform;

static Socket listen_on(int family, bool any, uint16_t port) {
    const Socket s = open_socket(family);
    const int on = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    int rc;
    if (family == AF_INET6) {
        const int only = 0;   // 127.0.0.1 reaches it as well
        ::setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof(only));
        sockaddr_in6 a{};
        a.sin6_family = AF_INET6;
        a.sin6_port = htons(port);
        a.sin6_addr = any ? in6addr_any : in6addr_loopback;
        rc = ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    } else {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(any ? INADDR_ANY : INADDR_LOOPBACK);
        rc = ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    }
    if (rc != 0 || ::listen(s, 4) != 0) { close_socket(s); return kInvalidSocket; }
    return s;
}

int main() {
    const std::string self = std::filesystem::read_symlink("/proc/self/exe").filename().string();
    CHECK(process_file_name(process_id()) == self);
    CHECK(process_file_name(0).empty());

    // Another program on every address: it accepts connections to 127.0.0.1, but it isn't wsmd.
    Socket other = listen_on(AF_INET, true, 0);
    CHECK(other != kInvalidSocket);
    const uint16_t port = local_port(other);
    CHECK(port_listeners(port) == std::vector<uint32_t>{process_id()});
    CHECK(!service_listening(port, "wsmd"));
    CHECK(service_listening(port, self.c_str()));
    const std::string message = port_conflict_message(port, "wsmd");
    CHECK(message.find(self + " (process ID " + std::to_string(process_id()) + ")") != std::string::npos);
    CHECK(message.find(std::to_string(port)) != std::string::npos);
    CHECK(port_conflict_message(port, self.c_str()).empty());
    // Unlike on Windows, wsmd can't listen beside it: that is when the message is shown.
    CHECK(listen_loopback(port) == kInvalidSocket);
    close_socket(other);

    // A dual-stack IPv6 listener stands in the way too; one on ::1 alone doesn't.
    other = listen_on(AF_INET6, true, port);
    if (other != kInvalidSocket) {
        CHECK(service_listening(port, self.c_str()));
        close_socket(other);
        other = listen_on(AF_INET6, false, port);
        CHECK(!service_listening(port, self.c_str()));
        close_socket(other);
    } else std::printf("no IPv6 here: that part skipped\n");

    // wsmd's own way of listening. A connection that isn't a listener doesn't count.
    const Socket service = listen_loopback(port);
    CHECK(service != kInvalidSocket);
    CHECK(service_listening(port, self.c_str()));
    const Socket client = connect_loopback(port);
    CHECK(client != kInvalidSocket && wait_readable(service, 2000) == 1);
    CHECK(port_listeners(local_port(client)).empty());
    close_socket(client);
    close_socket(service);

    // Nobody there.
    CHECK(!service_listening(port, self.c_str()));
    CHECK(port_conflict_message(port, "wsmd").empty());

    // A listener of another user: its process can't be seen, it is in the way all the same. Any
    // such port of this PC will do (most have CUPS, a resolver or sshd).
    bool found = false;
    std::istringstream table(read_text("/proc/net/tcp"));
    std::string line, slot, local, remote, state, a, b, c, uid;
    std::getline(table, line);
    while (!found && std::getline(table, line)) {
        std::istringstream row(line);
        row >> slot >> local >> remote >> state >> a >> b >> c >> uid;
        if (state != "0A" || uid == std::to_string(::getuid()) || (local.rfind("00000000:", 0) != 0 && local.rfind("0100007F:", 0) != 0)) continue;
        const auto taken = static_cast<uint16_t>(std::strtoul(local.c_str() + 9, nullptr, 16));
        const auto pids = port_listeners(taken);
        if (std::find(pids.begin(), pids.end(), 0u) == pids.end()) continue;   // run as root: all is seen
        found = true;
        CHECK(!service_listening(taken, "wsmd"));
        if (pids.size() == 1) CHECK(port_conflict_message(taken, "wsmd").find("A program of another user") != std::string::npos);
    }
    if (!found) std::printf("no listener of another user here: that part skipped\n");

    set_env("WSM_PORT", "23456");
    CHECK(service_port() == 23456);
    set_env("WSM_PORT", "nonsense");
    CHECK(service_port() == kServicePort);
    if (!failures) std::printf("service port tests passed\n");
    return failures ? 1 : 0;
}
#endif
