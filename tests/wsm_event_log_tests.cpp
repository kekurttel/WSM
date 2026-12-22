#include "wsm/event_log.hpp"
#ifdef _WIN32
#include <windows.h>
static unsigned long own_pid() { return GetCurrentProcessId(); }
#else
#include <unistd.h>
static unsigned long own_pid() { return static_cast<unsigned long>(getpid()); }
#endif
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace wsm::core;
namespace fs = std::filesystem;
#define CHECK(c) do { if (!(c)) { std::cerr << "line " << __LINE__ << ": " #c "\n"; return __LINE__; } } while (0)

static std::string get(const fs::path& p) { std::ifstream f(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), {}); }

int main() {
    CHECK(format_log_line("2026-12-17 16:30:01", LogLevel::Error, "setup", "failed\r\nsecond\n") ==
          "2026-12-17 16:30:01  ERROR  setup     failed\n                                      second\n");
    CHECK(format_log_line("T", LogLevel::Info, "averyveryverylongarea", "x") == "T  INFO   averyvery x\n");
    CHECK(last_text_line("a\nE:\\qemu.exe: Failed to bind socket\n----\n\n") == "E:\\qemu.exe: Failed to bind socket");
    CHECK(last_text_line("\n \n").empty());

    const fs::path root = fs::temp_directory_path() / ("wsm-log-test-" + std::to_string(own_pid()));
    fs::remove_all(root);
    const std::string r = root.string();
    append_log(r, "runtime.log", "one\ntwo\n");
    const std::string t = get(root / "logs" / "runtime.log");
    CHECK(t.size() == 2 * 25 && t.substr(19, 5) == "  one" && t.find("  two\n") != std::string::npos);
    append_log(r, "runtime.log", "three", 10);              // past the limit: starts over, keeps the old one
    CHECK(get(root / "logs" / "runtime.log.1") == t && get(root / "logs" / "runtime.log").find("three") != std::string::npos);
    { LogTo(r, "runtime.log", LogLevel::Warn, "graphics") << "lost " << 2; }
    CHECK(get(root / "logs" / "wsm.log").find("WARN   graphics  lost 2\n") != std::string::npos);
    log_event(r, LogLevel::Info, "wsm", "  \n");             // nothing to say: nothing written
    CHECK(get(root / "logs" / "wsm.log").find("INFO") == std::string::npos);

    fs::create_directories(root / "vm" / "logs");
    std::ofstream(root / "vm" / "logs" / "qemu.log") << "crash";
    keep_previous_run_logs(r, (root / "vm").string());
    CHECK(get(root / "logs" / "qemu-previous.log") == "crash" && !fs::exists(root / "logs" / "serial-previous.log"));
    fs::remove_all(root);
    std::cout << "ok\n";
    return 0;
}
