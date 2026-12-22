// When wsmd itself fails on Linux: a backtrace in logs/wsmd-crash-<date>.txt and a line in
// logs/wsm.log. Everything the handler does is async-signal-safe: the crash may have happened inside
// malloc or while the log's lock was held.
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

namespace wsm::daemon {
namespace {

char g_logs[3072];                  // "<root>/logs/"
long g_utc_offset = 0;              // local time - UTC, when wsmd started
std::atomic<bool> g_crashed{false};
alignas(16) char g_stack[128 * 1024];

// Text without snprintf.
struct Text {
    char data[4096];
    size_t size = 0;
    Text& add(const char* s) {
        while (*s && size + 1 < sizeof(data)) data[size++] = *s++;
        data[size] = 0;
        return *this;
    }
    Text& number(uint64_t v, unsigned base = 10, unsigned width = 1) {
        char d[32];
        unsigned n = 0;
        do { d[n++] = "0123456789abcdef"[v % base]; v /= base; } while (v);
        while (n < width && n < sizeof(d)) d[n++] = '0';
        while (n && size + 1 < sizeof(data)) data[size++] = d[--n];
        data[size] = 0;
        return *this;
    }
};

struct Clock { uint64_t year, month, day, hour, minute, second; };
Clock local_clock() {
    timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    const int64_t t = now.tv_sec + g_utc_offset;
    const int64_t days = t / 86400, rest = t % 86400;
    // Days since 1970 to a date (Howard Hinnant's civil_from_days, for dates after 1970).
    const int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153, month = mp < 10 ? mp + 3 : mp - 9;
    return {static_cast<uint64_t>(yoe + era * 400 + (month <= 2 ? 1 : 0)), static_cast<uint64_t>(month),
            static_cast<uint64_t>(doy - (153 * mp + 2) / 5 + 1), static_cast<uint64_t>(rest / 3600),
            static_cast<uint64_t>(rest / 60 % 60), static_cast<uint64_t>(rest % 60)};
}

const char* signal_name(int s) {
    switch (s) {
        case SIGSEGV: return "SIGSEGV (bad memory access)";
        case SIGBUS: return "SIGBUS (bad memory access)";
        case SIGFPE: return "SIGFPE (arithmetic error)";
        case SIGILL: return "SIGILL (illegal instruction)";
        case SIGABRT: return "SIGABRT (aborted)";
        default: return "a signal";
    }
}

void write_all(int fd, const Text& t) {
    size_t at = 0;
    while (at < t.size) {
        const ssize_t n = ::write(fd, t.data + at, t.size - at);
        if (n <= 0) return;
        at += static_cast<size_t>(n);
    }
}

void on_crash(int sig, siginfo_t* info, void*) {
    // The default action follows, with a core dump where they are kept.
    ::signal(sig, SIG_DFL);
    if (!g_crashed.exchange(true)) {
        const Clock c = local_clock();
        Text day, path, what;
        day.number(c.year, 10, 4).add("-").number(c.month, 10, 2).add("-").number(c.day, 10, 2);
        path.add(g_logs).add("wsmd-crash-").add(day.data).add(".txt");
        what.add("wsmd crashed: ").add(signal_name(sig));
        if (info && (sig == SIGSEGV || sig == SIGBUS || sig == SIGFPE || sig == SIGILL))
            what.add(" at 0x").number(reinterpret_cast<uintptr_t>(info->si_addr), 16);
        what.add(", thread ").number(static_cast<uint64_t>(::syscall(SYS_gettid)));

        const int out = ::open(path.data, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (out >= 0) {
            Text head;
            head.add(what.data).add("\n").add(day.data).add(" ").number(c.hour, 10, 2).add(":").number(c.minute, 10, 2).add(":")
                .number(c.second, 10, 2).add("\n\n");
            write_all(out, head);
            void* frames[128];
            ::backtrace_symbols_fd(frames, ::backtrace(frames, 128), out);
            ::close(out);
        }
        // The line's form is event_log.cpp's format_log_line.
        Text log, line;
        log.add(g_logs).add("wsm.log");
        line.add(day.data).add(" ").number(c.hour, 10, 2).add(":").number(c.minute, 10, 2).add(":").number(c.second, 10, 2)
            .add("  ERROR  wsm       ").add(what.data).add(" (backtrace: logs/wsmd-crash-").add(day.data).add(".txt)\n");
        const int main_log = ::open(log.data, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (main_log >= 0) { write_all(main_log, line); ::close(main_log); }
        line.size = 0;
        line.add("[wsmd] ").add(what.data).add("\n");
        write_all(2, line);
    }
    ::raise(sig);
}

} // namespace

void install_crash_handler(const std::string& root) {
    const std::string logs = root + "/logs/";
    if (logs.size() >= sizeof(g_logs)) return;
    std::memcpy(g_logs, logs.c_str(), logs.size() + 1);
    const time_t now = ::time(nullptr);
    tm local{};
    if (::localtime_r(&now, &local)) g_utc_offset = local.tm_gmtoff;
    // The first call loads libgcc, which allocates: not in the handler.
    void* frame[2];
    ::backtrace(frame, 2);
    // For a stack overflow of the main thread; other threads' handlers run on their own stacks.
    stack_t alternate{};
    alternate.ss_sp = g_stack;
    alternate.ss_size = sizeof(g_stack);
    ::sigaltstack(&alternate, nullptr);
    struct sigaction a{};
    a.sa_sigaction = on_crash;
    a.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&a.sa_mask);
    for (int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL}) ::sigaction(sig, &a, nullptr);
}

} // namespace wsm::daemon
