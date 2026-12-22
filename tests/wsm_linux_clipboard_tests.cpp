// The desktop clipboard on Linux, in a private headless compositor (and an X server inside it), so
// that the clipboard of the session running the tests is never touched. Skipped (77) without sway.
// The program starts itself again as another program with a clipboard ("--hold <file>", "--watch").
#include "wsm/platform/clipboard.hpp"
#include "wsm/platform/system.hpp"
#include "wsm/services.hpp"

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using wsm::platform::Clipboard;
using wsm::platform::ClipboardData;
using wsm::platform::sleep_ms;
using wsm::platform::tick_ms;

namespace {
int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!ok) ++failures;
}

const std::string kText = "text/plain;charset=utf-8";
fs::path dir;

pid_t launch(const std::vector<std::string>& argv, int keep = -1) {
    std::vector<char*> a;
    for (const auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
    a.push_back(nullptr);
    const std::string log = (dir / "programs.log").string();
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() != parent) ::_exit(1);
        if (keep >= 0) ::fcntl(keep, F_SETFD, 0);
        const int fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        ::dup2(fd, 1);
        ::dup2(fd, 2);
        ::execvp(a[0], a.data());
        ::_exit(127);
    }
    return pid;
}
void end(pid_t& pid) {
    if (pid <= 0) return;
    ::kill(pid, SIGCONT);
    ::kill(pid, SIGKILL);
    ::waitpid(pid, nullptr, 0);
    pid = -1;
}
bool wait_for(const std::function<bool()>& ok, int ms = 8000) {
    for (const uint64_t end = tick_ms() + static_cast<uint64_t>(ms); tick_ms() < end; sleep_ms(20))
        if (ok()) return true;
    return ok();
}

// A clipboard that notes what it was told.
struct Peer {
    std::mutex mu;
    std::vector<ClipboardData> seen;
    Clipboard clip;
    bool start(std::string* err = nullptr) {
        return clip.start([this](const ClipboardData& d) { std::lock_guard<std::mutex> lk(mu); seen.push_back(d); }, err);
    }
    size_t count() { std::lock_guard<std::mutex> lk(mu); return seen.size(); }
    ClipboardData last() { std::lock_guard<std::mutex> lk(mu); return seen.empty() ? ClipboardData{} : seen.back(); }
    bool got(const std::string& text, int ms = 8000) {
        return wait_for([&] { const auto d = last(); const auto it = d.find(kText); return it != d.end() && it->second == text; }, ms);
    }
};

std::string noise(size_t n) {
    std::string s(n, '\0');
    uint32_t x = 1;
    for (auto& c : s) { x = x * 1664525u + 1013904223u; c = static_cast<char>(x >> 24); }
    return s;
}

pid_t start_sway() {
    std::ofstream(dir / "sway.conf") << "xwayland disable\n";
    ::unsetenv("WAYLAND_DISPLAY");
    const pid_t pid = launch({"sway", "--unsupported-gpu", "-c", (dir / "sway.conf").string()});
    if (!wait_for([] { return fs::exists(dir / "wayland-1"); }, 15000)) return -1;
    ::setenv("WAYLAND_DISPLAY", "wayland-1", 1);
    sleep_ms(300);
    return pid;
}

