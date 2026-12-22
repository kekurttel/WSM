#include "wsm/qmp_unix.hpp"
#include "wsm/paths.hpp"

#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"

#include <chrono>
#include <cstring>
#include <mutex>
#include <fstream>
#include <sstream>

namespace wsm::core {

namespace {

class QmpUnixConn {
public:
    QmpUnixConn() = default;
    ~QmpUnixConn() { close(); }
    QmpUnixConn(const QmpUnixConn&) = delete;
    QmpUnixConn& operator=(const QmpUnixConn&) = delete;

    bool open(const std::string& socket_path, uint32_t timeout_ms) {
        // SSH children inherit handles while these connections are open. An inherited socket
        // keeps QEMU's single-client monitor occupied even after this process closes it, so
        // these are never inheritable.
        sock_ = platform::connect_unix(socket_path, timeout_ms);
        if (sock_ == platform::kInvalidSocket) return false;

        std::string line;
        if (!read_line(line)) { // QMP greeting
            close();
            return false;
        }

        std::string resp;
        if (!command("{\"execute\":\"qmp_capabilities\"}", resp)) {
            close();
            return false;
        }
        return true;
    }

    bool command(const std::string& json_cmd, std::string& response) {
        if (sock_ == platform::kInvalidSocket) return false;
        std::string payload = json_cmd + "\n";
        if (!platform::send_all(sock_, payload.data(), payload.size())) return false;

        std::string line;
        for (int i = 0; i < 16; ++i) {
            if (!read_line(line)) return false;
            if (line.find("\"return\"") != std::string::npos || line.find("\"error\"") != std::string::npos) {
                response = line;
                return line.find("\"return\"") != std::string::npos;
            }
        }
        return false;
    }

    void close() {
        platform::close_socket(sock_);
        sock_ = platform::kInvalidSocket;
    }

private:
    bool read_line(std::string& line) {
        line.clear();
        char ch = 0;
        while (platform::recv_some(sock_, &ch, 1) == 1) {
            if (ch == '\n') return true;
            if (ch != '\r') line.push_back(ch);
            if (line.size() > 65536) break;
        }
        return !line.empty();
    }

