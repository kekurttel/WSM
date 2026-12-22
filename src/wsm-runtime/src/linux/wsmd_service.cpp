// wsmd as a Linux user service: signals, systemd's readiness protocol, the end of the session, and
// starting with it.
#include "wsm/shell_integration.hpp"

#include "wsm/platform/dirs.hpp"
#include "wsm/platform/process.hpp"
#include "wsm/platform/system.hpp"

#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <thread>

namespace wsm::platform::detail {
bool on_shutdown(std::function<void()> closing);   // desktop/tray.cpp, on login1
}

namespace wsm::daemon {
bool session_ending();
namespace fs = std::filesystem;

namespace {
int g_wake = -1;
std::string g_notify_socket;
std::atomic<bool>* g_running = nullptr;
std::atomic<bool> g_shutdown_announced{false};
std::atomic<bool> g_session_target_was_active{false};

void on_stop_signal(int) {
    const int saved = errno;
    if (g_running) g_running->store(false);
    const uint64_t one = 1;
    [[maybe_unused]] const auto n = ::write(g_wake, &one, sizeof(one));
    errno = saved;
}

std::string ask(std::vector<std::string> argv) {
    wsm::platform::RunOptions o;
    o.spawn.argv = std::move(argv);
    o.timeout_ms = 2000;
    const auto r = wsm::platform::run(o);
    return r.started && !r.timed_out ? r.output : std::string();
}

// graphical-session.target, which the units of a desktop session (wsmd's too) are part of.
bool session_target_up() {
    const std::string s = ask({"systemctl", "--user", "show", "-p", "ActiveState,Job", "graphical-session.target"});
    const auto job = s.find("Job=");
    const bool changing = job != std::string::npos && job + 4 < s.size() && s[job + 4] >= '1' && s[job + 4] <= '9';
    return s.find("ActiveState=active") != std::string::npos && !changing;
}
} // namespace

// Called first in main, before there are other threads.
void stop_on_signals(std::atomic<bool>& running) {
    // Kept here and taken out of the environment: systemctl and other children would report their own
    // state there.
    g_notify_socket = wsm::platform::env("NOTIFY_SOCKET");
    ::unsetenv("NOTIFY_SOCKET");
    g_running = &running;
    g_wake = ::eventfd(0, EFD_CLOEXEC);
    struct sigaction a{};
    a.sa_handler = on_stop_signal;
    a.sa_flags = SA_RESTART;
    sigemptyset(&a.sa_mask);
    // SIGHUP: the terminal wsmd was started in is closed.
    for (int sig : {SIGTERM, SIGINT, SIGHUP}) ::sigaction(sig, &a, nullptr);
    std::thread([] {
        // Started with the session, wsmd can be there before the session's target is.
        pollfd wake{g_wake, POLLIN, 0};
        for (int tries = 0;; ++tries) {
            if (!g_session_target_was_active && tries < 10) g_session_target_was_active = session_target_up();
            if (::poll(&wake, 1, g_session_target_was_active || tries >= 10 ? -1 : 15000) > 0) break;
        }
        // The main thread stops when its request is done, which can be a dialog nobody answers any
        // more. macOS needs longer when the session ends (close_macos_for_session_end).
        wsm::platform::sleep_ms(session_ending() ? 60000 : 8000);
        std::cerr << "[wsmd] Still busy; ending anyway" << std::endl;
        ::_exit(0);
    }).detach();
}

// systemd's sd_notify: one datagram to $NOTIFY_SOCKET. Nothing to do when systemd doesn't ask.
void notify_service(const std::string& state) {
    const std::string& path = g_notify_socket;
    sockaddr_un a{};
    if (path.empty() || (path[0] != '/' && path[0] != '@') || path.size() >= sizeof(a.sun_path)) return;
    a.sun_family = AF_UNIX;
    std::memcpy(a.sun_path, path.data(), path.size());
    if (path[0] == '@') a.sun_path[0] = 0;   // the abstract namespace
    const int s = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return;
    const auto length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size());
    ::sendto(s, state.data(), state.size(), MSG_NOSIGNAL, reinterpret_cast<const sockaddr*>(&a), length);
    ::close(s);
}

// SIGTERM comes for a hot-swap, `systemctl --user stop`, a logout and a shutdown alike; only the
// last two take QEMU along.
bool session_ending() {
    if (g_shutdown_announced) return true;
    if (ask({"systemctl", "is-system-running"}).rfind("stopping", 0) == 0) return true;
    if (ask({"systemctl", "--user", "is-system-running"}).rfind("stopping", 0) == 0) return true;
    return g_session_target_was_active && !session_target_up();
}

bool on_shutdown(std::function<void()> closing) {
    return wsm::platform::detail::on_shutdown([closing = std::move(closing)] {
        g_shutdown_announced = true;
        closing();
    });
}

// Settings > Start WSM with this PC: an XDG autostart entry, which every desktop reads (Hyprland and
// other plain compositors through uwsm or systemd's xdg-desktop-autostart.target).
bool start_with_session(bool enabled) {
    const fs::path file = wsm::platform::config_dir().parent_path() / "autostart" / "wsm.desktop";
    const std::string launcher = (wsm::platform::executable_path().parent_path() / "wsmlaunch").string();
    const std::string exec = "Exec=" + wsm::runtime::desktop_exec_argument(launcher) + " --background\n";
    const std::string existing = wsm::platform::read_text(file.string());
    std::error_code ec;
    if (!enabled) {
        // Another WSM folder's entry isn't this one's to take away.
        return existing.find("\n" + exec) == std::string::npos || fs::remove(file, ec) || !ec;
    }
    const std::string text = "[Desktop Entry]\nType=Application\nName=WSM\nComment=Mac apps on Linux\n" + exec +
                             "Icon=wsm\nTerminal=false\nX-GNOME-Autostart-enabled=true\n";
    if (existing == text) return true;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
    return static_cast<bool>(out.flush());
}

// Another of WSM's programs, which lie beside wsmd. It outlives wsmd.
void open_beside(const char* program, std::vector<std::string> args) {
    wsm::platform::SpawnOptions o;
    const auto file = wsm::platform::executable_path().parent_path() / program;
    o.argv = {file.string()};
    o.argv.insert(o.argv.end(), args.begin(), args.end());
    o.cwd = file.parent_path().string();
    o.owned = false;
    o.die_with_parent = false;
    o.new_session = true;
    std::string error;
    if (!wsm::platform::Process::spawn(o, &error)) std::cerr << "[wsmd] Couldn't start " << program << ": " << error << std::endl;
}

} // namespace wsm::daemon