void scenarios(const std::string& self, const std::string& kind) {
    const std::string expected = kind == "x11" ? "x11" : "wayland";
    ::setenv("WSM_CLIPBOARD", kind.c_str(), 1);
    std::printf("---- %s\n", kind.c_str());
    std::string err;
    Peer other;
    check(other.start(&err), "another program's clipboard starts " + err);
    other.clip.set({{kText, "before WSM"}});
    sleep_ms(300);
    Peer wsm;
    check(wsm.start(&err) && wsm.clip.backend() == expected, "WSM's clipboard starts, backend " + wsm.clip.backend() + " " + err);
    check(wsm.clip.get()[kText] == "before WSM" && wsm.count() == 0, "what was copied before is there but isn't a change");

    other.clip.set({{kText, "h\u00e9llo \u4e16\u754c"}});
    check(wsm.got("h\u00e9llo \u4e16\u754c") && wsm.count() == 1, "a copy reaches WSM once");
    const size_t before = wsm.count();
    wsm.clip.set({{kText, "from the Mac"}});
    check(wsm.clip.get()[kText] == "from the Mac", "get() has it at once");
    check(other.got("from the Mac"), "WSM's copy reaches other programs");
    sleep_ms(300);
    check(wsm.count() == before, "WSM's own copy doesn't come back");

    ClipboardData all = {{kText, "text"}, {"text/html", "<b>text</b>"}, {"text/rtf", "{\\rtf1 text}"}, {"image/png", noise(3u << 20)},
                         {"text/uri-list", "file:///tmp/a%20b\r\nfile:///tmp/c\r\n"}};
    wsm.clip.set(all);
    check(other.got("text"), "several formats at once");
    all["x-special/gnome-copied-files"] = "copy\nfile:///tmp/a%20b\nfile:///tmp/c";
    check(other.last() == all, "each arrives as it was, and files also in GNOME's form");
    const std::string big = std::string(20u << 20, 'x') + "end";
    other.clip.set({{kText, big}});
    check(wsm.got(big, 20000), "20 MB of text into WSM");
    wsm.clip.set({{kText, big + "!"}});
    check(other.got(big + "!", 20000), "20 MB of text out of WSM");

    size_t n = wsm.count();
    other.clip.set({{kText, "hunter2"}, {"x-kde-passwordManagerHint", "secret"}});
    sleep_ms(700);
    check(wsm.count() == n && wsm.clip.get().empty(), "a password manager's copy is left alone");
    other.clip.set({{kText, "small"}, {"image/png", std::string(70u << 20, 'p')}});
    check(wsm.got("small", 25000) && !wsm.last().count("image/png"), "a picture over the limit is dropped, its text kept");

    // A program that hangs while it has the selection.
    std::ofstream(dir / "hold.txt") << "held";
    pid_t holder = launch({self, "--hold", (dir / "hold.txt").string()});
    check(wsm.got("held"), "a second program's copy");
    n = wsm.count();
    ::kill(holder, SIGSTOP);
    Peer late;   // reads the selection when it starts, from the stopped program
    const uint64_t t0 = tick_ms();
    check(late.start(), "a clipboard starts while the owner hangs");
    check(late.clip.get().empty() && tick_ms() - t0 < 12000, "a program that never answers is given up");
    check(late.clip.set({{kText, "still alive"}}) && wsm.got("still alive"), "and the clipboard works on");
    end(holder);

    // A program that stops reading WSM's data, then dies.
    wsm.clip.set({{kText, big + "?"}});
    pid_t reader = launch({self, "--watch"});
    sleep_ms(250);
    ::kill(reader, SIGSTOP);
    check(other.got(big + "?", 20000), "a reader that stopped doesn't hold up the next one");
    wsm.clip.set({{kText, "after"}});
    check(other.got("after"), "nor WSM's next copy");
    end(reader);
    wsm.clip.set({{kText, "after that"}});
    check(other.got("after that"), "a reader that died does no harm");

    late.clip.stop();
    wsm.clip.stop();
    check(wsm.clip.backend().empty() && !wsm.clip.set({{kText, "x"}}), "a stopped clipboard takes nothing");
    check(wsm.start() && wsm.clip.backend() == expected, "and can start again");

    // The bridge the runtime uses.
    std::mutex mu;
    std::vector<std::string> texts;
    wsm::services::ClipboardBridge bridge;
    check(bridge.start([&](const std::string& t) { std::lock_guard<std::mutex> lk(mu); texts.push_back(t); }), "ClipboardBridge starts");
    auto heard = [&](const std::string& t) { std::lock_guard<std::mutex> lk(mu); return static_cast<size_t>(std::count(texts.begin(), texts.end(), t)); };
    other.clip.set({{kText, "to the bridge"}});
    check(wait_for([&] { return heard("to the bridge") == 1; }) && bridge.get_host_text() == "to the bridge", "it hears a copy");
    check(bridge.set_host_text("mac text") && other.got("mac text"), "it copies the Mac's text");
    other.clip.set({{kText, "mac text"}});   // as a clipboard manager does that takes copies over
    sleep_ms(500);
    check(heard("mac text") == 0, "the Mac's text taken over by a clipboard manager isn't sent back");
    other.clip.set({{kText, "next"}});
    other.got("next", 100);
    check(wait_for([&] { return heard("next") == 1; }), "the next copy is");
    bridge.stop();
}

