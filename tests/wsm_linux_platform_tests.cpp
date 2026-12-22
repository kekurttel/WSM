// The Linux platform layer: child processes, host facts, folders and sockets.
// The program starts itself again as its own child ("--child <what>").
#include "wsm/platform/dirs.hpp"
#include "wsm/platform/path.hpp"
#include "wsm/platform/process.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <thread>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace wsm::platform;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::cerr << "Failed at line " << __LINE__ << ": " #x "\n"; ++failures; } } while (0)

static std::string self;

static RunResult run_child(std::vector<std::string> args, int64_t timeout_ms = 20000, const std::string& input = {}) {
    RunOptions o;
    o.spawn.argv = {self, "--child"};
    o.spawn.argv.insert(o.spawn.argv.end(), args.begin(), args.end());
    o.timeout_ms = timeout_ms;
    o.input = input;
    return run(o);
}

static bool wait_for(const std::function<bool()>& f, int ms = 5000) {
    for (int i = 0; i < ms / 20; ++i) { if (f()) return true; sleep_ms(20); }
    return f();
}

static std::set<int> open_fds() {
    std::set<int> fds;
    DIR* d = ::opendir("/proc/self/fd");
    while (const dirent* e = ::readdir(d))
        if (const int n = std::atoi(e->d_name); e->d_name[0] != '.' && n != ::dirfd(d)) fds.insert(n);
    ::closedir(d);
    return fds;
}

static int children_in_state(char wanted) {
    int n = 0;
    for (const auto& e : fs::directory_iterator("/proc")) {
        const std::string stat = read_text(e.path().string() + "/stat");
        const auto paren = stat.rfind(')');
        if (paren == std::string::npos || paren + 4 > stat.size()) continue;
        if (stat[paren + 2] == wanted && std::atoi(stat.c_str() + paren + 4) == ::getpid()) ++n;
    }
    return n;
}

static int child(const std::vector<std::string>& a) {
    const std::string what = a.empty() ? "" : a[0];
    if (what == "args") {
        for (size_t i = 1; i < a.size(); ++i) { std::cout << a[i]; std::cout.put('\0'); }
        return 0;
    }
    if (what == "fds") {
        for (int fd : open_fds()) std::cout << fd << " ";
        return 0;
    }
    if (what == "signals") {   // dispositions and mask as the program gets them
        struct sigaction s {};
        ::sigaction(SIGPIPE, nullptr, &s);
        sigset_t m;
        ::sigprocmask(SIG_SETMASK, nullptr, &m);
        std::cout << (s.sa_handler == SIG_DFL) << sigismember(&m, SIGTERM) << sigismember(&m, SIGPIPE);
        return 0;
    }
    if (what == "echo") {      // answers while it still reads
        char buf[65536];
        for (ssize_t n; (n = ::read(0, buf, sizeof(buf))) > 0;)
            for (ssize_t at = 0; at < n;) { const ssize_t w = ::write(1, buf + at, static_cast<size_t>(n - at)); if (w <= 0) return 1; at += w; }
        return 0;
    }
    if (what == "stop-owned") {
        SpawnOptions o;
        o.argv = {"sleep", "60"};
        Process owned = Process::spawn(o);
        o.owned = false;
        Process free = Process::spawn(o);
        stop_owned_processes();
        const auto code = owned.wait(5000);
        bool ok = code && *code == 128 + SIGKILL && free.running();
        std::string error;
        o.owned = true;
        ok = ok && !Process::spawn(o, &error) && !error.empty();   // refused from now on
        o.owned = false;
        o.argv = {"true"};
        Process late = Process::spawn(o);
        ok = ok && late && late.wait(5000) == 0;
        free.kill();
        free.wait(5000);
        return ok ? 0 : 1;
    }
    if (what == "die") {       // leaves two children behind and is then killed itself
        SpawnOptions o;
        o.argv = {"sleep", "60"};
        Process a1 = Process::spawn(o);
        o.die_with_parent = false;
        o.new_session = true;
        Process b1 = Process::spawn(o);
        std::cout << a1.pid() << " " << b1.pid() << std::endl;
        ::kill(::getpid(), SIGKILL);
    }
    if (what == "closed-std") {   // a daemon without standard streams
        ::close(0); ::close(1); ::close(2);
        std::string error;
        SpawnOptions bad;
        bad.argv = {"/nonexistent/program"};
        bad.out = Stdio::Pipe;
        if (Process::spawn(bad, &error) || error.find("/nonexistent/program") == std::string::npos) return 1;
        const RunResult r = run_line("sh -c \"echo out; echo err >&2\"", 5000);
        return r.code == 0 && r.output == "out\nerr\n" ? 0 : 2;
    }
    return 99;
}

