#include "wsm/event_log.hpp"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace wsm::core {
namespace fs = std::filesystem;

namespace {
fs::path utf8_path(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
std::mutex& log_mutex() { static std::mutex m; return m; }

std::string trimmed(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

// Starts the file over past the limit, keeping the previous one as <file>.1.
void rotate(const fs::path& path, uint64_t max_bytes) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size < max_bytes) return;
    fs::path old = path;
    old += ".1";
    fs::remove(old, ec);
    fs::rename(path, old, ec);
}

void write(const std::string& root, const std::string& file, const std::string& lines, uint64_t max_bytes) {
    try {
        const fs::path dir = utf8_path(root) / "logs";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const fs::path path = dir / utf8_path(file);
        std::lock_guard<std::mutex> l(log_mutex());
        rotate(path, max_bytes);
        std::ofstream out(path, std::ios::binary | std::ios::app);
        out << lines;
    } catch (...) {
    }
}

const char* level_name(LogLevel level) {
    switch (level) {
        case LogLevel::Warn: return "WARN ";
        case LogLevel::Error: return "ERROR";
        default: return "INFO ";
    }
}
} // namespace

std::string log_timestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm t{};
#ifdef _WIN32
    localtime_s(&t, &now);
#else
    localtime_r(&now, &t);
#endif
    char ts[32];
    std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &t);
    return ts;
}

std::string format_log_line(const std::string& when, LogLevel level, const std::string& area, const std::string& text) {
    std::string a = area.substr(0, 9);
    a.resize(9, ' ');
    const std::string head = when + "  " + level_name(level) + "  " + a + " ";
    std::string out = head, body = trimmed(text);
    const std::string indent(head.size(), ' ');
    for (char c : body) {
        if (c == '\r') continue;
        out += c;
        if (c == '\n') out += indent;
    }
    return out + "\n";
}

void append_log(const std::string& root, const std::string& file, const std::string& text, uint64_t max_bytes) {
    const std::string body = trimmed(text);
    if (body.empty()) return;
    const std::string when = log_timestamp() + "  ";
    std::string lines;
    size_t at = 0;
    while (at <= body.size()) {
        size_t nl = body.find('\n', at);
        if (nl == std::string::npos) nl = body.size();
        std::string line = body.substr(at, nl - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines += when + line + "\n";
        at = nl + 1;
    }
    write(root, file, lines, max_bytes);
}

void log_event(const std::string& root, LogLevel level, const std::string& area, const std::string& text) {
    if (trimmed(text).empty()) return;
    write(root, "wsm.log", format_log_line(log_timestamp(), level, area, text), 2ull << 20);
}

std::string last_text_line(const std::string& output, size_t max_chars) {
    size_t end = output.size();
    while (end > 0) {
        size_t start = output.rfind('\n', end - 1);
        start = start == std::string::npos ? 0 : start + 1;
        std::string line = trimmed(output.substr(start, end - start));
        const auto first = line.find_first_not_of(" \t");
        if (first != std::string::npos && line.compare(first, 4, "----") != 0) return line.substr(first, max_chars);
        if (start == 0) break;
        end = start - 1;
    }
    return {};
}

void keep_previous_run_logs(const std::string& root, const std::string& vm_dir) {
    try {
        std::error_code ec;
        const fs::path logs = utf8_path(root) / "logs";
        fs::create_directories(logs, ec);
        const std::pair<const char*, const char*> files[] = {{"qemu.log", "qemu-previous.log"}, {"serial.log", "serial-previous.log"}};
        for (const auto& [from, to] : files) {
            const fs::path source = utf8_path(vm_dir) / "logs" / from;
            if (fs::file_size(source, ec) == 0 || ec) continue;
            fs::copy_file(source, logs / to, fs::copy_options::overwrite_existing, ec);
        }
    } catch (...) {
    }
}

void log_command_failure(const std::string& root, const std::string& area, const std::string& args, int code,
                         const std::string& output) {
    const std::string why = last_text_line(output);
    log_event(root, LogLevel::Warn, area, "reims-ctl " + args.substr(0, 120) + " -> " + std::to_string(code) + (why.empty() ? "" : ": " + why));
}

LogTo::~LogTo() {
    const std::string text = s_.str();
    append_log(root_, file_, text);
    if (main_) log_event(root_, level_, area_, text);
}

} // namespace wsm::core