    platform::Socket sock_ = platform::kInvalidSocket;
};

} // namespace

bool ascii_to_qmp_key(char c, QmpKeySpec& out) {
    static constexpr const char* kLetters[26] = {
        "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l", "m",
        "n", "o", "p", "q", "r", "s", "t", "u", "v", "w", "x", "y", "z"
    };
    static constexpr const char* kDigits[10] = {
        "0", "1", "2", "3", "4", "5", "6", "7", "8", "9"
    };
    if (c >= 'a' && c <= 'z') { out = {false, kLetters[c - 'a']}; return true; }
    if (c >= 'A' && c <= 'Z') { out = {true,  kLetters[c - 'A']}; return true; }
    if (c >= '0' && c <= '9') { out = {false, kDigits[c - '0']};  return true; }
    switch (c) {
        case ' ':  out = {false, "spc"}; return true;
        case '-':  out = {false, "minus"}; return true;
        case '_':  out = {true,  "minus"}; return true;
        case '=':  out = {false, "equal"}; return true;
        case '+':  out = {true,  "equal"}; return true;
        case '/':  out = {false, "slash"}; return true;
        case '?':  out = {true,  "slash"}; return true;
        case '\\': out = {false, "backslash"}; return true;
        case '|':  out = {true,  "backslash"}; return true;
        case '.':  out = {false, "dot"}; return true;
        case '>':  out = {true,  "dot"}; return true;
        case ',':  out = {false, "comma"}; return true;
        case '<':  out = {true,  "comma"}; return true;
        case ';':  out = {false, "semicolon"}; return true;
        case ':':  out = {true,  "semicolon"}; return true;
        case '\'': out = {false, "apostrophe"}; return true;
        case '"':  out = {true,  "apostrophe"}; return true;
        case '\n': out = {false, "ret"}; return true;
        case '\t': out = {false, "tab"}; return true;
        case '!':  out = {true,  "1"}; return true;
        case '@':  out = {true,  "2"}; return true;
        case '#':  out = {true,  "3"}; return true;
        case '$':  out = {true,  "4"}; return true;
        case '%':  out = {true,  "5"}; return true;
        case '^':  out = {true,  "6"}; return true;
        case '&':  out = {true,  "7"}; return true;
        case '*':  out = {true,  "8"}; return true;
        case '(':  out = {true,  "9"}; return true;
        case ')':  out = {true,  "0"}; return true;
        case '[':  out = {false, "bracket_left"}; return true;
        case '{':  out = {true,  "bracket_left"}; return true;
        case ']':  out = {false, "bracket_right"}; return true;
        case '}':  out = {true,  "bracket_right"}; return true;
        case '`':  out = {false, "grave_accent"}; return true;
        case '~':  out = {true,  "grave_accent"}; return true;
        default:   return false;
    }
}

std::string build_input_key_event_cmd(const std::vector<std::pair<std::string, bool>>& events) {
    std::string cmd = "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[";
    for (size_t i = 0; i < events.size(); ++i) {
        if (i > 0) cmd += ',';
        cmd += "{\"type\":\"key\",\"data\":{\"down\":";
        cmd += (events[i].second ? "true" : "false");
        cmd += ",\"key\":{\"type\":\"qcode\",\"data\":\"" + events[i].first + "\"}}}";
    }
    cmd += "]}}";
    return cmd;
}

QmpUnixClient::QmpUnixClient(std::string socket_path) : socket_path_(std::move(socket_path)) {
    if (socket_path_.empty()) {
        // WSM_QMP_SOCKET (dev aid): drive another VM, e.g. a test copy, with the same tools.
        const std::string env = platform::env("WSM_QMP_SOCKET");
        socket_path_ = !env.empty() ? env : resolve_wsm_root() + np("\\runtime\\reims-ctl\\vms\\wsm-default\\qmp.sock");
    }
}

bool QmpUnixClient::execute(const std::string& json_cmd, std::string& response, uint32_t timeout_ms) const {
    QmpUnixConn conn;
    if (!conn.open(socket_path_, timeout_ms)) return false;
    return conn.command(json_cmd, response);
}

bool QmpUnixClient::capture_screendump_ppm(const std::string& out_ppm_path, std::string& err) const {
    std::string escaped;
    for (char c : out_ppm_path) {
        if (c == '\\') escaped += "/";
        else escaped.push_back(c);
    }
    std::string resp;
    std::string cmd = "{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"" + escaped + "\",\"device\":\"gfx\",\"head\":0,\"format\":\"ppm\"}}";
    if (!execute(cmd, resp, 5000)) {
        err = resp.empty() ? "QMP AF_UNIX screendump failed" : resp;
        return false;
    }
    return true;
}

bool QmpUnixClient::send_mouse_click(int32_t abs_x_32k, int32_t abs_y_32k, const std::string& button) const {
    QmpUnixConn conn;
    if (!conn.open(socket_path_, 2000)) return false;
    std::string resp;
    // Nudge slightly before landing on the target so macOS WindowServer always sees a fresh
    // mouseMoved / hover event even when retrying a click at the exact same coordinates.
    const int32_t pre_x = abs_x_32k >= 64 ? abs_x_32k - 64 : abs_x_32k + 64;
    std::ostringstream pre_cmd, move_cmd;
    pre_cmd << "{\"execute\":\"input-send-event\",\"arguments\":{\"device\":\"gfx\",\"head\":0,\"events\":["
            << "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" << pre_x << "}},"
            << "{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" << abs_y_32k << "}}"
            << "]}}";
    conn.command(pre_cmd.str(), resp);
    platform::sleep_ms(30);
    move_cmd << "{\"execute\":\"input-send-event\",\"arguments\":{\"device\":\"gfx\",\"head\":0,\"events\":["
             << "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" << abs_x_32k << "}},"
             << "{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" << abs_y_32k << "}}"
             << "]}}";
    if (!conn.command(move_cmd.str(), resp)) return false;
    // Give QEMU usb-tablet (10 ms HID poll) and macOS WindowServer time to settle pointer focus
    // before pressing the button, and hold long enough not to be dropped under first-login load.
    platform::sleep_ms(80);

    std::string down = "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"" + button + "\"}}]}}";
    std::string up   = "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"" + button + "\"}}]}}";
    if (!conn.command(down, resp)) return false;
    platform::sleep_ms(80);
    if (conn.command(up, resp)) return true;
    conn.command(up, resp); // best effort: avoid stuck mouse button
    return false;
}

bool QmpUnixClient::send_key_qcode(const std::string& qcode) const {
    return send_key_combo({qcode}, 30);
}

bool QmpUnixClient::send_key_combo(const std::vector<std::string>& qcodes, uint32_t hold_ms) const {
    if (qcodes.empty()) return true;
    QmpUnixConn conn;
    if (!conn.open(socket_path_, 2000)) return false;

    std::vector<std::pair<std::string, bool>> down_ev, up_ev;
    down_ev.reserve(qcodes.size());
    up_ev.reserve(qcodes.size());
    for (const auto& q : qcodes) down_ev.emplace_back(q, true);
    for (auto it = qcodes.rbegin(); it != qcodes.rend(); ++it) up_ev.emplace_back(*it, false);

    std::string resp;
    if (!conn.command(build_input_key_event_cmd(down_ev), resp)) {
        conn.command(build_input_key_event_cmd(up_ev), resp);
        return false;
    }
    if (hold_ms > 0) platform::sleep_ms(hold_ms);
    if (conn.command(build_input_key_event_cmd(up_ev), resp)) return true;
    conn.command(build_input_key_event_cmd(up_ev), resp); // best effort: avoid stuck modifiers
    return false;
}

bool QmpUnixClient::type_ascii_text(const std::string& text, uint32_t hold_ms, uint32_t gap_ms) const {
    if (text.empty()) return true;
#ifdef _WIN32
    // Sleep() rounds up to the 15.6 ms system tick (a 20 ms hold took 31 ms, a 45 ms gap 47 ms:
    // ~80 ms a character, minutes for a setup script). A high-resolution timer waits what was
    // asked, so the pacing below can sit just above usb-kbd's 10 ms poll interval.
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    struct TimerGuard { HANDLE h; ~TimerGuard() { if (h) CloseHandle(h); } } timer_guard{timer};
    auto sleep_ms = [timer](DWORD ms) {
        LARGE_INTEGER due{}; due.QuadPart = -static_cast<LONGLONG>(ms) * 10000;
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, ms + 50);
        else ::Sleep(ms);
    };
#else
    const auto sleep_ms = [](uint32_t ms) { platform::sleep_ms(ms); };
#endif
    QmpUnixConn conn;
    if (!conn.open(socket_path_, 2000)) return false;