// ------------------------------------------------------------------ command lines

static void test_command_lines() {
    using V = std::vector<std::string>;
    // Microsoft's own table ("Parsing C command-line arguments").
    CHECK((split_command_line(R"("a b c" d e)") == V{"a b c", "d", "e"}));
    CHECK((split_command_line(R"("ab\"c" "\\" d)") == V{"ab\"c", "\\", "d"}));
    CHECK((split_command_line(R"(a\\\b d"e f"g h)") == V{"a\\\\\\b", "de fg", "h"}));
    CHECK((split_command_line(R"(a\\\"b c d)") == V{"a\\\"b", "c", "d"}));
    CHECK((split_command_line(R"(a\\\\"b c" d e)") == V{"a\\\\b c", "d", "e"}));
    CHECK((split_command_line(R"(a"b"" c d)") == V{"ab\" c d"}));
    CHECK(split_command_line("").empty());
    CHECK(split_command_line(" \t ").empty());
    CHECK((split_command_line(R"("")") == V{""}));
    CHECK((split_command_line(R"(a "" b)") == V{"a", "", "b"}));
    CHECK((split_command_line(R"("" )") == V{""}));
    CHECK((split_command_line("\"/opt/w s m/ssh\" -o UserKnownHostsFile=/dev/null \"echo \\\"$HOME\\\"\"") ==
           V{"/opt/w s m/ssh", "-o", "UserKnownHostsFile=/dev/null", "echo \"$HOME\""}));
    CHECK((split_command_line("a\nb") == V{"a\nb"}));

    CHECK(quote_argument("") == "\"\"");
    CHECK(quote_argument("plain") == "plain");
    std::mt19937 rng(7);
    const std::string alphabet = "ab \t\"\\\\\\\"'$`%\n*\xC3\xA9";
    for (int round = 0; round < 20000; ++round) {
        V args;
        std::string line;
        const int count = 1 + static_cast<int>(rng() % 4);
        for (int i = 0; i < count; ++i) {
            std::string arg;
            for (size_t n = rng() % 9; n; --n) arg += alphabet[rng() % alphabet.size()];
            args.push_back(arg);
            line += (i ? " " : "") + quote_argument(arg);
        }
        if (split_command_line(line) != args) { CHECK(!"quote_argument round trip"); std::cerr << line << "\n"; break; }
    }
    // And through a real program.
    const V odd = {"args", "", "a b", "\"", "\\", "\\\\\"", "*", "$HOME", "`id`", "%s", "\xE4\xBD\xA0\xE5\xA5\xBD", "two\nlines"};
    std::string line = quote_argument(self) + " --child", want;
    for (const auto& a : odd) line += " " + quote_argument(a);
    for (size_t i = 1; i < odd.size(); ++i) want += odd[i] + std::string(1, '\0');
    const RunResult r = run_line(line, 10000);
    CHECK(r.started && r.code == 0 && r.output == want);
}

// ------------------------------------------------------------------ spawning

