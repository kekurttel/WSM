#pragma once
// A desktop of the test's own: a headless weston (and an X server inside it) in a private runtime
// folder. Nothing touches the session of whoever runs the tests.
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

struct NestedDesktop {
    std::string dir;
    pid_t weston = -1, x11 = -1;

    static void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
    static bool until(const std::function<bool()>& done, int ms = 5000) {
        for (int i = 0; i < ms / 10; ++i) { if (done()) return true; sleep_ms(10); }
        return done();
    }
    // Quiet: the servers' own logs go to a file beside the socket.
    pid_t spawn(std::vector<std::string> args, int keep_fd = -1) const {
        const pid_t pid = fork();
        if (pid) return pid;
        const int log = open((dir + "/log").c_str(), O_CREAT | O_APPEND | O_WRONLY, 0600);
        dup2(log, 1);
        dup2(log, 2);
        if (keep_fd >= 0) fcntl(keep_fd, F_SETFD, 0);
        if (chdir(dir.c_str()) != 0) _exit(127);
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    static void end(pid_t& pid) {
        if (pid > 0) { kill(pid, SIGKILL); waitpid(pid, nullptr, 0); }
        pid = -1;
    }

    // False where weston is not installed or does not start: the test is skipped then.
    bool start() {
        char name[] = "/tmp/wsm-desktop-XXXXXX";
        if (!mkdtemp(name)) return false;
        dir = name;
        for (const char* v : {"WAYLAND_DISPLAY", "WAYLAND_SOCKET", "WAYLAND_DEBUG", "DISPLAY", "WSM_DISPLAY_BACKEND", "DBUS_SESSION_BUS_ADDRESS"}) unsetenv(v);
        setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        setenv("XDG_PICTURES_DIR", dir.c_str(), 1);
        weston = spawn({"weston", "--backend=headless", "--renderer=pixman", "--width=1280", "--height=800",
                        "--socket=wsm-test", "--idle-time=0", "--no-config", "--debug"});
        if (!until([&] { return access((dir + "/wsm-test").c_str(), F_OK) == 0 || waitpid(weston, nullptr, WNOHANG) == weston; }) ||
            access((dir + "/wsm-test").c_str(), F_OK) != 0) return false;
        setenv("WAYLAND_DISPLAY", "wsm-test", 1);
        return true;
    }
    // XWayland as a plain X server without a window manager, on a display number of its choice.
    bool start_x11() {
        int ends[2];
        if (pipe2(ends, O_CLOEXEC) != 0) return false;
        x11 = spawn({"Xwayland", "-displayfd", std::to_string(ends[1]), "-geometry", "1280x800", "-nolisten", "tcp"}, ends[1]);
        close(ends[1]);
        char number[16]{};
        pollfd p{ends[0], POLLIN, 0};
        const bool ok = poll(&p, 1, 10000) == 1 && read(ends[0], number, sizeof(number) - 1) > 0;
        close(ends[0]);
        if (!ok) return false;
        std::string display = ":" + std::string(number);
        while (display.back() == '\n') display.pop_back();
        setenv("DISPLAY", display.c_str(), 1);
        setenv("WSM_DISPLAY_BACKEND", "x11", 1);
        return true;
    }
    ~NestedDesktop() {
        if (x11 > 0) { kill(x11, SIGTERM); waitpid(x11, nullptr, 0); }   // it removes its lock file
        end(weston);
        std::error_code ec;
        if (!dir.empty()) std::filesystem::remove_all(dir, ec);
    }
};
