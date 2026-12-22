#include "wsm/qmp_unix.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"
#ifndef _WIN32
#include <signal.h>
#include <sys/wait.h>
#endif
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace wsm::platform;

static bool line(Socket s) {
    char c;
    while (recv_some(s, &c, 1) == 1) if (c == '\n') return true;
    return false;
}
static void reply(Socket s, const char* text) { send_all(s, text, strlen(text)); }

// A helper started the plain way, inheriting whatever may be inherited.
#ifdef _WIN32
static unsigned long own_pid() { return GetCurrentProcessId(); }
struct Helper {
    PROCESS_INFORMATION child{};
    bool start() {
        wchar_t exe[MAX_PATH]{}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring command = L"\"" + std::wstring(exe) + L"\" --hold";
        STARTUPINFOW startup{}; startup.cb = sizeof(startup);
        return CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                              CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child) != 0;
    }
    void stop() {
        TerminateProcess(child.hProcess, 0); WaitForSingleObject(child.hProcess, 5000);
        CloseHandle(child.hThread); CloseHandle(child.hProcess);
    }
};
#else
static unsigned long own_pid() { return static_cast<unsigned long>(getpid()); }
struct Helper {
    pid_t child = -1;
    bool start() {   // fork and exec without closing anything, as a library's own popen() would
        child = fork();
        if (child == 0) { execl("/proc/self/exe", "helper", "--hold", static_cast<char*>(nullptr)); _exit(127); }
        return child > 0;
    }
    void stop() { kill(child, SIGKILL); waitpid(child, nullptr, 0); }
};
#endif

int main(int argc, char**) {
    if (argc > 1) { sleep_ms(5000); return 0; }
    if (!net_init()) return 1;
    for (bool persistent : {false, true}) {
        const auto path = (std::filesystem::temp_directory_path() /
            ("qmp-inherit-" + std::to_string(own_pid()) + (persistent ? "s" : "c") + ".sock")).string();
        if (path.size() >= sizeof(sockaddr_un{}.sun_path)) return 1;
        Socket listener = open_socket(AF_UNIX);
        sockaddr_un address{}; address.sun_family = AF_UNIX;
        memcpy(address.sun_path, path.c_str(), path.size() + 1);
        if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) || listen(listener, 1)) return 1;
        bool eof = false, child_started = false;
        std::thread server([&] {
            Socket client = accept_socket(listener);
            set_recv_timeout(client, 1500);
            Helper child;
            reply(client, "{\"QMP\":{}}\n");
            if (!line(client)) { close_socket(client); return; }
            child_started = child.start();
            reply(client, "{\"return\":{}}\n");
            if (line(client)) reply(client, "{\"return\":{}}\n");
            char c;
            // The helper remains alive: EOF proves it did not inherit the production socket.
            eof = recv_some(client, &c, 1) == 0;
            if (child_started) child.stop();
            close_socket(client);
        });
        std::string result; bool ok;
        if (persistent) {
            wsm::core::QmpSession q(path); ok = q.execute("{\"execute\":\"query-status\"}", result); q.close();
        } else ok = wsm::core::QmpUnixClient(path).execute("{\"execute\":\"query-status\"}", result);
        server.join(); close_socket(listener); std::filesystem::remove(path);
        if (!ok || !child_started || !eof) { std::cerr << "A helper retained the QMP connection\n"; return 1; }
    }
    std::cout << "Short-lived and persistent QMP connections are not retained by child processes.\n";
}