static void test_spawn(const fs::path& tmp) {
    std::string error;
    SpawnOptions o;
    CHECK(!Process::spawn(o, &error) && !error.empty());
    o.argv = {"wsm-no-such-program"};
    error.clear();
    CHECK(!Process::spawn(o, &error));
    CHECK(error == "wsm-no-such-program: No such file or directory");
    const fs::path plain = tmp / "not-executable";
    { std::ofstream(plain) << "x"; }
    o.argv = {plain.string()};
    CHECK(!Process::spawn(o, &error) && error.find("Permission denied") != std::string::npos);
    const RunResult none = run_line("wsm-no-such-program --x", 1000);
    CHECK(!none.started && none.code == -1 && !none.output.empty());

    // Its folder, and which of the two is missing.
    o.argv = {"pwd"};
    RunOptions in;
    in.spawn.argv = {"pwd", "-P"};
    in.spawn.cwd = tmp.string();
    CHECK(run(in).output == fs::canonical(tmp).string() + "\n");
    o.cwd = (tmp / "missing").string();
    CHECK(!Process::spawn(o, &error) && error.find("missing: No such file") != std::string::npos);
    CHECK(run_line("pwd -P", 5000, {}, tmp.string()).output == fs::canonical(tmp).string() + "\n");

    // Environment: on top of this process's, a replaced variable once, the last one wins.
    ::setenv("WSM_TEST_A", "old", 1);
    ::setenv("WSM_TEST_B", "kept", 1);
    RunOptions e;
    e.spawn.argv = {"sh", "-c", "echo $WSM_TEST_A $WSM_TEST_B; env | grep -c ^WSM_TEST_A="};
    e.spawn.env = {{"WSM_TEST_A", "first"}, {"WSM_TEST_A", "new"}};
    CHECK(run(e).output == "new kept\n1\n");
    CHECK(env("WSM_TEST_A") == "old");

    // PATH from the given environment finds the program.
    fs::create_directories(tmp / "bin");
    { std::ofstream(tmp / "bin" / "wsm-own-tool") << "#!/bin/sh\necho own\n"; }
    fs::permissions(tmp / "bin" / "wsm-own-tool", fs::perms::owner_all);
    RunOptions p;
    p.spawn.argv = {"wsm-own-tool"};
    p.spawn.env = {{"PATH", (tmp / "bin").string() + ":/usr/bin:/bin"}};
    CHECK(run(p).output == "own\n");

    // Exit codes, and a signal's.
    CHECK(run_line("sh -c \"exit 7\"", 5000).code == 7);
    CHECK(run_line("sh -c \"kill -TERM $$\"", 5000).code == 128 + SIGTERM);

    // Streams: apart, together, to a file.
    SpawnOptions two;
    two.argv = {"sh", "-c", "echo out; echo err >&2"};
    two.out = two.err = Stdio::Pipe;
    Process t = Process::spawn(two);
    char buf[64];
    long n = t.read(buf, sizeof(buf), 5000);
    CHECK(std::string(buf, static_cast<size_t>(std::max(n, 0L))) == "out\n");
    n = t.read_err(buf, sizeof(buf), 5000);
    CHECK(std::string(buf, static_cast<size_t>(std::max(n, 0L))) == "err\n");
    CHECK(t.read(buf, sizeof(buf), 5000) == 0);
    CHECK(t.wait(5000) == 0 && t.wait(0) == 0);
    SpawnOptions file;
    file.argv = {"sh", "-c", "echo one; echo two >&2"};
    file.out_file = (tmp / "log").string();
    file.merge_err = true;
    CHECK(Process::spawn(file).wait(5000) == 0);
    file.append_out_file = true;
    CHECK(Process::spawn(file).wait(5000) == 0);
    CHECK(read_text((tmp / "log").string()) == "one\ntwo\none\ntwo\n");
    file.out_file = (tmp / "no" / "such" / "log").string();
    CHECK(!Process::spawn(file, &error) && error.find("log: No such file") != std::string::npos);

    // Reading with a limit, from a silent program.
    SpawnOptions quiet;
    quiet.argv = {"sleep", "60"};
    quiet.out = Stdio::Pipe;
    Process q = Process::spawn(quiet);
    CHECK(q.read(buf, sizeof(buf), 50) == -1);
    CHECK(q.running() && !q.wait(50));
    q.terminate();
    CHECK(q.wait(5000) == 128 + SIGTERM);
    CHECK(!q.running());
    q.kill();                    // of an ended one: nothing
    Process empty;
    CHECK(!empty && !empty.running() && empty.pid() == 0 && empty.wait(0) == -1 && !empty.write("x", 1) && empty.read(buf, 1, 0) == 0);

    CHECK(run_child({"closed-std"}).code == 0);
    // This program blocks and ignores signals; its children start clean.
    std::signal(SIGPIPE, SIG_IGN);
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    CHECK(run_child({"signals"}).output == "100");
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    std::signal(SIGPIPE, SIG_DFL);
}

