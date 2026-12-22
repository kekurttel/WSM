#pragma once
// Child processes on a Linux host.
//
// A child gets only its three standard streams: every other descriptor (the HTTP listener, QMP
// connections) is closed at exec, so a long-lived ssh never keeps one open. Each child leads a
// process group of its own, and an owned one ends with WSM.
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace wsm::platform {

// Splits a command line by the rules CommandLineToArgvW / the MSVC runtime use, which is how WSM's
// command strings are quoted: backslashes are literal except before a double quote.
std::vector<std::string> split_command_line(const std::string& line);
std::string quote_argument(const std::string& arg);   // the inverse, for one argument

enum class Stdio { Null, Pipe, Inherit };

struct SpawnOptions {
    std::vector<std::string> argv;   // argv[0] is looked up in PATH when it has no '/'
    std::string cwd;                 // "" = this process's
    std::vector<std::pair<std::string, std::string>> env;   // set on top of this process's
    Stdio in = Stdio::Null;
    Stdio out = Stdio::Null;
    Stdio err = Stdio::Null;
    bool merge_err = false;          // stderr goes where stdout goes
    std::string out_file;            // stdout (and stderr with merge_err) to this file instead
    bool append_out_file = false;
    bool owned = true;               // ended by stop_owned_processes()
    bool die_with_parent = true;     // killed when this process dies, however it does
    bool new_session = false;        // setsid: for a program that must outlive WSM's session
};

// One child. Movable; dropping it leaves the child running (it is reaped in the background).
class Process {
public:
    Process();
    ~Process();
    Process(Process&&) noexcept;
    Process& operator=(Process&&) noexcept;
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    static Process spawn(const SpawnOptions& options, std::string* error = nullptr);

    explicit operator bool() const;
    int pid() const;
    bool running();
    // The exit code once it ended (128 + signal when a signal ended it); nullopt on timeout.
    std::optional<int> wait(int64_t timeout_ms = -1);
    void terminate();                // SIGTERM to its process group
    void kill();                     // SIGKILL to its process group

    // stdout. >0 bytes read, 0 at its end, -1 when nothing came within timeout_ms (-1 = no limit).
    long read(char* buffer, size_t size, int64_t timeout_ms = -1);
    long read_err(char* buffer, size_t size, int64_t timeout_ms = -1);
    bool write(const void* data, size_t size);   // stdin; false when the child closed it
    void close_stdin();
    void close_stdout();

private:
    struct State;
    std::shared_ptr<State> s_;
};

struct RunOptions {
    SpawnOptions spawn;              // out and err are always captured together here
    std::string input;               // given on stdin, then closed
    int64_t timeout_ms = -1;
    size_t max_output = 64u << 20;
    std::function<void(const char*, size_t)> on_output;   // each piece as it comes
    std::function<bool()> cancelled;                      // asked about every 100 ms
};
struct RunResult {
    bool started = false;
    bool timed_out = false;          // also when cancelled
    int code = -1;
    std::string output;
};
RunResult run(const RunOptions& options);
// The usual case, from a command string quoted as WSM's are.
RunResult run_line(const std::string& command_line, int64_t timeout_ms = -1, const std::string& input = {},
                   const std::string& cwd = {});

void stop_owned_processes();         // SIGKILL to every owned child's group; later spawns are refused

bool process_alive(uint32_t pid);
std::string process_executable(uint32_t pid);   // /proc/<pid>/exe, without " (deleted)"; "" if unreadable
std::string process_name(uint32_t pid);         // its file name, or comm when exe is unreadable
struct ProcessMemory { uint64_t resident_bytes = 0, private_bytes = 0; };
ProcessMemory process_memory(uint32_t pid);
std::vector<uint32_t> processes_named(const std::string& file_name);

} // namespace wsm::platform