    std::string resp;
    auto send_single = [&](const std::string& qcode, bool down) -> bool {
        return conn.command(build_input_key_event_cmd({{qcode, down}}), resp);
    };

    // Release any modifier left stuck by an earlier shortcut or failed typing attempt.
    if (!conn.command(build_input_key_event_cmd({
            {"shift", false}, {"shift_r", false},
            {"ctrl", false}, {"ctrl_r", false},
            {"meta_l", false}, {"meta_r", false}}), resp)) {
        return false;
    }
    if (hold_ms > 0) sleep_ms(15);

    // Use explicit input-send-event down/up over one connection (rather than send-key's
    // async hold-time timer) and pace below usb-kbd's 10 ms HID poll interval so its
    // 16-entry queue never overflows and drops key-up / shift-up events under WHPX jitter.
    bool shift_held = false;
    for (char c : text) {
        QmpKeySpec spec{};
        if (!ascii_to_qmp_key(c, spec)) {
            if (shift_held) send_single("shift", false);
            return false;
        }
        if (spec.shift != shift_held) {
            if (!send_single("shift", spec.shift)) {
                send_single("shift", false);
                return false;
            }
            shift_held = spec.shift;
            if (hold_ms > 0) sleep_ms(hold_ms);
        }
        if (!send_single(spec.qcode, true)) {
            send_single(spec.qcode, false);
            if (shift_held) send_single("shift", false);
            return false;
        }
        if (hold_ms > 0) sleep_ms(hold_ms);
        if (!send_single(spec.qcode, false)) {
            send_single(spec.qcode, false);
            if (shift_held) send_single("shift", false);
            return false;
        }
        if (gap_ms > 0) sleep_ms(gap_ms);
    }
    if (shift_held) {
        if (!send_single("shift", false)) { send_single("shift", false); return false; }
        if (gap_ms > 0) sleep_ms(gap_ms);
    }
    return true;
}