int child(int argc, char** argv) {
    Clipboard c;
    if (!c.start([](const ClipboardData&) {})) return 1;
    if (std::string(argv[1]) == "--hold" && argc > 2) {
        std::ifstream f(argv[2]);
        c.set({{kText, std::string(std::istreambuf_iterator<char>(f), {})}});
    }
    for (;;) ::pause();
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1) return child(argc, argv);
    const std::string self = fs::read_symlink("/proc/self/exe").string();
    dir = fs::temp_directory_path() / ("wsm-clip-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    fs::permissions(dir, fs::perms::owner_all);
    // Nothing below may find the user's own compositor or X server.
    ::setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    for (const char* v : {"WAYLAND_DISPLAY", "WAYLAND_SOCKET", "DISPLAY", "SWAYSOCK", "XAUTHORITY", "WAYLAND_DEBUG"}) ::unsetenv(v);
    ::setenv("WLR_BACKENDS", "headless", 1);
    ::setenv("WLR_RENDERER", "pixman", 1);
    ::setenv("WLR_LIBINPUT_NO_DEVICES", "1", 1);

    Peer none;
    std::string err;
    check(!none.start(&err) && !err.empty() && none.clip.get().empty() && none.clip.backend().empty(), "no display server: start() fails with a reason: " + err);

    pid_t sway = start_sway();
    if (sway < 0) {
        std::printf("skipped: no headless sway here\n");
        std::error_code ec;
        fs::remove_all(dir, ec);
        return failures ? 1 : 77;
    }
    scenarios(self, "ext");
    scenarios(self, "wlr");

    int p[2];
    char number[16] = {};
    pid_t x = -1;
    if (::pipe2(p, O_CLOEXEC) == 0) {
        x = launch({"Xwayland", "-displayfd", std::to_string(p[1]), "-noreset", "-nolisten", "tcp"}, p[1]);
        ::close(p[1]);
        if (::read(p[0], number, sizeof(number) - 1) <= 0) number[0] = 0;
        ::close(p[0]);
    }
    if (number[0]) {
        ::setenv("DISPLAY", (":" + std::to_string(std::atoi(number))).c_str(), 1);
        scenarios(self, "x11");
    } else std::printf("skipped: the X11 part, no Xwayland here\n");
    end(x);
    ::unsetenv("DISPLAY");

    {   // The compositor goes away and comes back.
        ::unsetenv("WSM_CLIPBOARD");
        Peer wsm;
        check(wsm.start() && wsm.clip.backend() == "wayland", "Wayland is chosen by itself");
        end(sway);
        check(wait_for([&] { return wsm.clip.backend().empty(); }), "a compositor that ended is noticed");
        fs::remove(dir / "wayland-1");
        sway = start_sway();
        check(sway > 0 && wait_for([&] { return wsm.clip.backend() == "wayland"; }), "WSM connects to the next one");
        Peer other;
        other.start();
        other.clip.set({{kText, "again"}});
        check(wsm.got("again"), "and hears its copies");
    }
    end(sway);
    std::error_code ec;
    fs::remove_all(dir, ec);
    std::printf(failures ? "%d failed\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