static void test_descriptors(const fs::path& tmp) {
    // Opened without O_CLOEXEC, as a library may; and high up.
    const int leaky = ::open((tmp / "leaky").c_str(), O_RDWR | O_CREAT, 0600);
    const int high = ::fcntl(leaky, F_DUPFD, 200);
    const Socket listener = listen_loopback(0);
    CHECK(run_child({"fds"}).output == "0 1 2 ");
    CHECK(run_child({"fds"}, 5000, "input").output == "0 1 2 ");
    ::close(leaky);
    ::close(high);
    close_socket(listener);

    // Nor does this process keep any.
    const auto before = open_fds();
    for (int i = 0; i < 20; ++i) {
        run_line("true", 5000);
        run_line("wsm-no-such-program", 5000);
        SpawnOptions o;
        o.argv = {"cat"};
        o.in = o.out = o.err = Stdio::Pipe;
        Process p = Process::spawn(o);
        p.close_stdin();
        p.wait(5000);
    }
    CHECK(open_fds() == before);
}

static void test_pipes() {
    // Far more than a pipe holds, both ways at once.
    std::string big(16u << 20, 'x');
    for (size_t i = 0; i < big.size(); i += 977) big[i] = static_cast<char>('a' + i % 26);
    const RunResult echo = run_child({"echo"}, 60000, big);
    CHECK(echo.code == 0 && echo.output == big);

    // The program ends without reading its input: no SIGPIPE, no hang.
    const uint64_t t0 = tick_ms();
    CHECK(run_line("true", 20000, big).code == 0);
    // It stays a while, with its stdin closed.
    CHECK(run_line("sh -c \"exec <&-; sleep 0.3; echo done\"", 20000, big).output == "done\n");
    // It ends, but a process it left behind keeps the unread input open.
    const RunResult held = run_line("sh -c \"sleep 30 >/dev/null 2>&1 <&0 & exit 3\"", 20000, big);
    CHECK(held.code == 3 && !held.timed_out);
    CHECK(tick_ms() - t0 < 10000);

    SpawnOptions o;
    o.argv = {"true"};
    o.in = Stdio::Pipe;
    Process p = Process::spawn(o);
    p.wait(5000);
    CHECK(!p.write("x", 1));
    sigset_t pending;
    sigpending(&pending);
    CHECK(sigismember(&pending, SIGPIPE) == 0);

    // A grandchild keeps the output open: the answer comes when the program itself ends.
    uint64_t t = tick_ms();
    RunResult r = run_line("sh -c \"echo started; sleep 30 & exit 0\"", 20000);
    CHECK(r.code == 0 && r.output == "started\n" && tick_ms() - t < 3000);
    // And one that never stops writing.
    t = tick_ms();
    r = run_line("sh -c \"timeout 20 yes & exit 4\"", 20000);
    CHECK(r.code == 4 && !r.timed_out && tick_ms() - t < 5000);

    // Closes its output and goes on.
    t = tick_ms();
    r = run_line("sh -c \"echo a; exec >&- 2>&-; sleep 0.4; exit 5\"", 20000);
    CHECK(r.code == 5 && r.output == "a\n" && tick_ms() - t >= 350);

    RunOptions limited;
    limited.spawn.argv = {self, "--child", "echo"};
    limited.input = std::string(300000, 'z');
    limited.max_output = 1000;
    size_t seen = 0;
    limited.on_output = [&](const char*, size_t k) { seen += k; };
    const RunResult l = run(limited);
    CHECK(l.output == std::string(1000, 'z') && seen == 300000);
}