bool ppm_file_to_bmp_bytes(const std::string& ppm_path, std::vector<uint8_t>& out_bmp) {
    std::ifstream f(ppm_path, std::ios::binary);
    if (!f) return false;

    std::string magic;
    int width = 0, height = 0, maxval = 0;
    f >> magic >> width >> height >> maxval;
    if (magic != "P6" || width <= 0 || height <= 0 || width > 4096 || height > 4096 || maxval != 255) {
        return false;
    }
    f.get(); // consume single whitespace byte after maxval

    size_t rgb_size = static_cast<size_t>(width) * static_cast<size_t>(height) * 3u;
    std::vector<uint8_t> rgb(rgb_size);
    f.read(reinterpret_cast<char*>(rgb.data()), static_cast<std::streamsize>(rgb_size));
    if (!f) return false;

    // Downsample 2x if > 1280px wide for snappy embedded UI streaming over localhost
    int out_w = (width > 1280) ? width / 2 : width;
    int out_h = (width > 1280) ? height / 2 : height;
    int step = (width > 1280) ? 2 : 1;

    uint32_t row_stride = static_cast<uint32_t>((out_w * 3 + 3) & ~3);
    uint32_t img_size = row_stride * static_cast<uint32_t>(out_h);
    uint32_t file_size = 54u + img_size;

    out_bmp.assign(file_size, 0);
    out_bmp[0] = 'B'; out_bmp[1] = 'M';
    std::memcpy(&out_bmp[2], &file_size, 4);
    uint32_t off = 54;
    std::memcpy(&out_bmp[10], &off, 4);
    uint32_t hdr_sz = 40;
    std::memcpy(&out_bmp[14], &hdr_sz, 4);
    int32_t bw = out_w;
    int32_t bh = -out_h; // top-down BMP
    std::memcpy(&out_bmp[18], &bw, 4);
    std::memcpy(&out_bmp[22], &bh, 4);
    uint16_t planes = 1, bpp = 24;
    std::memcpy(&out_bmp[26], &planes, 2);
    std::memcpy(&out_bmp[28], &bpp, 2);
    std::memcpy(&out_bmp[34], &img_size, 4);

    for (int y = 0; y < out_h; ++y) {
        uint8_t* dst = &out_bmp[54u + static_cast<size_t>(y) * row_stride];
        const uint8_t* src_row = &rgb[static_cast<size_t>(y * step) * width * 3u];
        for (int x = 0; x < out_w; ++x) {
            const uint8_t* px = src_row + static_cast<size_t>(x * step) * 3u;
            dst[x * 3 + 0] = px[2]; // B
            dst[x * 3 + 1] = px[1]; // G
            dst[x * 3 + 2] = px[0]; // R
        }
    }
    return true;
}


// ---------------------------------------------------------------- QmpSession

