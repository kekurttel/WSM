#include "wsm/platform/process.hpp"

#include "wsm/platform/system.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <set>
#include <thread>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace wsm::platform {

// ------------------------------------------------------------------ command lines

std::vector<std::string> split_command_line(const std::string& line) {
    std::vector<std::string> out;
    size_t i = 0;
    const size_t n = line.size();
    while (i < n) {
        while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i >= n) break;
        std::string arg;
        bool quoted = false;
        while (i < n) {
            const char c = line[i];
            if (!quoted && (c == ' ' || c == '\t')) break;
            if (c == '\\') {
                size_t slashes = 0;
                while (i < n && line[i] == '\\') { ++slashes; ++i; }
                if (i < n && line[i] == '"') {
                    arg.append(slashes / 2, '\\');
                    if (slashes % 2) { arg += '"'; ++i; }
                } else {
                    arg.append(slashes, '\\');
                }
                continue;
            }
            if (c == '"') {
                if (quoted && i + 1 < n && line[i + 1] == '"') { arg += '"'; i += 2; continue; }
                quoted = !quoted;
                ++i;
                continue;
            }
            arg += c;
            ++i;
        }
        out.push_back(std::move(arg));
    }
    return out;
}

std::string quote_argument(const std::string& arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\"") == std::string::npos) return arg;
    std::string out = "\"";
    size_t slashes = 0;
    for (char c : arg) {
        if (c == '\\') { ++slashes; continue; }
        if (c == '"') out.append(slashes * 2 + 1, '\\');
        else out.append(slashes, '\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, '\\');
    return out + "\"";
}

namespace {

void close_fd(int& fd) {
    if (fd >= 0) ::close(fd);
    fd = -1;
}

struct Pipe {
    int rd = -1, wr = -1;
    bool open() {
        int p[2];
        if (::pipe2(p, O_CLOEXEC) != 0) return false;
        rd = p[0];
        wr = p[1];
        return true;
    }
    ~Pipe() { close_fd(rd); close_fd(wr); }
};

std::string find_program(const std::string& name, const std::string& path_list) {
    if (name.find('/') != std::string::npos) return name;
    size_t at = 0;
    while (at <= path_list.size()) {
        size_t end = path_list.find(':', at);
        if (end == std::string::npos) end = path_list.size();
        std::string dir = path_list.substr(at, end - at);
        if (dir.empty()) dir = ".";
        const std::string full = dir + "/" + name;
        std::error_code ec;
        if (std::filesystem::is_regular_file(full, ec) && ::access(full.c_str(), X_OK) == 0) return full;
        at = end + 1;
    }
    return name;
}

// ------------------------------------------------------------------ owned children

std::mutex g_owned_mutex;
std::set<pid_t>& g_owned = *new std::set<pid_t>;   // never destroyed: the thread below uses it to the last
bool g_owned_closed = false;

// ------------------------------------------------------------------ the spawning thread

// PR_SET_PDEATHSIG fires when the *thread* that forked ends, not the process: a child started from
// a short-lived worker would die with that worker. One thread that never ends forks them all. It
// also reaps children nobody waits for any more.
class Spawner {
public:
    static Spawner& get() {
        static Spawner* s = new Spawner;   // never destroyed: its thread lives as long as WSM
        return *s;
    }
    pid_t fork_child(const std::function<pid_t()>& fork_it) {
        Job job{&fork_it, -1, 0, false};
        std::unique_lock<std::mutex> lk(m_);
        jobs_.push_back(&job);
        cv_.notify_all();
        done_.wait(lk, [&] { return job.done; });
        errno = job.error;
        return job.pid;
    }
    void reap_later(pid_t pid) {
        std::lock_guard<std::mutex> lk(m_);
        orphans_.push_back(pid);
        cv_.notify_all();
    }

private:
    struct Job {
        const std::function<pid_t()>* fork_it;
        pid_t pid;
        int error;
        bool done;
    };
    Spawner() {
        // Signals belong to the program's own threads.
        sigset_t all, old;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &old);
        std::thread([this] { loop(); }).detach();
        pthread_sigmask(SIG_SETMASK, &old, nullptr);
    }
    void loop() {
        pthread_setname_np(pthread_self(), "wsm-spawn");
        std::unique_lock<std::mutex> lk(m_);
        for (;;) {
            auto wake = [&] { return !jobs_.empty(); };
            if (orphans_.empty()) cv_.wait(lk, [&] { return wake() || !orphans_.empty(); });
            else cv_.wait_for(lk, std::chrono::milliseconds(500), wake);
            while (!jobs_.empty()) {
                Job* job = jobs_.front();
                jobs_.pop_front();
                lk.unlock();
                const pid_t pid = (*job->fork_it)();
                const int error = errno;
                lk.lock();
                job->pid = pid;
                job->error = error;
                job->done = true;
                done_.notify_all();
            }
            std::erase_if(orphans_, [](pid_t p) {
                // Reaped under the lock: stop_owned_processes() must not signal a pid that is free again.
                std::lock_guard<std::mutex> owned(g_owned_mutex);
                int status = 0;
                const pid_t r = ::waitpid(p, &status, WNOHANG);
                if (r == 0) return false;
                g_owned.erase(p);
                return true;
            });
        }
    }
    std::mutex m_;
    std::condition_variable cv_, done_;
    std::deque<Job*> jobs_;
    std::vector<pid_t> orphans_;
};

int exit_code_of(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

} // namespace

// ------------------------------------------------------------------ Process

struct Process::State {
    pid_t pid = -1;
    int pidfd = -1;
    int in = -1, out = -1, err = -1;
    std::mutex m;
    std::optional<int> code;

    ~State() {
        close_fd(in);
        close_fd(out);
        close_fd(err);
        if (pid > 0 && !code) Spawner::get().reap_later(pid);
        close_fd(pidfd);
    }
    // Reaps the child if it ended.
    bool poll_exit() {
        std::lock_guard<std::mutex> lk(m);
        if (code) return true;
        std::lock_guard<std::mutex> owned(g_owned_mutex);   // see the spawner's own reaping
        int status = 0;
        pid_t r;
        do { r = ::waitpid(pid, &status, WNOHANG); } while (r < 0 && errno == EINTR);
        if (r == 0) return false;
        code = r == pid ? exit_code_of(status) : -1;
        g_owned.erase(pid);
        return true;
    }
    // Under the lock, so the pid can't have been reaped and given to another program meanwhile.
    void signal_group(int sig) {
        std::lock_guard<std::mutex> lk(m);
        if (code || pid <= 0) return;
        if (::kill(-pid, sig) != 0) ::kill(pid, sig);
    }
};

Process::Process() = default;
Process::~Process() = default;
Process::Process(Process&&) noexcept = default;
Process& Process::operator=(Process&&) noexcept = default;
Process::operator bool() const { return s_ != nullptr; }
int Process::pid() const { return s_ ? s_->pid : 0; }

Process Process::spawn(const SpawnOptions& o, std::string* error) {
    Process result;
    auto fail = [&](const std::string& why) {
        if (error) *error = why;
        return Process();
    };
    if (o.argv.empty() || o.argv[0].empty()) return fail("no program given");
    {
        std::lock_guard<std::mutex> lk(g_owned_mutex);
        if (o.owned && g_owned_closed) return fail("WSM is closing");
    }

    // Everything the child needs is made before the fork: between fork and exec only
    // async-signal-safe calls are allowed in a program with threads.
    std::vector<std::string> env_text;
    for (char** e = environ; e && *e; ++e) {
        const std::string entry = *e;
        const std::string key = entry.substr(0, entry.find('='));
        if (std::none_of(o.env.begin(), o.env.end(), [&](const auto& kv) { return kv.first == key; }))
            env_text.push_back(entry);
    }
    std::string path_list = env("PATH");
    for (size_t i = 0; i < o.env.size(); ++i) {
        const auto& [k, v] = o.env[i];
        // Given twice, the last one counts (getenv() would find the first).
        if (std::any_of(o.env.begin() + static_cast<std::ptrdiff_t>(i) + 1, o.env.end(), [&](const auto& kv) { return kv.first == k; })) continue;
        env_text.push_back(k + "=" + v);
        if (k == "PATH") path_list = v;
    }
    if (path_list.empty()) path_list = "/usr/local/bin:/usr/bin:/bin";
    const std::string program = find_program(o.argv[0], path_list);
    std::vector<char*> argv, envp;
    for (const auto& a : o.argv) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    for (const auto& e : env_text) envp.push_back(const_cast<char*>(e.c_str()));
    envp.push_back(nullptr);

    Pipe in, out, err, status;
    if (!status.open() || (o.in == Stdio::Pipe && !in.open()) ||
        (o.out == Stdio::Pipe && o.out_file.empty() && !out.open()) ||
        (o.err == Stdio::Pipe && !o.merge_err && !err.open()))
        return fail(std::string("pipe: ") + std::strerror(errno));
    int null_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    int file_fd = -1;
    if (!o.out_file.empty()) {
        file_fd = ::open(o.out_file.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (o.append_out_file ? O_APPEND : O_TRUNC), 0644);
        if (file_fd < 0) {
            const std::string why = o.out_file + ": " + std::strerror(errno);
            close_fd(null_fd);
            return fail(why);
        }
    }
    const int in_fd = o.in == Stdio::Pipe ? in.rd : o.in == Stdio::Null ? null_fd : 0;
    const int out_fd = file_fd >= 0 ? file_fd : o.out == Stdio::Pipe ? out.wr : o.out == Stdio::Null ? null_fd : 1;
    const int err_fd = o.merge_err ? out_fd : o.err == Stdio::Pipe ? err.wr : o.err == Stdio::Null ? null_fd : 2;
    const pid_t parent = ::getpid();
    const char* cwd = o.cwd.empty() ? nullptr : o.cwd.c_str();
    const bool new_session = o.new_session, die = o.die_with_parent;
    const int status_fd = status.wr;

    enum : int { kStepProgram, kStepFolder };

    const std::function<pid_t()> fork_it = [&]() -> pid_t {
        const pid_t pid = ::fork();
        if (pid != 0) return pid;
        // Above 2: in a program without standard streams the pipe itself can be descriptor 1.
        const int report_fd = ::fcntl(status_fd, F_DUPFD_CLOEXEC, 3);
        auto give_up = [&](int step) {
            const int e[2] = {errno, step};
            [[maybe_unused]] ssize_t w = ::write(report_fd, e, sizeof(e));
            ::_exit(127);
        };
        if (new_session) ::setsid();
        else ::setpgid(0, 0);
        if (die) {
            ::prctl(PR_SET_PDEATHSIG, SIGKILL);
            if (::getppid() != parent) ::_exit(127);   // WSM died before the line above
        }
        // Above 2 first, so no dup2 below overwrites a descriptor still to be used.
        const int a = ::fcntl(in_fd, F_DUPFD_CLOEXEC, 3), b = ::fcntl(out_fd, F_DUPFD_CLOEXEC, 3),
                  c = ::fcntl(err_fd, F_DUPFD_CLOEXEC, 3);
        if ((a >= 0 && ::dup2(a, 0) < 0) || (b >= 0 && ::dup2(b, 1) < 0) || (c >= 0 && ::dup2(c, 2) < 0)) give_up(kStepProgram);
        // Libraries don't all open with O_CLOEXEC: mark everything else too.
        ::syscall(SYS_close_range, 3u, ~0u, 4u /* CLOSE_RANGE_CLOEXEC */);
        struct sigaction dfl {};
        dfl.sa_handler = SIG_DFL;
        for (int s = 1; s < 32; ++s) ::sigaction(s, &dfl, nullptr);
        sigset_t none;
        sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        if (cwd && ::chdir(cwd) != 0) give_up(kStepFolder);
        ::execve(program.c_str(), argv.data(), envp.data());
        give_up(kStepProgram);
        return 0;
    };
    const pid_t pid = Spawner::get().fork_child(fork_it);
    const int fork_error = errno;
    close_fd(null_fd);
    close_fd(file_fd);
    close_fd(status.wr);
    if (pid < 0) return fail(std::string("fork: ") + std::strerror(fork_error));
    // The child makes its own group or session before the exec that ends the read below, so a kill()
    // right after spawn() finds it. Not setpgid() here: a group leader can't start a session.

    int exec_error[2] = {};
    ssize_t got;
    do { got = ::read(status.rd, exec_error, sizeof(exec_error)); } while (got < 0 && errno == EINTR);
    if (got == static_cast<ssize_t>(sizeof(exec_error))) {
        int ignored = 0;
        while (::waitpid(pid, &ignored, 0) < 0 && errno == EINTR) {}
        return fail((exec_error[1] == kStepFolder ? o.cwd : o.argv[0]) + ": " + std::strerror(exec_error[0]));
    }
    // write() below never blocks for good on a program that ended without reading.
    if (in.wr >= 0) ::fcntl(in.wr, F_SETFL, O_NONBLOCK);

    result.s_ = std::make_shared<State>();
    result.s_->pid = pid;
    result.s_->pidfd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
    std::swap(result.s_->in, in.wr);
    std::swap(result.s_->out, out.rd);
    std::swap(result.s_->err, err.rd);
    if (o.owned) {
        bool closed;
        {
            std::lock_guard<std::mutex> lk(g_owned_mutex);
            closed = g_owned_closed;
            if (!closed) g_owned.insert(pid);
        }
        if (closed) {   // stop_owned_processes() ran in between
            result.kill();
            return fail("WSM is closing");
        }
    }
    return result;
}

bool Process::running() { return s_ && !s_->poll_exit(); }

std::optional<int> Process::wait(int64_t timeout_ms) {
    if (!s_) return -1;
    const uint64_t until = timeout_ms < 0 ? 0 : tick_ms() + static_cast<uint64_t>(timeout_ms);
    for (;;) {
        if (s_->poll_exit()) return s_->code;
        int64_t left = -1;
        if (timeout_ms >= 0) {
            const uint64_t now = tick_ms();
            if (now >= until) return std::nullopt;
            left = static_cast<int64_t>(until - now);
        }
        if (s_->pidfd >= 0) {
            pollfd p{s_->pidfd, POLLIN, 0};
            ::poll(&p, 1, left < 0 ? -1 : static_cast<int>(std::min<int64_t>(left, 1 << 30)));
        } else {
            sleep_ms(left < 0 ? 20 : static_cast<uint64_t>(std::min<int64_t>(left, 20)));
        }
    }
}

void Process::terminate() { if (s_) s_->signal_group(SIGTERM); }
void Process::kill() { if (s_) s_->signal_group(SIGKILL); }

namespace {
long read_fd(int fd, char* buffer, size_t size, int64_t timeout_ms) {
    if (fd < 0) return 0;
    pollfd p{fd, POLLIN, 0};
    int n;
    do { n = ::poll(&p, 1, timeout_ms < 0 ? -1 : static_cast<int>(timeout_ms)); } while (n < 0 && errno == EINTR);
    if (n == 0) return -1;
    ssize_t got;
    do { got = ::read(fd, buffer, size); } while (got < 0 && errno == EINTR);
    return got < 0 ? 0 : static_cast<long>(got);
}
} // namespace

long Process::read(char* buffer, size_t size, int64_t timeout_ms) {
    return s_ ? read_fd(s_->out, buffer, size, timeout_ms) : 0;
}
long Process::read_err(char* buffer, size_t size, int64_t timeout_ms) {
    return s_ ? read_fd(s_->err, buffer, size, timeout_ms) : 0;
}

namespace {
// A pipe whose reader is gone raises SIGPIPE, and write() has no MSG_NOSIGNAL: the signal is held
// back on this thread and taken away again.
ssize_t write_no_sigpipe(int fd, const char* data, size_t size) {
    sigset_t pipe_set, old, pending;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    sigpending(&pending);
    const bool was_pending = sigismember(&pending, SIGPIPE) == 1;
    pthread_sigmask(SIG_BLOCK, &pipe_set, &old);
    ssize_t n;
    do { n = ::write(fd, data, size); } while (n < 0 && errno == EINTR);
    const int e = errno;
    if (n < 0 && e == EPIPE && !was_pending) {
        const timespec zero{};
        while (sigtimedwait(&pipe_set, nullptr, &zero) < 0 && errno == EINTR) {}
    }
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    errno = e;
    return n;
}
} // namespace

bool Process::write(const void* data, size_t size) {
    if (!s_ || s_->in < 0) return false;
    const char* p = static_cast<const char*>(data);
    while (size) {
        const ssize_t n = write_no_sigpipe(s_->in, p, size);
        if (n < 0 && errno == EAGAIN) {
            // Full. Another process that inherited the pipe may hold it open without ever reading:
            // once the program itself ended, a second without progress ends the wait.
            pollfd w{s_->in, POLLOUT, 0};
            if (::poll(&w, 1, 1000) == 0 && s_->poll_exit()) return false;
            continue;
        }
        if (n <= 0) return false;
        p += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}
void Process::close_stdin() { if (s_) close_fd(s_->in); }
void Process::close_stdout() { if (s_) close_fd(s_->out); }

// ------------------------------------------------------------------ run

RunResult run(const RunOptions& options) {
    RunResult r;
    SpawnOptions spawn = options.spawn;
    spawn.in = options.input.empty() ? Stdio::Null : Stdio::Pipe;
    spawn.out = Stdio::Pipe;
    spawn.merge_err = true;
    std::string error;
    Process p = Process::spawn(spawn, &error);
    if (!p) {
        r.output = error;
        return r;
    }
    r.started = true;
    // Both ways at once: a large input to a program that already answers would block otherwise.
    std::thread feeder;
    if (!options.input.empty())
        feeder = std::thread([&] {
            p.write(options.input.data(), options.input.size());
            p.close_stdin();
        });
    const uint64_t start = tick_ms();
    auto expired = [&] {
        if (options.cancelled && options.cancelled()) return true;
        return options.timeout_ms >= 0 && tick_ms() - start >= static_cast<uint64_t>(options.timeout_ms);
    };
    std::vector<char> buf(64 * 1024);
    bool ended = false;
    size_t after_end = 0;
    uint64_t checked = start;
    for (;;) {
        // Once the program ended, what it wrote is already in the pipe; a grandchild that kept the
        // pipe open (reims-ctl's QEMU) must not hold WSM here.
        const long n = p.read(buf.data(), buf.size(), ended ? 0 : 100);
        if (n > 0) {
            if (options.on_output) options.on_output(buf.data(), static_cast<size_t>(n));
            const size_t room = options.max_output - std::min(options.max_output, r.output.size());
            r.output.append(buf.data(), std::min(room, static_cast<size_t>(n)));
            // A pipe holds 1 MiB at most: anything beyond that came from a grandchild still writing.
            if (ended && (after_end += static_cast<size_t>(n)) >= (1u << 20)) break;
            if (!ended && expired()) { r.timed_out = true; break; }
            if (!ended && tick_ms() - checked >= 100) {   // output that never pauses may be a grandchild's
                checked = tick_ms();
                ended = !p.running();
            }
            continue;
        }
        if (n == 0 || ended) break;
        ended = !p.running();
        if (!ended && expired()) { r.timed_out = true; break; }
    }
    // The program may close its output and go on.
    while (!r.timed_out && !p.wait(100))
        if (expired()) r.timed_out = true;
    if (r.timed_out) p.kill();
    r.code = p.wait().value_or(-1);
    if (feeder.joinable()) feeder.join();
    return r;
}

RunResult run_line(const std::string& command_line, int64_t timeout_ms, const std::string& input, const std::string& cwd) {
    RunOptions o;
    o.spawn.argv = split_command_line(command_line);
    o.spawn.cwd = cwd;
    o.timeout_ms = timeout_ms;
    o.input = input;
    return run(o);
}

void stop_owned_processes() {
    std::lock_guard<std::mutex> lk(g_owned_mutex);
    g_owned_closed = true;
    for (pid_t p : g_owned)
        if (::kill(-p, SIGKILL) != 0) ::kill(p, SIGKILL);
}

// ------------------------------------------------------------------ other processes

bool process_alive(uint32_t pid) {
    if (!pid) return false;
    const std::string stat = read_text("/proc/" + std::to_string(pid) + "/stat");
    const auto paren = stat.rfind(')');
    return paren != std::string::npos && paren + 2 < stat.size() && stat[paren + 2] != 'Z' && stat[paren + 2] != 'X';
}

std::string process_executable(uint32_t pid) {
    std::error_code ec;
    std::string exe = std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/exe", ec).string();
    const std::string gone = " (deleted)";   // replaced by an update while it runs
    if (exe.size() > gone.size() && exe.compare(exe.size() - gone.size(), gone.size(), gone) == 0)
        exe.resize(exe.size() - gone.size());
    return ec ? std::string() : exe;
}

std::string process_name(uint32_t pid) {
    const std::string exe = process_executable(pid);
    if (!exe.empty()) return std::filesystem::path(exe).filename().string();
    std::string comm = read_text("/proc/" + std::to_string(pid) + "/comm");
    while (!comm.empty() && comm.back() == '\n') comm.pop_back();
    return comm;
}

ProcessMemory process_memory(uint32_t pid) {
    ProcessMemory m;
    const std::string status = read_text("/proc/" + std::to_string(pid) + "/status");
    auto kib = [&](const char* key) -> uint64_t {
        const auto p = status.find(key);
        return p == std::string::npos ? 0 : std::strtoull(status.c_str() + p + std::strlen(key), nullptr, 10);
    };
    m.resident_bytes = kib("VmRSS:") << 10;
    // QEMU's guest memory is a shared mapping on Linux, so it counts here as well.
    m.private_bytes = (kib("RssAnon:") + kib("RssShmem:") + kib("VmSwap:")) << 10;
    return m;
}

std::vector<uint32_t> processes_named(const std::string& file_name) {
    std::vector<uint32_t> pids;
    DIR* d = ::opendir("/proc");
    if (!d) return pids;
    while (const dirent* e = ::readdir(d)) {
        char* end = nullptr;
        const unsigned long pid = std::strtoul(e->d_name, &end, 10);
        if (pid && end && !*end && process_name(static_cast<uint32_t>(pid)) == file_name)
            pids.push_back(static_cast<uint32_t>(pid));
    }
    ::closedir(d);
    return pids;
}

} // namespace wsm::platform