static void test_ends(const fs::path& tmp) {
    // A timeout ends the grandchildren as well.
    const fs::path pidfile = tmp / "grandchild";
    uint64_t t = tick_ms();
    RunResult r = run_line("sh -c \"sleep 60 & echo $! > '" + pidfile.string() + "'; echo partial; wait\"", 400);
    CHECK(r.started && r.timed_out && r.output == "partial\n" && r.code == 128 + SIGKILL && tick_ms() - t < 3000);
    const auto grandchild = static_cast<uint32_t>(std::strtoul(read_text(pidfile.string()).c_str(), nullptr, 10));
    CHECK(grandchild != 0);
    CHECK(wait_for([&] { return !process_alive(grandchild); }));
    // With input it doesn't read, and one that ignores SIGTERM.
    r = run_line("sh -c \"trap '' TERM; while :; do sleep 1; done\"", 300, std::string(1 << 20, 'q'));
    CHECK(r.timed_out && r.code == 128 + SIGKILL);
    // Talking all the time.
    CHECK(run_line("yes", 300).timed_out);

    std::atomic<bool> stop{false};
    RunOptions c;
    c.spawn.argv = {"sleep", "60"};
    c.cancelled = [&] { return stop.load(); };
    std::thread later([&] { sleep_ms(200); stop = true; });
    t = tick_ms();
    CHECK(run(c).timed_out && tick_ms() - t < 3000);
    later.join();

    // PR_SET_PDEATHSIG belongs to the thread that forked: a child outlives the thread that asked.
    Process from_thread;
    std::thread([&] { SpawnOptions o; o.argv = {"sleep", "60"}; from_thread = Process::spawn(o); }).join();
    sleep_ms(400);
    CHECK(from_thread.running());
    from_thread.kill();
    CHECK(from_thread.wait(5000) == 128 + SIGKILL);

    // This process killed: a child that dies with it does, the other one goes on in its own session.
    r = run_child({"die"});
    CHECK(r.code == 128 + SIGKILL);
    unsigned dies = 0, stays = 0;
    CHECK(std::sscanf(r.output.c_str(), "%u %u", &dies, &stays) == 2);
    CHECK(wait_for([&] { return !process_alive(dies); }));
    CHECK(process_alive(stays));
    CHECK(stays && ::getsid(static_cast<pid_t>(stays)) == static_cast<pid_t>(stays));
    if (stays) ::kill(static_cast<pid_t>(stays), SIGKILL);

    CHECK(run_child({"stop-owned"}).code == 0);
}

static void test_many() {
    std::atomic<int> good{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&, t] {
            for (int i = 0; i < 25; ++i) {
                const std::string text = std::to_string(t) + "-" + std::to_string(i);
                const RunResult r = run_line("sh -c \"cat; exit " + std::to_string(i) + "\"", 20000, text);
                if (r.code == i && r.output == text) ++good;
            }
        });
    for (auto& t : threads) t.join();
    CHECK(good == 200);
    // Nobody waits for these: they are reaped all the same.
    for (int i = 0; i < 10; ++i) { SpawnOptions o; o.argv = {"true"}; Process::spawn(o); }
    CHECK(wait_for([] { return children_in_state('Z') == 0; }));
}