namespace {
int64_t qmp_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

QmpSession::QmpSession(std::string own_socket, std::string fallback_socket)
    : own_(std::move(own_socket)), fallback_(std::move(fallback_socket)), mu_(new std::mutex) {}

QmpSession::~QmpSession() {
    close();
    delete static_cast<std::mutex*>(mu_);
}

void QmpSession::close() {
    std::lock_guard<std::mutex> lk(*static_cast<std::mutex*>(mu_));
    if (sock_ != ~static_cast<uintptr_t>(0)) platform::close_socket(static_cast<platform::Socket>(sock_));
    sock_ = ~static_cast<uintptr_t>(0);
    buf_.clear();
}

bool QmpSession::read_line_locked(std::string& line) {
    for (;;) {
        size_t nl = buf_.find('\n');
        if (nl != std::string::npos) {
            line = buf_.substr(0, nl);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            buf_.erase(0, nl + 1);
            return true;
        }
        char tmp[8192];
        const long n = platform::recv_some(static_cast<platform::Socket>(sock_), tmp, sizeof(tmp));
        if (n <= 0) return false;
        buf_.append(tmp, static_cast<size_t>(n));
        if (buf_.size() > (1u << 20)) return false;
    }
}

bool QmpSession::connect_locked(uint32_t timeout_ms) {
    if (sock_ != ~static_cast<uintptr_t>(0)) return true;
    if (own_.empty() || qmp_now_ms() < retry_after_ms_) return false;
    const platform::Socket s = platform::connect_unix(own_, timeout_ms);
    if (s == platform::kInvalidSocket) {
        retry_after_ms_ = qmp_now_ms() + 2000;   // not there (older runtime profile, or stopped)
        return false;
    }
    sock_ = static_cast<uintptr_t>(s);
    buf_.clear();
    std::string line;
    const char* caps = "{\"execute\":\"qmp_capabilities\"}\n";
    if (!read_line_locked(line) || !platform::send_all(s, caps, std::strlen(caps))) {
        platform::close_socket(s); sock_ = ~static_cast<uintptr_t>(0); return false;
    }
    while (read_line_locked(line)) {
        if (line.find("\"return\"") != std::string::npos) return true;
        if (line.find("\"error\"") != std::string::npos) break;
    }
    platform::close_socket(s);
    sock_ = ~static_cast<uintptr_t>(0);
    return false;
}

bool QmpSession::execute(const std::string& json_cmd, std::string& response, uint32_t timeout_ms) {
    {
        std::lock_guard<std::mutex> lk(*static_cast<std::mutex*>(mu_));
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!connect_locked(timeout_ms)) break;
            platform::set_recv_timeout(static_cast<platform::Socket>(sock_), timeout_ms);
            std::string payload = json_cmd + "\n";
            bool sent = platform::send_all(static_cast<platform::Socket>(sock_), payload.data(), payload.size());
            std::string line;
            // Skip asynchronous events ({"event": ...}) until this command's reply.
            while (sent && read_line_locked(line)) {
                if (line.find("\"return\"") != std::string::npos || line.find("\"error\"") != std::string::npos) {
                    response = line;
                    return line.find("\"return\"") != std::string::npos;
                }
            }
            // Dropped (QEMU restarted, paused too long, timeout): reconnect once.
            platform::close_socket(static_cast<platform::Socket>(sock_));
            sock_ = ~static_cast<uintptr_t>(0);
            buf_.clear();
        }
    }
    return QmpUnixClient(fallback_).execute(json_cmd, response, timeout_ms);
}

bool QmpSession::capture_screendump_ppm(const std::string& out_ppm_path, std::string& err) {
    std::string escaped;
    for (char c : out_ppm_path) escaped.push_back(c == '\\' ? '/' : c);
    std::string resp;
    if (!execute("{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"" + escaped +
                 "\",\"device\":\"gfx\",\"head\":0,\"format\":\"ppm\"}}", resp, 5000)) {
        err = resp.empty() ? "QMP screendump failed" : resp;
        return false;
    }
    return true;
}

} // namespace wsm::core
