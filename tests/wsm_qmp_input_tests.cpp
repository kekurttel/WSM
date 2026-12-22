#include "wsm/qmp_unix.hpp"
#include "wsm/platform/socket.hpp"
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

using namespace wsm::platform;
#ifdef _WIN32
static unsigned long own_pid() { return GetCurrentProcessId(); }
#else
static unsigned long own_pid() { return static_cast<unsigned long>(getpid()); }
#endif

static bool read_line(Socket socket, std::string& out) {
    out.clear(); char c;
    while (recv_some(socket, &c, 1) == 1) {
        if (c == '\n') return true;
        if (c != '\r') out += c;
    }
    return false;
}
static void respond(Socket socket, const char* text) {
    send_all(socket, text, std::strlen(text));
}

int main() {
    if (!net_init()) return 1;
    const auto path = (std::filesystem::temp_directory_path() /
        ("wsm-qmp-input-test-" + std::to_string(own_pid()) + ".sock")).string();
    if (std::filesystem::exists(path) || path.size() >= sizeof(sockaddr_un{}.sun_path)) return 1;
    Socket listener = open_socket(AF_UNIX);
    sockaddr_un address{}; address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (listener == kInvalidSocket || bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) || listen(listener, 1)) return 1;
    bool pressed = false, rejected_release = false, retried_release = false;
    std::thread server([&] {
        Socket client = accept_socket(listener);
        set_recv_timeout(client, 3000);
        respond(client, "{\"QMP\":{}}\n");
        std::string request;
        if (read_line(client, request)) respond(client, "{\"return\":{}}\n");
        if (read_line(client, request)) {
            pressed = request.find("\"down\":true") != std::string::npos;
            respond(client, "{\"return\":{}}\n");
        }
        if (read_line(client, request)) {
            rejected_release = request.find("\"down\":false") != std::string::npos;
            respond(client, "{\"error\":{\"class\":\"GenericError\",\"desc\":\"simulated\"}}\n");
        }
        retried_release = read_line(client, request) && request.find("\"down\":false") != std::string::npos;
        if (retried_release) respond(client, "{\"return\":{}}\n");
        close_socket(client);
    });
    const bool result = wsm::core::QmpUnixClient(path).send_key_combo({"ctrl", "c"}, 0);
    server.join(); close_socket(listener);
    std::error_code ec; std::filesystem::remove(path, ec);
    if (!pressed || !rejected_release || !retried_release || result) return 1;
    std::cout << "QMP retries a rejected key release and reports the original error.\n";
}