static void test_other_processes() {
    SpawnOptions o;
    o.argv = {"sleep", "60"};
    Process p = Process::spawn(o);
    const auto pid = static_cast<uint32_t>(p.pid());
    CHECK(process_alive(pid));
    CHECK(process_alive(process_id()) && !process_alive(0));
    const std::string exe = process_executable(pid);
    CHECK(!exe.empty() && exe[0] == '/');
    const auto same = processes_named(process_name(pid));
    CHECK(std::find(same.begin(), same.end(), pid) != same.end());
    CHECK(process_memory(process_id()).resident_bytes > 0 && process_memory(process_id()).private_bytes > 0);
    ::kill(static_cast<pid_t>(pid), SIGKILL);
    CHECK(wait_for([&] { return !process_alive(pid); }));   // a zombie isn't alive
    CHECK(p.wait(1000) == 128 + SIGKILL);
    CHECK(process_executable(pid).empty() && process_name(pid).empty());
}

// ------------------------------------------------------------------ facts, folders, sockets

static void test_facts() {
    CHECK(memory().total_bytes >= memory().available_bytes && memory().available_bytes > 0);
    CHECK(logical_cpus() >= 1);
    CHECK(os_name().find("(Linux ") != std::string::npos && !cpu_name().empty());
    CHECK(disk_free_bytes("/") > 0);
    CHECK(disk_free_bytes("/no/such/folder") == disk_free_bytes("/") || disk_free_bytes("/no/such/folder") > 0);
    CHECK(disk_free_bytes("no-such-relative-folder") > 0);
    CHECK(read_text("/no/such/file").empty() && read_text("/").empty() && !read_text("/proc/self/stat").empty());
    CHECK(np("\\runtime\\config") == "/runtime/config");
    const uint64_t t = tick_ms();
    sleep_ms(20);
    CHECK(tick_ms() - t >= 19);
}

