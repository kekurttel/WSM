#pragma once
// How WSM's own programs (wsm, wsmlaunch) reach wsmd on a Linux host: starting it, and its HTTP API.
#include "wsm/platform/dirs.hpp"
#include "wsm/platform/process.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"
#include "wsm/service_port.hpp"
#include "wsm/updater.hpp"

#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace wsm::client {

struct Answer {
    int status = 0;        // 0 when wsmd gave no answer
    std::string body;
    explicit operator bool() const { return status != 0; }
};

inline Answer request(const std::string& method, const std::string& path, const std::string& body = {}, uint32_t timeout_ms = 10000,
                      const std::string& header = {}) {
    Answer a;
    const platform::Socket s = platform::connect_loopback(runtime::service_port(), timeout_ms);
    if (s == platform::kInvalidSocket) return a;
    const std::string text = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + header +
                             "Content-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    std::string got;
    if (platform::send_all(s, text.data(), text.size())) {
        char buf[4096];
        for (long n; (n = platform::recv_some(s, buf, sizeof(buf))) > 0;) got.append(buf, static_cast<size_t>(n));
    }
    platform::close_socket(s);
    const auto end = got.find("\r\n\r\n");
    if (end == std::string::npos || got.rfind("HTTP/1.", 0) != 0) return a;
    a.status = std::atoi(got.c_str() + 9);
    a.body = got.substr(end + 4);
    return a;
}

// A string, number or true/false of a flat JSON answer.
inline std::string json_text(const std::string& json, const std::string& key) {
    const std::string name = "\"" + key + "\":";
    size_t p = json.find(name);
    if (p == std::string::npos || (p = json.find_first_not_of(' ', p + name.size())) == std::string::npos) return {};
    if (json[p] != '"') return json.substr(p, json.find_first_of(",}]", p) - p);
    std::string out;
    for (++p; p < json.size() && json[p] != '"'; ++p) {
        if (json[p] != '\\' || p + 1 >= json.size()) { out += json[p]; continue; }
        const char c = json[++p];
        if (c == 'n') out += '\n';
        else if (c == 't') out += '\t';
        else if (c == 'r' || c == 'b' || c == 'f') continue;
        else if (c == 'u' && p + 4 < json.size()) {   // wsmd escapes control characters only
            const long code = std::strtol(json.substr(p + 1, 4).c_str(), nullptr, 16);
            if (code > 0 && code < 128) out += static_cast<char>(code);
            p += 4;
        } else out += c;
    }
    return out;
}
inline bool json_true(const std::string& json, const std::string& key) { return json_text(json, key) == "true"; }
inline double json_number(const std::string& json, const std::string& key) { return std::strtod(json_text(json, key).c_str(), nullptr); }

inline std::string systemctl(std::vector<std::string> args, int* code = nullptr) {
    platform::RunOptions o;
    o.spawn.argv = {"systemctl", "--user"};
    o.spawn.argv.insert(o.spawn.argv.end(), args.begin(), args.end());
    o.timeout_ms = 60000;
    const auto r = platform::run(o);
    if (code) *code = r.started && !r.timed_out ? r.code : -1;
    return r.output;
}

// Whether wsm.service is there for this user. Not for a WSM told to use another folder or port: the
// service would know nothing of either.
inline bool has_unit() {
    if (!platform::env("WSM_PORT").empty() || !platform::env("WSM_ROOT").empty()) return false;
    int code = 0;
    return systemctl({"show", "-p", "LoadState", "--value", "wsm.service"}, &code) == "loaded\n" && code == 0;
}

// Makes sure wsmd runs; `error` is for the user.
inline bool ensure_service(std::string& error) {
    if (runtime::service_listening()) return true;
    platform::Process direct;
    bool started = false;
    if (has_unit()) {
        // wsmd shows windows, and systemd's user manager only knows the display when someone told it.
        std::vector<std::string> import = {"import-environment"};
        for (const char* v : {"WAYLAND_DISPLAY", "DISPLAY", "XAUTHORITY", "XDG_CURRENT_DESKTOP", "XDG_SESSION_TYPE", "HYPRLAND_INSTANCE_SIGNATURE"})
            if (!platform::env(v).empty()) import.push_back(v);
        if (import.size() > 1) systemctl(import);
        int code = 0;
        systemctl({"start", "wsm.service"}, &code);
        started = code == 0;
    }
    if (!started) {
        platform::SpawnOptions o;
        // An AppImage's files are gone when this program ends: wsmd gets a mount of its own.
        if (const auto image = runtime::running_appimage(); !image.empty()) o.argv = {image.string(), "wsmd"};
        else o.argv = {(platform::executable_path().parent_path() / "wsmd").string()};
        o.cwd = "/";
        o.owned = false;
        o.die_with_parent = false;
        o.new_session = true;
        direct = platform::Process::spawn(o, &error);
        if (!direct) { error = "WSM's service couldn't start (" + error + ")."; return false; }
    }
    for (int i = 0; i < 150; ++i) {
        if (runtime::service_listening()) return true;
        if (direct && !direct.running()) break;
        platform::sleep_ms(100);
    }
    if (runtime::service_listening()) return true;
    error = runtime::port_conflict_message();
    if (error.empty()) error = "WSM's service couldn't start. Its log is wsm.log in WSM's logs folder; \"wsm doctor\" checks this PC.";
    return false;
}

} // namespace wsm::client