static void test_dirs(const fs::path& tmp) {
    const fs::path home = tmp / "home";
    fs::create_directories(home / ".config");
    ::setenv("HOME", home.c_str(), 1);
    for (const char* v : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR"}) ::unsetenv(v);
    CHECK(config_dir() == home / ".config/wsm" && data_dir() == home / ".local/share/wsm" && cache_dir() == home / ".cache/wsm");
    CHECK(data_home() == home / ".local/share");
    ::setenv("XDG_DATA_HOME", "relative/data", 1);          // the specification: ignored
    CHECK(data_home() == home / ".local/share");
    ::setenv("XDG_DATA_HOME", (tmp / "data").c_str(), 1);
    CHECK(data_dir() == tmp / "data/wsm");

    // Without a login session: a private folder, and never one that others can enter.
    ::setenv("TMPDIR", (tmp / "t").c_str(), 1);
    fs::create_directories(tmp / "t");
    fs::path run = runtime_dir();
    struct stat st {};
    CHECK(::stat(run.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700 && run.parent_path() == tmp / "t");
    ::chmod(run.c_str(), 0777);
    CHECK(runtime_dir() == home / ".cache/wsm/run");
    ::unsetenv("TMPDIR");
    ::setenv("XDG_RUNTIME_DIR", (tmp / "run").c_str(), 1);
    run = runtime_dir();
    CHECK(run == tmp / "run/wsm" && ::stat(run.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);

    CHECK(user_dir("DESKTOP") == home);                       // there is none
    fs::create_directories(home / "Desktop");
    fs::create_directories(home / "Downloads");
    CHECK(user_dir("DESKTOP") == home / "Desktop" && user_dir("DOWNLOAD") == home / "Downloads");
    { std::ofstream f(home / ".config/user-dirs.dirs");
      f << "# comment\nXDG_DESKTOP_DIR=\"$HOME/Masa\xC3\xBCst\xC3\xBC\"\nXDG_DOWNLOAD_DIR=\"/data/in \\\"box\\\"\"\nXDG_DOCUMENTS_DIR=\"$HOME/\"\n"; }
    CHECK(user_dir("DESKTOP") == home / "Masa\xC3\xBCst\xC3\xBC");
    CHECK(user_dir("DOWNLOAD") == "/data/in \"box\"");
    CHECK(fs::equivalent(user_dir("DOCUMENTS"), home));
    CHECK(fs::equivalent(executable_path(), self));

    // Replaced by an update while it runs: still the same path.
    const fs::path copy = tmp / "copy";
    fs::copy_file("/bin/sleep", copy);
    fs::permissions(copy, fs::perms::owner_all);
    SpawnOptions o;
    o.argv = {copy.string(), "60"};
    Process p = Process::spawn(o);
    fs::remove(copy);
    CHECK(process_executable(static_cast<uint32_t>(p.pid())) == copy.string() && process_name(static_cast<uint32_t>(p.pid())) == "copy");
    p.kill();
}

static void test_sockets(const fs::path& tmp) {
    // A unix socket in a folder too deep for sun_path.
    fs::path deep = tmp;
    while (deep.string().size() < 200) deep /= "a-rather-long-folder-name";
    fs::create_directories(deep);
    const int listener = open_socket(AF_UNIX);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    // bind() has the same limit: through the folder's descriptor.
    const int dir = ::open(deep.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    std::snprintf(a.sun_path, sizeof(a.sun_path), "/proc/self/fd/%d/qmp.sock", dir);
    CHECK(::bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && ::listen(listener, 4) == 0);
    ::close(dir);
    const auto before = open_fds();
    const std::string path = (deep / "qmp.sock").string();
    CHECK(path.size() > 107);
    const Socket c = connect_unix(path, 2000);
    CHECK(c != kInvalidSocket);
    const Socket s = accept_socket(listener);
    CHECK(s != kInvalidSocket && send_all(c, "hello", 5));
    char buf[8] = {};
    CHECK(wait_readable(s, 2000) > 0 && recv_some(s, buf, sizeof(buf)) == 5 && !std::strcmp(buf, "hello"));
    CHECK(::fcntl(c, F_GETFD) & FD_CLOEXEC);
    CHECK(::fcntl(s, F_GETFD) & FD_CLOEXEC);
    // The other side gone: an error, not SIGPIPE.
    close_socket(s);
    CHECK(!(send_all(c, "x", 1) && send_all(c, "y", 1)));
    close_socket(c);
    CHECK(connect_unix((deep / "missing.sock").string()) == kInvalidSocket);
    CHECK(connect_unix((tmp / "missing.sock").string()) == kInvalidSocket);
    CHECK(connect_unix(std::string(300, 'x')) == kInvalidSocket);
    CHECK(open_fds() == before);
    close_socket(listener);

    const Socket l = listen_loopback(0);
    const uint16_t port = local_port(l);
    CHECK(l != kInvalidSocket && port != 0);
    CHECK(listen_loopback(port) == kInvalidSocket);          // never shared
    const Socket cc = connect_loopback(port, 100);
    CHECK(cc != kInvalidSocket);
    const uint64_t t = tick_ms();
    CHECK(recv_some(cc, buf, sizeof(buf)) < 0 && tick_ms() - t < 3000);   // the timeout holds
    CHECK(wait_readable(cc, 50) == 0);
    close_socket(cc);
    close_socket(l);
    CHECK(connect_loopback(port, 100) == kInvalidSocket);
}

int main(int argc, char** argv) {
    std::error_code ec;
    self = fs::read_symlink("/proc/self/exe", ec).string();
    if (argc > 1 && !std::strcmp(argv[1], "--child")) return child({argv + 2, argv + argc});

    char pattern[] = "/tmp/wsm-platform-XXXXXX";
    const fs::path tmp = ::mkdtemp(pattern);
    test_command_lines();
    test_spawn(tmp);
    test_descriptors(tmp);
    test_pipes();
    test_ends(tmp);
    test_many();
    test_other_processes();
    test_facts();
    test_sockets(tmp);
    test_dirs(tmp);          // last: it changes HOME and XDG_*
    fs::remove_all(tmp, ec);
    std::cout << (failures ? "FAILED\n" : "wsm_linux_platform_tests passed\n");
    return failures ? 1 : 0;
}
