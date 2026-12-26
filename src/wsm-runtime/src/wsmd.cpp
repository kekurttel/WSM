#include "wsm/child_processes.hpp"
#include "wsm/event_log.hpp"
#include "wsm/tray_icon.hpp"
#include "wsm/process_identity.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/vm_manager.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/compositor.hpp"
#include "wsm/services.hpp"
#include "wsm/app_registry.hpp"
#include "wsm/guest_bridge.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/protocol.hpp"
#include "wsm/provisioner.hpp"
#include "wsm/webdav_server.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/window_streamer.hpp"
#include "wsm/app_installer.hpp"
#include "wsm/diagnostic_output.hpp"
#include "wsm/reims_registry.hpp"
#include "wsm/usb_bridge.hpp"
#include "wsm/runtime_storage.hpp"
#include "wsm/runtime_idle.hpp"
#include "wsm/updater.hpp"
#include "wsm/version.hpp"
#include "wsm/vm_guest_detect.hpp"
#include "wsm/macos27.hpp"
#include "wsm/macos27_build_runner.hpp"
#include "wsm/setup_messages.hpp"
#include "wsm/graphics_fallback.hpp"
#include "wsm/host_checks.hpp"
#include "wsm/drive_kind.hpp"
#include "wsm/platform/path.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"

#ifdef _WIN32
#include <shobjidl.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winioctl.h>
#include <intrin.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <dbghelp.h>
#else
#include "wsm/platform/dialogs.hpp"
#include "wsm/platform/dirs.hpp"
#include "wsm/platform/display.hpp"
#include "wsm/platform/hypervisor.hpp"
#include "wsm/platform/process.hpp"

#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "wsm/service_port.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstring>
#include <ctime>
#include <random>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comdlg32.lib")
#endif

using wsm::platform::np;
using wsm::platform::sleep_ms;
using wsm::platform::tick_ms;
using wsm::platform::Socket;

#ifndef _WIN32
// linux/wsmd_*.cpp
namespace wsm::daemon {
void install_crash_handler(const std::string& root);
std::string cpu_text();
std::string host_text();                       // system.txt's lines about this PC and its desktop
void stop_on_signals(std::atomic<bool>& running);
void notify_service(const std::string& state);   // systemd's sd_notify
bool session_ending();                         // the PC or the login session is going down
bool on_shutdown(std::function<void()> closing);
bool start_with_session(bool enabled);
void open_beside(const char* program, std::vector<std::string> args = {});
} // namespace wsm::daemon
#endif

namespace {

// Settings > macOS 27: whether this runtime is macOS 27 with macOS 26 still on its disk, and the
// removal of 26 (macos27.hpp). One job at a time; its last result is kept in
// runtime\config\macos27.json so Settings shows it after a restart of WSM too.
struct Macos27Job {
    std::mutex m;
    bool busy = false;
    std::string phase;   // "checking" or "removing" while busy
};
Macos27Job& macos27_job() { static Macos27Job j; return j; }

// One restore point being made, put back or deleted at a time, in the background: where the drive
// can't clone files a copy takes minutes.
struct RestorePointJob {
    std::mutex m;
    bool busy = false;
    std::string action, name, error;   // the last one's; error is empty when it worked
};
RestorePointJob& restore_point_job() { static RestorePointJob j; return j; }

std::string json_escape_str(const std::string& s);

std::string macos27_report_json(bool is27, const std::string& version, const wsm::runtime::Remove26Report& r,
                                bool applied, bool recovery_file) {
    std::ostringstream o;
    o << "{\"checked\":true,\"macos27\":" << (is27 ? "true" : "false")
      << ",\"version\":\"" << json_escape_str(version) << "\""
      << ",\"has26\":" << (is27 && r.ok && !r.nothing && !applied ? "true" : "false")
      << ",\"frees_mb\":" << r.frees_mb
      << ",\"removed\":" << (applied && r.ok && !r.nothing ? "true" : "false")
      << ",\"recovery_kept\":" << (r.recovery_kept ? "true" : "false")
      << ",\"recovery_file\":" << (recovery_file ? "true" : "false")
      << ",\"error\":\"" << json_escape_str(r.error) << "\"}";
    return o.str();
}

std::string read_file_text(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string read_full_http_request(Socket client) {
    wsm::platform::set_recv_timeout(client, 2000);

    std::string req;
    char buf[4096];
    size_t header_end = std::string::npos;
    size_t content_length = 0;

    while (req.size() < 262144) {
        const long n = wsm::platform::recv_some(client, buf, sizeof(buf));
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));

        if (header_end == std::string::npos) {
            header_end = req.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                // Case-insensitive search for Content-Length
                std::string lower = req.substr(0, header_end);
                for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                auto cl_pos = lower.find("content-length:");
                if (cl_pos != std::string::npos) {
                    size_t val_start = cl_pos + 15;
                    while (val_start < lower.size() && (lower[val_start] == ' ' || lower[val_start] == '\t')) ++val_start;
                    content_length = static_cast<size_t>(std::strtoull(lower.c_str() + val_start, nullptr, 10));
                }
            }
        }
        if (header_end != std::string::npos) {
            size_t body_have = req.size() - (header_end + 4);
            if (body_have >= content_length) break;
        }
    }
    return req;
}

#ifdef _WIN32
std::string pick_macos_file_dialog() {
    std::string out;
    // Run GetOpenFileNameW on a dedicated STA thread so it never deadlocks wsmd's MTA thread
    std::thread sta_dlg([&]() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t file_buf[MAX_PATH * 4] = {};
        HWND owner = FindWindowW(L"WsmNativeManagerWindow", nullptr);
        if (owner) SetForegroundWindow(owner);
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = owner;
        ofn.lpstrFilter = L"macOS Apps & Installers (*.dmg;*.pkg;*.zip;*.gz;*.tgz;*.mpkg)\0*.dmg;*.pkg;*.zip;*.gz;*.tgz;*.mpkg\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = file_buf;
        ofn.nMaxFile = MAX_PATH * 4;
        ofn.lpstrTitle = L"Select a macOS Application (.dmg, .pkg, .zip)";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn)) {
            int len = WideCharToMultiByte(CP_UTF8, 0, file_buf, -1, nullptr, 0, nullptr, nullptr);
            if (len > 1) {
                out.resize(static_cast<size_t>(len - 1));
                WideCharToMultiByte(CP_UTF8, 0, file_buf, -1, out.data(), len, nullptr, nullptr);
            }
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    });
    sta_dlg.join();
    return out;
}
#else
std::string pick_macos_file_dialog() {
    return wsm::platform::pick_file("Select a macOS Application (.dmg, .pkg, .zip)",
                                    {{"macOS Apps & Installers", {"*.dmg", "*.pkg", "*.zip", "*.gz", "*.tgz", "*.mpkg"}}, {"All Files", {"*"}}});
}
#endif

std::string extract_http_body(const std::string& req) {
    auto pos = req.find("\r\n\r\n");
    if (pos == std::string::npos) return {};
    return req.substr(pos + 4);
}

#ifdef _WIN32
std::string pick_storage_folder(const wchar_t* title = L"Choose a drive or folder for the macOS runtime") {
    std::string result;
    std::thread dialog([&] {
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IFileOpenDialog* picker = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
            picker->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR);
            picker->SetTitle(title);
            if (SUCCEEDED(picker->Show(FindWindowW(L"WsmNativeManagerWindow", nullptr)))) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(picker->GetResult(&item))) {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                        const int count = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
                        std::vector<char> utf8(count);
                        WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8.data(), count, nullptr, nullptr);
                        result = utf8.data(); CoTaskMemFree(path);
                    }
                    item->Release();
                }
            }
            picker->Release();
        }
        if (SUCCEEDED(initialized)) CoUninitialize();
    });
    dialog.join(); return result;
}

// Setup > "Use an installer I already have…" (#191): a macOS-*-offline-installer.img made by
// WSM or reims-ctl earlier, on this PC or another one.
std::string pick_installer_file() {
    std::string result;
    std::thread dialog([&] {
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IFileOpenDialog* picker = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
            const COMDLG_FILTERSPEC types[] = {{L"macOS offline installer (*-offline-installer.img)", L"*-offline-installer.img"},
                                               {L"Disk images (*.img)", L"*.img"}};
            picker->SetFileTypes(2, types);
            picker->SetOptions(FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_NOCHANGEDIR);
            picker->SetTitle(L"Choose a macOS offline installer");
            if (SUCCEEDED(picker->Show(FindWindowW(L"WsmNativeManagerWindow", nullptr)))) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(picker->GetResult(&item))) {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                        const int count = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
                        std::vector<char> utf8(count);
                        WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8.data(), count, nullptr, nullptr);
                        result = utf8.data(); CoTaskMemFree(path);
                    }
                    item->Release();
                }
            }
            picker->Release();
        }
        if (SUCCEEDED(initialized)) CoUninitialize();
    });
    dialog.join(); return result;
}
#else
std::string pick_storage_folder(const char* title = "Choose a drive or folder for the macOS runtime") {
    return wsm::platform::pick_folder(title);
}

// Setup > "Use an installer I already have…": the installer image the user made or got.
std::string pick_installer_file() {
    return wsm::platform::pick_file("Choose a macOS offline installer",
                                    {{"macOS offline installer", {"*-offline-installer.img"}}, {"Disk images", {"*.img"}}});
}
#endif

std::atomic<bool> g_running{true};

// Which host this is, for the pages' texts.
#ifdef _WIN32
constexpr const char* kPlatform = "windows";
constexpr const char* kMacPath = "~/Windows";   // where macOS shows this PC's files
constexpr const char* kShareOffAnswer = "{\"ok\":false,\"error\":\"Turn on Windows drives in macOS first.\"}";
#else
constexpr const char* kPlatform = "linux";
constexpr const char* kMacPath = "~/Linux";
constexpr const char* kShareOffAnswer = "{\"ok\":false,\"error\":\"Turn on this PC's files in macOS first.\"}";
#endif

#ifdef _WIN32
BOOL WINAPI console_ctrl_handler(DWORD) {
    g_running.store(false);
    return TRUE;
}

// wsmd.exe started by itself from Explorer: an old taskbar pin of a Mac window (before those windows carried
// a relaunch command) or a double click. Its console window must not stay on screen (#202). When the service
// already runs, show WSM instead and end; otherwise hide the console and run as usual. Started from a
// terminal (more than one process on the console) or by WSM's launchers (no visible console), nothing changes.
bool started_alone_from_explorer() {
    HWND console = GetConsoleWindow();
    DWORD ids[4]{};
    return console && IsWindowVisible(console) && GetConsoleProcessList(ids, 4) == 1;
}
#endif

// Value of an HTTP request header (case-insensitive name), or "" when absent.
std::string http_header(const std::string& req, const std::string& name) {
    size_t end = req.find("\r\n\r\n");
    std::string head = req.substr(0, end);
    std::string lname = name;
    for (char& c : lname) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    size_t pos = head.find("\r\n");
    while (pos != std::string::npos) {
        size_t start = pos + 2, next = head.find("\r\n", start);
        std::string line = head.substr(start, next == std::string::npos ? std::string::npos : next - start);
        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string key = line.substr(0, colon);
            for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (key == lname) {
                size_t v = line.find_first_not_of(" \t", colon + 1);
                if (v == std::string::npos) return {};
                size_t ve = line.find_last_not_of(" \t");
                return line.substr(v, ve - v + 1);
            }
        }
        pos = next;
    }
    return {};
}

// Equal but for the case of ASCII letters.
bool same_text(const std::string& a, const std::string& b) {
#ifdef _WIN32
    return _stricmp(a.c_str(), b.c_str()) == 0;
#else
    return strcasecmp(a.c_str(), b.c_str()) == 0;
#endif
}

// Only WSM's own pages (served from this port) and WSM's own programs may use the API.
// Web pages on other sites are refused: the browser marks their requests with Origin /
// Sec-Fetch-Site, and DNS-rebinding pages arrive with a foreign Host header.
bool request_allowed(const std::string& req) {
    static const std::string port = ":" + std::to_string(wsm::runtime::service_port());
    static const std::string hosts[] = {"127.0.0.1", "127.0.0.1" + port, "localhost", "localhost" + port};
    static const std::string origins[] = {"http://127.0.0.1" + port, "http://localhost" + port};
    std::string host = http_header(req, "Host");
    bool host_ok = false;
    for (const auto& h : hosts) host_ok = host_ok || same_text(host, h);
    if (!host_ok) return false;
    std::string origin = http_header(req, "Origin");
    if (!origin.empty()) {
        bool origin_ok = false;
        for (const auto& o : origins) origin_ok = origin_ok || same_text(origin, o);
        if (!origin_ok) return false;
    }
    std::string site = http_header(req, "Sec-Fetch-Site");
    if (!site.empty() && site != "same-origin" && site != "none") return false;
    return true;
}

// The strings of the array `key` in a flat JSON object, their escapes undone.
std::vector<std::string> json_strings_of(const std::string& json, const std::string& key) {
    std::vector<std::string> out;
    size_t i = json.find("\"" + key + "\"");
    if (i == std::string::npos || (i = json.find('[', i)) == std::string::npos) return out;
    for (++i; i < json.size() && json[i] != ']'; ++i) {
        if (json[i] != '"') continue;
        std::string s;
        for (++i; i < json.size() && json[i] != '"'; ++i) {
            if (json[i] != '\\' || i + 1 >= json.size()) { s += json[i]; continue; }
            const char c = json[++i];
            if (c == 'n') s += '\n';
            else if (c == 't') s += '\t';
            else if (c == 'r') s += '\r';
            else if (c == 'u' && i + 4 < json.size()) {   // the engine writes only controls so
                s += static_cast<char>(std::strtoul(json.substr(i + 1, 4).c_str(), nullptr, 16));
                i += 4;
            } else s += c;
        }
        out.push_back(std::move(s));
    }
    return out;
}

std::string http_response(int code, const std::string& status, const std::string& body,
                          const std::string& content_type = "application/json") {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << status << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << body;
    return oss.str();
}

std::string url_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        // A bad escape ("%zz") stays as it is: std::stoi would throw, and nothing catches it here.
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16))); i += 2;
        }
        else if (s[i] == '+') out.push_back(' ');
        else out.push_back(s[i]);
    }
    return out;
}

// The app's icon as PNG: the PNG payload stored inside the .ico written at import time.
std::string icon_png_cached(const std::string& root, const wsm::runtime::AppBundleInfo& info) {
    std::string ico = root + np("\\runtime\\apps\\icons\\") + info.id + ".ico";
    if (!std::filesystem::exists(ico) && !info.icon_path.empty())
        wsm::runtime::convert_icns_to_ico(info.icon_path, ico);
    std::string d;
    {   // closed before it may be replaced below: an open file can't be renamed over
        std::ifstream f(ico, std::ios::binary);
        if (f) d.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    auto p = d.find("\x89PNG");
    const bool placeholder = p == std::string::npos || d.size() - p < wsm::runtime::kPlaceholderIconBytes;
    if (placeholder) {
        // Books' empty AppIcon.icns (#252): the icon macOS draws for it, from the System Apps
        // folder's set, also replaces the .ico that the Start menu and the taskbar show.
        const std::string sys = root + np("\\runtime\\apps\\icons\\system\\") + info.id + ".png";
        std::error_code ec;
        if (std::filesystem::file_size(sys, ec) >= wsm::runtime::kPlaceholderIconBytes && !ec &&
            wsm::runtime::png_to_ico(sys, ico)) {
            std::ifstream g(sys, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(g)), std::istreambuf_iterator<char>());
        }
    }
    if (p != std::string::npos && d.size() - p > 64) return d.substr(p);
    // Apps added from the guest keep the guest's PNG as their icon_path: with no .ico (it failed
    // to write, or was removed) the icon was a 404 and the tile showed a letter.
    const auto ext = std::filesystem::path(info.icon_path).extension().string();
    if (same_text(ext, ".png")) {
        std::ifstream g(info.icon_path, std::ios::binary);
        std::string png((std::istreambuf_iterator<char>(g)), std::istreambuf_iterator<char>());
        if (png.size() > 64 && png.compare(1, 3, "PNG") == 0) return png;
    }
    return {};
}

// Collects logs to the actual Desktop (which can be redirected to OneDrive), with fallbacks.
// ---- When wsmd itself fails: a line in logs\wsm.log and a small dump (Linux: a backtrace) in logs, instead of a
// window that only stopped answering.
std::string g_crash_root;

#ifdef _WIN32
LONG WINAPI log_crash(EXCEPTION_POINTERS* info) {
    static std::atomic<bool> once{false};
    if (once.exchange(true) || g_crash_root.empty()) return EXCEPTION_CONTINUE_SEARCH;
    const auto* rec = info ? info->ExceptionRecord : nullptr;
    char text[256] = "wsmd crashed";
    if (rec) {
        HMODULE module = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(rec->ExceptionAddress), &module))
            GetModuleFileNameA(module, name, MAX_PATH);
        const char* base = strrchr(name, '\\');
        snprintf(text, sizeof(text), "wsmd crashed: exception 0x%08lX in %s+0x%llX", rec->ExceptionCode, base ? base + 1 : name,
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(rec->ExceptionAddress) - reinterpret_cast<uintptr_t>(module)));
    }
    const std::string dump = g_crash_root + "\\logs\\wsmd-crash-" + wsm::core::log_timestamp().substr(0, 10) + ".dmp";
    HANDLE f = CreateFileA(dump.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei{GetCurrentThreadId(), info, FALSE};
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, MiniDumpNormal, info ? &mei : nullptr, nullptr, nullptr);
        CloseHandle(f);
    }
    wsm::core::log_event(g_crash_root, wsm::core::LogLevel::Error, "wsm", std::string(text) + " (dump: logs\\" +
                         dump.substr(dump.rfind('\\') + 1) + ")");
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

void install_crash_logging(const std::string& root) {
    g_crash_root = root;
#ifdef _WIN32
    SetUnhandledExceptionFilter(log_crash);
#else
    wsm::daemon::install_crash_handler(root);
#endif
    std::set_terminate([] {
        std::string what = "unknown";
        try { if (auto e = std::current_exception()) std::rethrow_exception(e); }
        catch (const std::exception& ex) { what = ex.what(); } catch (...) {}
        wsm::core::log_event(g_crash_root, wsm::core::LogLevel::Error, "wsm", "wsmd stopped on an unhandled error: " + what);
        std::abort();
    });
}

// ---- What WSM runs on, for logs\wsm.log, logs\system.txt and diagnostic reports.

#ifdef _WIN32
std::string reg_text(HKEY base, const char* key, const char* value) {
    char buf[256] = {};
    DWORD size = sizeof(buf) - 1, type = 0;
    if (RegGetValueA(base, key, value, RRF_RT_REG_SZ | RRF_RT_REG_DWORD, &type, buf, &size) != ERROR_SUCCESS) return {};
    if (type == REG_DWORD) return std::to_string(*reinterpret_cast<DWORD*>(buf));
    return buf;
}

std::string cpu_text() {
    int regs[4]{}; char vendor[13]{}; char brand[49]{};
    __cpuid(regs, 0);
    std::memcpy(vendor, &regs[1], 4); std::memcpy(vendor + 4, &regs[3], 4); std::memcpy(vendor + 8, &regs[2], 4);
    __cpuid(regs, 0x80000000);
    if (static_cast<unsigned>(regs[0]) >= 0x80000004u)
        for (int i = 0; i < 3; ++i) { __cpuid(regs, 0x80000002 + i); std::memcpy(brand + i * 16, regs, 16); }
    std::string b = brand;
    while (!b.empty() && b.back() == ' ') b.pop_back();
    SYSTEM_INFO si{}; GetNativeSystemInfo(&si);
    return std::string(vendor) + " / " + b + " / " + std::to_string(si.dwNumberOfProcessors) + " logical processors";
}
#endif

// `key = value` of vm.toml's first such line, without quotes ("" when it has none).
std::string toml_line(const std::string& toml, const std::string& key) {
    std::istringstream in(toml);
    for (std::string line; std::getline(in, line);) {
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line.compare(first, key.size(), key) != 0) continue;
        auto eq = line.find('=', first + key.size());
        if (eq == std::string::npos || line.find_first_not_of(" \t", first + key.size()) != eq) continue;
        std::string v = line.substr(eq + 1);
        while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
        v.erase(0, v.find_first_not_of(" \t\""));
        if (!v.empty() && v.back() == '"') v.pop_back();
        return v;
    }
    return {};
}

std::string json_text(const std::string& json, const std::string& key) {
    const auto at = json.find("\"" + key + "\":");
    if (at == std::string::npos) return {};
    auto v = json.substr(at + key.size() + 3);
    if (!v.empty() && v[0] == '"') { v = v.substr(1); return v.substr(0, v.find('"')); }
    return v.substr(0, v.find_first_of(",}"));
}

std::string file_or(const std::string& path, const std::string& missing) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return missing;
    std::string t((std::istreambuf_iterator<char>(f)), {});
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.pop_back();
    return t;
}

std::string system_summary(const std::string& root) {
    namespace fs = std::filesystem;
    std::ostringstream r;
    r << "WSM " << wsm::kWsmVersion << " (built " << __DATE__ << " " << __TIME__ << ")\n";
    r << "WSM folder: " << root << "\n";
#ifdef _WIN32
    const char* nt = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    r << "Windows: " << reg_text(HKEY_LOCAL_MACHINE, nt, "ProductName") << " " << reg_text(HKEY_LOCAL_MACHINE, nt, "DisplayVersion")
      << ", build " << reg_text(HKEY_LOCAL_MACHINE, nt, "CurrentBuildNumber") << "." << reg_text(HKEY_LOCAL_MACHINE, nt, "UBR")
      << (wsm::core::host_is_arm64() ? ", ARM64" : ", x64") << "\n";
    const std::string outer_vm = wsm::runtime::windows_vm_product();
    r << "Windows in a virtual machine: " << (outer_vm.empty() ? "no" : outer_vm) << "\n";
    r << "CPU: " << cpu_text() << "\n";
    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms); GlobalMemoryStatusEx(&ms);
    r << "Memory: " << (ms.ullTotalPhys >> 20) << " MiB, " << (ms.ullAvailPhys >> 20) << " MiB free; commit "
      << (ms.ullAvailPageFile >> 20) << " of " << (ms.ullTotalPageFile >> 20) << " MiB available\n";
#else
    r << wsm::daemon::host_text();
#endif
    const auto gpu = wsm::core::probe_primary_gpu();
    char ids[32];
    snprintf(ids, sizeof(ids), "%04x:%04x", gpu.vendor_id, gpu.device_id);
    r << "GPU: " << (gpu.name.empty() ? "(none found)" : gpu.name) << " [" << ids << "], " << (gpu.dedicated_vram_bytes >> 20) << " MiB, "
      << (gpu.vulkan_supported ? "Vulkan " + std::to_string(gpu.vulkan_api_major) + "." + std::to_string(gpu.vulkan_api_minor) + "." +
                                 std::to_string(gpu.vulkan_api_patch) : std::string("no Vulkan"))
      << (gpu.vulkan_integrated ? ", integrated" : gpu.is_discrete ? ", discrete" : "") << "\n";
#ifdef _WIN32
    const auto whpx = wsm::core::probe_whpx(false);
    r << "Windows Hypervisor Platform: " << (whpx.dll_present ? "installed" : "missing") << ", hypervisor "
      << (whpx.hypervisor_present ? "running" : "not running") << (whpx.error_detail.empty() ? "" : " (" + whpx.error_detail + ")") << "\n";
#endif
    std::error_code ec;
    const fs::path storage = wsm::runtime::runtime_storage_path(root);
#ifdef _WIN32
    const std::string drive = storage.root_name().string();
    wchar_t volume[MAX_PATH + 1] = {}, format[MAX_PATH + 1] = {};
    std::string fmt = "?";
    if (GetVolumePathNameW(storage.c_str(), volume, MAX_PATH) &&
        GetVolumeInformationW(volume, nullptr, 0, nullptr, nullptr, nullptr, format, MAX_PATH)) fmt = fs::path(format).string();
    const auto space = fs::space(storage.has_relative_path() && fs::exists(storage, ec) ? storage : storage.root_path(), ec);
    const std::string kind = wsm::runtime::drive_kind(drive);
#else
    const auto volume = wsm::runtime::volume_of(storage.string());
    const std::string drive = volume.point, fmt = volume.type;
    const auto space = fs::space(drive, ec);
    const std::string kind = wsm::runtime::drive_of_volume(volume).kind;
#endif
    r << "Runtime storage: " << storage.string() << " (" << drive << " " << fmt << (kind.empty() ? "" : ", " + kind) << ", "
      << (ec ? std::string("?") : std::to_string(space.available >> 30)) << " GB free)\n";
    const std::string cfg = root + np("\\runtime\\config\\"), vmdir = root + np("\\runtime\\reims-ctl\\vms\\wsm-default");
    const std::string toml = file_or(vmdir + np("\\vm.toml"), "");
    const bool ready = fs::exists(cfg + "runtime-ready.json", ec);
    r << "Runtime: " << (toml.empty() ? "not created" : ready ? "set up" : "setup not finished")
      << (fs::exists(cfg + "setup-running", ec) ? ", setup running" : "") << "\n";
    if (!toml.empty()) {
        r << "  " << toml_line(toml, "cpus") << " CPUs, " << toml_line(toml, "memory_mib") << " MiB, graphics "
          << toml_line(toml, "graphics") << ", screen " << toml_line(toml, "resolution") << ", OpenCore "
          << toml_line(toml, "opencore") << " (" << toml_line(toml, "opencore_format") << "), SSH port " << toml_line(toml, "ssh_port")
          << ", disk " << toml_line(toml, "disk_controller") << "\n";
        const std::string m = file_or(cfg + "macos27.json", "");
        r << "  macOS: " << (m.empty() ? "version not checked yet" : json_text(m, "version"))
          << (json_text(m, "macos27") == "true" ? " (macOS 27, macOS 26 " + std::string(json_text(m, "has26") == "true" ? "kept" : "removed") + ")" : "")
          << (fs::exists(vmdir + np("\\macos26-active"), ec) ? ", started as macOS 26" : "") << "\n";
        const std::string b = file_or(cfg + "macos27-build.json", "");
        if (!b.empty()) r << "  macOS 27 build: " << json_text(b, "step") << " " << json_text(b, "state")
                          << (json_text(b, "error").empty() ? "" : ": " + json_text(b, "error")) << "\n";
        const std::string g = file_or(cfg + "graphics-fallback.json", "");
        if (!g.empty()) r << "  Compatible graphics chosen by WSM: " << json_text(g, "reason") << "\n";
        const std::string lost = file_or(cfg + "gpu-lost", "");
        if (!lost.empty()) r << "  GPU losses: " << lost.substr(0, 120) << "\n";
        const std::string apps = file_or(cfg + "apps.json", "");
        size_t count = 0;
        for (size_t at = 0; (at = apps.find("\"id\"", at)) != std::string::npos; ++at) ++count;
        r << "  Apps in WSM: " << count << "\n";
    }
    return r.str();
}

bool export_diagnostics(const std::string& root, std::string& out_path) {
    namespace fs = std::filesystem;
#ifdef _WIN32
    char user[256] = {}; DWORD n = sizeof(user); GetUserNameA(user, &n);
    char prof[MAX_PATH] = {}; GetEnvironmentVariableA("USERPROFILE", prof, MAX_PATH);
#else
    const std::string prof = wsm::platform::home_dir().string();
    const passwd* account = ::getpwuid(::getuid());
    const std::string user = account && account->pw_name ? account->pw_name : wsm::platform::env("USER");
#endif
    auto redact = [&](std::string s) {
        for (const std::string& needle : {std::string(prof), std::string(user)}) {
            if (needle.size() < 2) continue;
            for (size_t p; (p = s.find(needle)) != std::string::npos;) s.replace(p, needle.size(), "<redacted>");
        }
        return s;
    };
    using wsm::runtime::read_diagnostic_tail;
    std::ostringstream r;
    r << "WSM diagnostic report\n\n";
    r << "Daemon build: " << wsm::kWsmVersion << " / desktop-recovery / paced-input / system-apps (" << __DATE__ << " " << __TIME__ << ")\n";
#ifdef _WIN32
    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms); GlobalMemoryStatusEx(&ms);
    r << "Host RAM: " << (ms.ullTotalPhys >> 20) << " MiB total, " << (ms.ullAvailPhys >> 20) << " MiB free\n";
    r << "Host commit: " << (ms.ullAvailPageFile >> 20) << " MiB available, " << (ms.ullTotalPageFile >> 20) << " MiB limit\n";
    {
        // CPU vendor/model: AMD hosts and older Intel CPUs boot macOS differently (issue #138
        // had no way to tell which one it was).
        int regs[4]{}; char vendor[13]{}; char brand[49]{};
        __cpuid(regs, 0);
        std::memcpy(vendor, &regs[1], 4); std::memcpy(vendor + 4, &regs[3], 4); std::memcpy(vendor + 8, &regs[2], 4);
        __cpuid(regs, 0x80000000);
        if (static_cast<unsigned>(regs[0]) >= 0x80000004u)
            for (int i = 0; i < 3; ++i) { __cpuid(regs, 0x80000002 + i); std::memcpy(brand + i * 16, regs, 16); }
        SYSTEM_INFO si{}; GetNativeSystemInfo(&si);
        r << "Host CPU: " << vendor << " / " << brand << " / " << si.dwNumberOfProcessors << " logical processors\n";
        const std::string outer_vm = wsm::runtime::windows_vm_product();
        r << "Windows in a virtual machine: " << (outer_vm.empty() ? "no" : outer_vm) << "\n";
        r << "Mouse: primary button " << (GetSystemMetrics(SM_SWAPBUTTON) ? "right (swapped)" : "left")
          << ", " << GetSystemMetrics(SM_CMOUSEBUTTONS) << " buttons\n";
    }
#endif
    {
        std::error_code qec;
        const auto qsize = fs::file_size(wsm::core::runtime_qemu(root), qec);
        r << "QEMU: " << (qec ? std::string("(missing)") : std::to_string(qsize) + " bytes") << "\n";
    }
    fs::path vmdir = fs::path(root) / "runtime" / "reims-ctl" / "vms" / "wsm-default";
    const fs::path logdir = fs::path(root) / "logs", cfgdir = fs::path(root) / "runtime" / "config";
    // What WSM runs on now, then the main log: what went wrong, newest last.
    r << "\n== system ==\n" << system_summary(root);
    r << "\n== WSM log (logs\\wsm.log, tail) ==\n" << read_diagnostic_tail(logdir / "wsm.log", 64 * 1024);
    r << "\n== vm.toml ==\n" << read_diagnostic_tail(vmdir / "vm.toml", 8192);
    r << "\n== runtime log (tail) ==\n" << read_diagnostic_tail(vmdir / "logs" / "qemu.log", 64 * 1024);
    r << "\n== previous runtime log (tail) ==\n" << read_diagnostic_tail(logdir / "qemu-previous.log", 24 * 1024);
    r << "\n== setup log (tail) ==\n" << read_diagnostic_tail(logdir / "provision.log", 64 * 1024);
    r << "\n== daemon runtime log (logs\\runtime.log, tail) ==\n" << read_diagnostic_tail(logdir / "runtime.log", 48 * 1024);
    r << "\n== window log (logs\\window-stream.log, tail) ==\n" << read_diagnostic_tail(logdir / "window-stream.log", 16 * 1024);
    r << "\n== serial (tail) ==\n" << read_diagnostic_tail(vmdir / "logs" / "serial.log", 16 * 1024);
    r << "\n== previous serial (tail) ==\n" << read_diagnostic_tail(logdir / "serial-previous.log", 8 * 1024);
    std::error_code dec;
    if (fs::exists(cfgdir / "macos27-build.json", dec) || fs::exists(cfgdir / "macos27.json", dec)) {
        r << "\n== macOS 27 ==\n" << read_diagnostic_tail(cfgdir / "macos27.json", 4096) << read_diagnostic_tail(cfgdir / "macos27-build.json", 4096)
          << read_diagnostic_tail(cfgdir / "macos27-apps.json", 4096);
        for (const auto& e : fs::directory_iterator(logdir / "macos27", dec))
            r << "\n== macOS 27 step log " << e.path().filename().string() << " (tail) ==\n" << read_diagnostic_tail(e.path(), 12 * 1024);
        r << "\n== macOS 27 tune log (tail) ==\n" << read_diagnostic_tail(logdir / "macos27-tune.log", 8 * 1024);
    }
    r << "\n== apps.json ==\n" << read_diagnostic_tail(cfgdir / "apps.json", 32 * 1024);
    std::vector<fs::path> locations;
#ifdef _WIN32
    char stamp[32]; SYSTEMTIME st; GetLocalTime(&st);
    snprintf(stamp, sizeof(stamp), "%04d%02d%02d-%02d%02d%02d-%03d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    PWSTR desktop = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop)) && desktop) locations.emplace_back(desktop);
    CoTaskMemFree(desktop);
#else
    char stamp[48];
    timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    std::tm st{};
    ::localtime_r(&now.tv_sec, &st);
    const size_t day = std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &st);
    snprintf(stamp + day, sizeof(stamp) - day, "-%03d", static_cast<int>(now.tv_nsec / 1000000));
    locations.push_back(wsm::platform::user_dir("DESKTOP"));
#endif
    std::error_code ec;
    const fs::path logs = fs::path(root) / "logs";
    fs::create_directories(logs, ec);
    locations.push_back(logs);
#ifdef _WIN32
    wchar_t temp[MAX_PATH]{};
    DWORD temp_len = GetTempPathW(MAX_PATH, temp);
    if (temp_len > 0 && temp_len < MAX_PATH) locations.emplace_back(temp);
#else
    locations.push_back(fs::temp_directory_path(ec));
#endif
    const bool saved = wsm::runtime::write_diagnostic_report(locations, std::string("WSM-diagnostics-") + stamp + ".txt", redact(r.str()), out_path);
    if (saved) {
        for (const char* screen : {"installer-error-screen", "last-installer-screen", "last-account-screen", "last-signin-screen"}) {
            std::vector<uint8_t> bmp;
            if (!wsm::core::ppm_file_to_bmp_bytes((logs / (std::string(screen) + ".ppm")).string(), bmp)) continue;
            fs::path image(out_path); image.replace_extension(std::string(".") + screen + ".bmp");
            std::ofstream output(image, std::ios::binary);
            output.write(reinterpret_cast<const char*>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
            if (output) std::ofstream(out_path, std::ios::app) << "\nSaved setup failure image: " << image.filename().string() << "\n";
        }
    }
    return saved;
}

#ifdef _WIN32
// The macOS runtime must stay invisible: any top-level window owned by a QEMU process is hidden.
void hide_runtime_windows_once() {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
    if (snap == INVALID_HANDLE_VALUE) return;
    if (Process32FirstW(snap, &pe)) do {
        if (_wcsicmp(pe.szExeFile, L"qemu-system-x86_64.exe") == 0) pids.push_back(pe.th32ProcessID);
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    if (pids.empty()) return;
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        auto* v = reinterpret_cast<std::vector<DWORD>*>(l);
        DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
        // SW_HIDE would stall reims-vgpu's swapchain and freeze the guest's display, so the window
        // stays rendered but off-screen, out of the taskbar and Alt+Tab, and click-through.
        for (DWORD p : *v) if (p == pid) {
            wchar_t cls[64]{}; GetClassNameW(h, cls, 64);
            if (wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0) continue;
            RECT r{}; GetWindowRect(h, &r);
            LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
            if ((ex & WS_EX_TOOLWINDOW) && r.left <= -30000) continue;  // already parked
            ex = (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT) & ~WS_EX_APPWINDOW;
            SetWindowLongPtrW(h, GWL_EXSTYLE, ex);
            SetWindowPos(h, HWND_BOTTOM, -32000, -32000, r.right - r.left, r.bottom - r.top,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&pids));
}
#endif

std::string json_escape_str(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20) out.push_back(static_cast<char>(c));
                break;
        }
    }
    return out;
}

struct ProvisionState {
    std::mutex mutex;
    bool running = false;
    std::string stage = "idle";
    int percent = 0;
    int exit_code = 0;
#ifdef _WIN32
    HANDLE proc = nullptr;
#else
    std::atomic<bool> cancelled{false};
#endif
    std::vector<std::string> logs;

    void append_log(const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex);
        logs.push_back(line);
        if (logs.size() > 250) logs.erase(logs.begin());

        // Infer real progress stage from reims-ctl / deploy-agent output
        if (line.find("download") != std::string::npos || line.find("Download") != std::string::npos || line.find("Fetching") != std::string::npos) {
            stage = "Downloading macOS installer from Apple...";
            if (percent < 35) percent = 35;
        } else if (line.find("OpenCore") != std::string::npos || line.find("opencore") != std::string::npos) {
            stage = "Configuring OpenCore & reims-vgpu Metal drivers...";
            if (percent < 65) percent = 65;
        } else if (line.find("disk") != std::string::npos || line.find("qcow2") != std::string::npos || line.find("Creating") != std::string::npos) {
            stage = "Allocating APFS virtual disk on " + wsm::core::resolve_wsm_root() + "...";
            if (percent < 80) percent = 80;
        } else if (line.find("Starting") != std::string::npos || line.find("QEMU") != std::string::npos) {
#ifdef _WIN32
            stage = "Booting WHPX macOS environment...";
#else
            stage = "Booting the KVM macOS environment...";
#endif
            if (percent < 92) percent = 92;
        } else if (line.find("Guest agent deployed") != std::string::npos) {
            stage = "WSM Guest Agent installed and running";
            percent = 100;
        }
    }

#ifdef _WIN32
    bool start_command(const std::string& cmdline, const std::string& initial_stage) {
        std::lock_guard<std::mutex> lock(mutex);
        if (running) return false;
        logs.clear();
        running = true;
        stage = initial_stage;
        percent = 10;
        exit_code = 0;

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE hRead = nullptr, hWrite = nullptr;
        if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
            running = false;
            stage = "Failed to create output pipe";
            return false;
        }
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

        SetEnvironmentVariableA("XDG_DATA_HOME", (wsm::core::resolve_wsm_root() + "\\runtime").c_str());
        SetEnvironmentVariableA("XDG_CACHE_HOME", (wsm::core::resolve_wsm_root() + "\\cache").c_str());

        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hWrite;
        si.hStdError = hWrite;
        PROCESS_INFORMATION pi{};

        std::string mutable_cmd = cmdline;
        BOOL ok = wsm::runtime::create_owned_process_a(nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW, nullptr, (wsm::core::resolve_wsm_root() + "\\runtime").c_str(), &si, &pi);
        CloseHandle(hWrite);
        if (!ok) {
            CloseHandle(hRead);
            running = false;
            stage = "Failed to launch provisioning process";
            return false;
        }
        CloseHandle(pi.hThread);
        proc = pi.hProcess;

        std::thread([this, hRead, hProc = pi.hProcess]() {
            char buf[512];
            DWORD read = 0;
            std::string partial;
            while (ReadFile(hRead, buf, sizeof(buf) - 1, &read, nullptr) && read > 0) {
                buf[read] = '\0';
                partial += buf;
                size_t pos = 0;
                while ((pos = partial.find('\n')) != std::string::npos) {
                    std::string line = partial.substr(0, pos);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (!line.empty()) append_log(line);
                    partial.erase(0, pos + 1);
                }
            }
            if (!partial.empty()) append_log(partial);
            CloseHandle(hRead);

            WaitForSingleObject(hProc, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(hProc, &code);
            CloseHandle(hProc);

            std::lock_guard<std::mutex> lk(mutex);
            proc = nullptr;
            exit_code = static_cast<int>(code);
            running = false;
            if (code == 0) {
                percent = 100;
                stage = "Completed successfully";
            } else {
                stage = "Exited with code " + std::to_string(code);
            }
        }).detach();
        return true;
    }
#else
    // A job of WSM's own instead of a PowerShell script: `job` runs on a thread, says what it does
    // through append_log and returns the exit code.
    bool start_job(const std::string& initial_stage, std::function<int()> job) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (running) return false;
            logs.clear();
            running = true;
            cancelled = false;
            stage = initial_stage;
            percent = 10;
            exit_code = 0;
        }
        std::thread([this, job = std::move(job)] {
            int code = 1;
            try { code = job(); } catch (const std::exception& e) { append_log(e.what()); }
            std::lock_guard<std::mutex> lk(mutex);
            exit_code = code;
            running = false;
            if (code == 0) {
                percent = 100;
                stage = "Completed successfully";
            } else {
                stage = "Exited with code " + std::to_string(code);
            }
        }).detach();
        return true;
    }
#endif

    void cancel() {
        std::lock_guard<std::mutex> lock(mutex);
#ifdef _WIN32
        if (proc) {
            TerminateProcess(proc, 1);
        }
#else
        cancelled = true;
#endif
    }

    std::string to_json() {
        std::lock_guard<std::mutex> lock(mutex);
        std::ostringstream oss;
        oss << "{\"running\":" << (running ? "true" : "false")
            << ",\"stage\":\"" << json_escape_str(stage) << "\""
            << ",\"percent\":" << percent
            << ",\"exit_code\":" << exit_code
            << ",\"reims_ctl_ready\":" << (std::filesystem::exists(wsm::core::wsm_tool(wsm::core::resolve_wsm_root(), "reims-ctl")) ? "true" : "false")
            << ",\"qemu_ready\":" << (std::filesystem::exists(wsm::core::runtime_qemu(wsm::core::resolve_wsm_root())) ? "true" : "false")
            << ",\"vm_exists\":" << (std::filesystem::exists(wsm::core::resolve_wsm_root() + np("\\runtime\\reims-ctl\\vms\\wsm-default\\vm.toml")) ? "true" : "false")
            << ",\"logs\":[";
        for (size_t i = 0; i < logs.size(); ++i) {
            oss << "\"" << json_escape_str(logs[i]) << "\"" << (i + 1 < logs.size() ? "," : "");
        }
        oss << "]}";
        return oss.str();
    }
};

std::string vm_state_to_string(wsm::core::VmState s) {
    switch (s) {
        case wsm::core::VmState::NotInstalled:    return "not_installed";
        case wsm::core::VmState::Stopped:         return "stopped";
        case wsm::core::VmState::Starting:        return "starting";
        case wsm::core::VmState::Booting:         return "booting";
        case wsm::core::VmState::WaitingForGuest: return "waiting_for_guest";
        case wsm::core::VmState::Ready:           return "ready";
        case wsm::core::VmState::Paused:          return "paused";
        case wsm::core::VmState::Stopping:        return "stopping";
        case wsm::core::VmState::Crashed:         return "crashed";
    }
    return "unknown";
}

} // namespace

// What kind of drive holds the runtime. macOS reads its disk constantly; on a spinning or USB
// disk everything (boot, app launch, even drawing) waits on it, so WSM says so.
struct StorageInfo { std::string bus; bool spinning = false; bool removable = false; };
#ifdef _WIN32
StorageInfo probe_storage(const std::string& path) {
    StorageInfo out;
    if (path.size() < 2 || path[1] != ':') return out;
    std::string dev = std::string("\\\\.\\") + path.substr(0, 2);
    HANDLE h = CreateFileA(dev.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return out;
    DWORD got = 0;
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = StorageDeviceProperty; q.QueryType = PropertyStandardQuery;
    std::vector<uint8_t> buf(1024);
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
        auto* d = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(buf.data());
        out.removable = d->RemovableMedia != 0;
        switch (d->BusType) {
            case BusTypeUsb: out.bus = "usb"; break;
            case BusTypeNvme: out.bus = "nvme"; break;
            case BusTypeSata: case BusTypeAta: out.bus = "sata"; break;
            default: out.bus = "other"; break;
        }
    }
    q.PropertyId = StorageDeviceSeekPenaltyProperty;
    DEVICE_SEEK_PENALTY_DESCRIPTOR sp{};
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &sp, sizeof(sp), &got, nullptr))
        out.spinning = sp.IncursSeekPenalty != 0;
    CloseHandle(h);
    return out;
}
#else
StorageInfo probe_storage(const std::string& path) {
    const auto d = wsm::runtime::drive_of_path(path);
    return {d.bus, d.spinning, d.bus == "usb"};
}
#endif

struct HostMemory { uint64_t total_bytes = 0, available_bytes = 0; };
HostMemory host_memory() {
#ifdef _WIN32
    MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    return {ms.ullTotalPhys, ms.ullAvailPhys};
#else
    const auto m = wsm::platform::memory();
    return {m.total_bytes, m.available_bytes};
#endif
}

int host_cpus() {
#ifdef _WIN32
    return static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
#else
    return static_cast<int>(wsm::platform::logical_cpus());
#endif
}

#ifndef _WIN32
wsm::platform::Monitor primary_monitor() {
    const auto all = wsm::platform::monitors();
    for (const auto& m : all) if (m.primary) return m;
    return all.empty() ? wsm::platform::Monitor{} : all.front();
}
#endif

// The primary monitor's display scaling (1.5 = 150 %) and size in pixels.
double host_scale() {
#ifdef _WIN32
    return GetDpiForSystem() / 96.0;
#else
    return primary_monitor().scale;
#endif
}
std::pair<unsigned, unsigned> host_screen() {
#ifdef _WIN32
    DEVMODEW dm{}; dm.dmSize = sizeof(dm);
    EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm);
    return {dm.dmPelsWidth, dm.dmPelsHeight};
#else
    const auto m = primary_monitor();
    return {static_cast<unsigned>(m.width), static_cast<unsigned>(m.height)};
#endif
}

void open_manager() {
#ifdef _WIN32
    wchar_t executable[32768]{}; GetModuleFileNameW(nullptr, executable, 32768);
    const auto manager = std::filesystem::path(executable).parent_path() / "WsmManager.exe";
    ShellExecuteW(nullptr, L"open", manager.c_str(), nullptr, manager.parent_path().c_str(), SW_SHOWNORMAL);
#else
    wsm::daemon::open_beside("WsmManager");
#endif
}

// A path the user chose, in UTF-8.
std::filesystem::path chosen_path(const std::string& utf8) {
#ifdef _WIN32
    return std::filesystem::u8path(utf8);
#else
    return utf8;
#endif
}

struct WindowStreamerHook { wsm::runtime::WindowStreamer* streamer; wsm::runtime::RuntimeHost* runtime; };
WindowStreamerHook* g_end_hook = nullptr;

// The PC shuts down: macOS first, over SSH, and WSM waits until QEMU is gone.
void close_macos_for_session_end() {
    if (!g_end_hook) return;
    auto st = g_end_hook->runtime->status().state;
    if (st == wsm::runtime::RtState::Paused) { std::string e; g_end_hook->runtime->resume(e); sleep_ms(1500); }
    if (st == wsm::runtime::RtState::Running || st == wsm::runtime::RtState::Paused) {
        g_end_hook->streamer->quick("sync; sudo shutdown -h now", nullptr, 8000);
        for (int i = 0; i < 90 && g_end_hook->runtime->status().pid; ++i) sleep_ms(500);   // up to 45 s
    }
}

#ifdef _WIN32
LRESULT CALLBACK end_session_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_QUERYENDSESSION) {
        ShutdownBlockReasonCreate(h, L"Closing your Mac apps safely");
        return TRUE;
    }
    if (msg == WM_ENDSESSION && wp && g_end_hook) {
        close_macos_for_session_end();
        ShutdownBlockReasonDestroy(h);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
#endif

#ifndef _WIN32
// A file only this user may read: WSM's share token is the one key to the user's files.
void write_private_file(const std::string& path, const std::string& text) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return;
    [[maybe_unused]] const auto n = ::write(fd, text.data(), text.size());
    ::close(fd);
}

// What PowerShell does on Windows for /api/provision/delete and /api/template/save.
int delete_runtime(const std::string& root, wsm::runtime::RuntimeHost& runtime, ProvisionState& job) {
    if (runtime.status().pid) {
        // This installation's QEMU only, through its own control socket: never by its name.
        std::string reply;
        wsm::core::QmpUnixClient(runtime.qmp_socket()).execute("{\"execute\":\"quit\"}", reply, 3000);
        for (int i = 0; i < 40 && runtime.status().pid; ++i) sleep_ms(250);
        if (runtime.status().pid) { job.append_log("The macOS runtime didn't stop, so nothing was deleted."); return 1; }
    }
    wsm::platform::RunOptions o;
    o.spawn.argv = {wsm::core::wsm_tool(root, "reims-ctl"), "delete", "wsm-default", "--yes"};
    o.spawn.env = {{"XDG_DATA_HOME", root + "/runtime"}, {"XDG_CACHE_HOME", root + "/cache"}};
    o.cancelled = [&job] { return job.cancelled.load(); };
    const auto r = wsm::platform::run(o);
    std::istringstream lines(r.output);
    for (std::string l; std::getline(lines, l);) if (!l.empty()) job.append_log(l);
    if (r.timed_out) return 1;
    std::error_code ec;
    std::filesystem::remove_all(root + "/runtime/reims-ctl/vms/wsm-default", ec);
    if (ec) { job.append_log("The runtime's folder couldn't be deleted: " + ec.message()); return 1; }
    job.append_log("Deleted wsm-default cleanly (cached installers preserved).");
    return 0;
}
int save_template(const std::string& root, ProvisionState& job) {
    namespace fs = std::filesystem;
    const fs::path from = fs::path(root) / "runtime/reims-ctl/vms/wsm-default", to = fs::path(root) / "runtime/templates";
    for (const auto& [name, saved] : {std::pair{"disk.qcow2", "macos-base.qcow2"}, {"OVMF_VARS.fd", "OVMF_VARS.fd"}}) {
        std::error_code ec;
        fs::copy_file(from / name, to / saved, fs::copy_options::overwrite_existing, ec);
        if (ec) { job.append_log(std::string("Couldn't copy ") + name + ": " + ec.message()); return 1; }
    }
    job.append_log("Reusable runtime template saved to " + to.string());
    return 0;
}
#endif

// cpus and memory (MB) of the runtime, as reims-ctl will start it.
std::pair<int, int> runtime_size() {
    int cpus = 4, mem = 4096;
    std::ifstream f(wsm::core::resolve_wsm_root() + np("\\runtime\\reims-ctl\\vms\\wsm-default\\vm.toml"));
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("cpus = ", 0) == 0) cpus = std::atoi(line.c_str() + 7);
        else if (line.rfind("memory_mib = ", 0) == 0) mem = std::atoi(line.c_str() + 13);
    }
    return {cpus, mem};
}

int main() {
#ifdef _WIN32
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#else
    ::signal(SIGPIPE, SIG_IGN);   // a peer that went away is an error to handle, not the end of WSM
    wsm::daemon::stop_on_signals(g_running);
#endif
    if (!wsm::runtime::initialize_child_processes()) return 1;

    const unsigned short service_port = wsm::runtime::service_port();
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "[wsmd] WSAStartup failed\n";
        return 1;
    }
    if (started_alone_from_explorer()) {
        if (wsm::runtime::service_listening()) {
            wchar_t self[MAX_PATH]{};
            GetModuleFileNameW(nullptr, self, MAX_PATH);
            const auto manager = std::filesystem::path(self).parent_path() / L"WsmManager.exe";
            ShellExecuteW(nullptr, L"open", manager.c_str(), nullptr, manager.parent_path().c_str(), SW_SHOWNORMAL);
            return 0;
        }
        FreeConsole();
    }
#else
    // Asked before anything starts: a second wsmd would connect to macOS beside the first one.
    if (const Socket free_port = wsm::platform::listen_loopback(service_port); free_port != wsm::platform::kInvalidSocket) {
        wsm::platform::close_socket(free_port);
    } else {
        std::cerr << "[wsmd] Failed to bind 127.0.0.1:" << service_port << "\n" << wsm::runtime::port_conflict_message() << "\n";
        return 1;
    }
#endif

    const std::string wsm_root = wsm::core::resolve_wsm_root();
    // A storage link whose folder is gone made every later filesystem call throw, and wsmd ended
    // at each start (#148). Repair it before anything else touches those folders.
    const std::string storage_notice = wsm::runtime::repair_runtime_storage(wsm_root);
    if (!storage_notice.empty()) {
        std::error_code lec;
        std::filesystem::create_directories(std::filesystem::path(wsm_root) / "logs", lec);
        wsm::core::LogTo(wsm_root, "runtime.log", wsm::core::LogLevel::Warn, "storage") << storage_notice;
    }
#ifndef _WIN32
    {   // The Windows setup makes these.
        std::error_code dir_ec;
        if (std::filesystem::create_directories(wsm_root, dir_ec)) ::chmod(wsm_root.c_str(), 0700);
        for (const char* dir : {"logs", "cache/tmp", "runtime/config", "runtime/apps/icons"})
            std::filesystem::create_directories(std::filesystem::path(wsm_root) / dir, dir_ec);
    }
#endif
    install_crash_logging(wsm_root);
    // Keep existing installations on their legacy registry; isolate new installations so
    // another copy's wsm-default cannot block creation or be accidentally controlled.
#ifdef _WIN32
    const bool registry_chosen = GetEnvironmentVariableA("REIMS_CTL_CONFIG_DIR", nullptr, 0) != 0;
#else
    const bool registry_chosen = !wsm::platform::env("REIMS_CTL_CONFIG_DIR").empty();
#endif
    if (!registry_chosen && wsm::runtime::should_isolate_reims_registry(wsm_root)) {
        const auto registry_dir = std::filesystem::path(wsm_root) / "runtime" / "config" / "reims-ctl";
        std::error_code ec;
        std::filesystem::create_directories(registry_dir, ec);
#ifdef _WIN32
        const bool set = SetEnvironmentVariableA("REIMS_CTL_CONFIG_DIR", registry_dir.string().c_str()) != 0;
#else
        const bool set = true;
        wsm::platform::set_env("REIMS_CTL_CONFIG_DIR", registry_dir.string());
#endif
        if (ec || !set) {
            std::cerr << "[wsmd] Failed to configure the isolated runtime registry\n";
            return 1;
        }
    }
    // The main log starts each run with what WSM runs on; system.txt keeps the latest copy. In the
    // background: the GPU probe takes a moment.
    std::thread([wsm_root] {
        const std::string summary = system_summary(wsm_root);
        std::ofstream(std::filesystem::path(wsm_root) / "logs" / "system.txt", std::ios::trunc)
            << "Written at " << wsm::core::log_timestamp() << " when WSM started.\n\n" << summary;
        wsm::core::log_event(wsm_root, wsm::core::LogLevel::Info, "wsm", "======== WSM started ========\n" + summary);
    }).detach();
    // The pages: beside the sources, in the WSM folder, or where a Linux package keeps them.
    const std::string source_ui = wsm::core::wsm_asset(wsm_root, "src/wsm-manager");
    const std::string ui_dir = std::filesystem::exists(source_ui + np("\\index.html"))
        ? source_ui : wsm::core::wsm_asset(wsm_root, "ui");

    wsm::core::VmManager vm;
    wsm::core::VmConfig vm_cfg;
    wsm::core::compute_recommended_guest_resources(vm_cfg.vcpus, vm_cfg.ram_mb);
    vm_cfg.shared_dir = wsm_root + np("\\fs");
    ProvisionState provision;
    wsm::runtime::Provisioner provisioner(wsm_root);
    wsm::runtime::RuntimeHost runtime(wsm_root);
    wsm::compositor::RootlessCompositor compositor;
    wsm::services::ClipboardBridge clipboard;
    wsm::services::WasapiAudioBridge audio;
    wsm::services::SharedFolderManager shared_folders;
    wsm::runtime::AppRegistry apps(wsm_root + np("\\runtime\\config\\apps.json"));
    apps.load();

    wsm::runtime::GuestBridge guest_bridge(compositor, clipboard, audio);
    // Mac app windows on the Windows desktop (window list over SSH, pixels and input over QMP).
    wsm::runtime::WindowStreamer streamer(compositor, wsm_root);
    std::mutex apps_mu;  // the registry is shared by HTTP requests and the installer thread
    wsm::runtime::AppInstaller installer(wsm_root, runtime, streamer, apps, apps_mu);
    wsm::runtime::Updater updater(wsm_root);
    // Settings > macOS 27 > Build: hours of work inside macOS with restarts in between; nothing
    // else may pause, shut down or update the runtime meanwhile.
    wsm::runtime::Macos27Builder macos27_builder(wsm_root, runtime, streamer);
    wsm::runtime::UsbBridge usb_bridge(wsm_root);
    // Update checks: first a few minutes after start (never competing with a cold boot), then
    // the updater's own once-a-day rule; automatic installs only while macOS is stopped.
    std::thread([&] {
        sleep_ms(3 * 60 * 1000);
        for (;;) {
            const bool stopped = runtime.status().pid == 0 && !provisioner.busy() && !installer.busy() &&
                                 !macos27_builder.busy() &&
                                 !std::filesystem::exists(wsm_root + np("\\runtime\\config\\setup-running"));
            updater.tick(stopped);
            sleep_ms(10 * 60 * 1000);
        }
    }).detach();

    wsm::compositor::InputCallbacks input_cbs{};
    input_cbs.on_key = [&](const wsm::proto::InputKeyEvent& ev) {
        if (streamer.on_key(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputKey, &ev, sizeof(ev));
    };
    input_cbs.on_mouse_move = [&](const wsm::proto::InputMouseMoveEvent& ev) {
        if (streamer.on_mouse_move(ev)) return;
        if (ev.x == INT32_MIN) return;   // "the pointer left", for the streamer only: no position
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputMouseMove, &ev, sizeof(ev));
    };
    input_cbs.on_mouse_button = [&](const wsm::proto::InputMouseButtonEvent& ev) {
        if (streamer.on_mouse_button(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputMouseButton, &ev, sizeof(ev));
    };
    input_cbs.on_scroll = [&](const wsm::proto::InputScrollEvent& ev) {
        if (streamer.on_scroll(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::InputScroll, &ev, sizeof(ev));
    };
    input_cbs.on_window_action = [&](const wsm::proto::WindowActionEvent& ev) {
        if (streamer.on_window_action(ev)) return;
        guest_bridge.send_frame(wsm::proto::Channel::Window, wsm::proto::MsgType::WindowAction, &ev, sizeof(ev));
    };

    input_cbs.hit_caption = [&](uint64_t id, int x, int y) { return streamer.hit_caption(id, x, y); };
    input_cbs.on_files_dropped = [&](uint64_t id, const auto& paths) { streamer.open_dropped_files(id, paths); };
    input_cbs.on_focus_lost = [&](uint64_t) { streamer.on_focus_lost(); };
    input_cbs.on_keyboard_layout = [&](const std::string& name) { streamer.set_host_keyboard(name); };
    input_cbs.on_resize = [&](uint64_t id, int phase, int edge, int x, int y, int w, int h) {
        streamer.on_resize_drag(id, phase, edge, x, y, w, h);
    };

    // Settings > "Mac app size": "auto" (default) follows Windows' display scaling of the
    // primary monitor (150 % -> 1.5x), else a fixed percentage. Mac apps used to show at 100 %
    // on 150 %/200 % displays, with text far too small to read.
    auto ui_scale_setting = [&]() {
        std::ifstream f(wsm_root + np("\\runtime\\config\\ui-scale"));
        std::string v; std::getline(f, v);
        while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
        return v.empty() ? std::string("auto") : v;
    };
    auto apply_ui_scale = [&]() {
        const std::string v = ui_scale_setting();
        float k = 0;
        if (v != "auto") k = static_cast<float>(std::atoi(v.c_str())) / 100.0f;
        if (k < 1.0f || k > 3.0f) {
            const double scale = host_scale();
            k = scale > 1 ? static_cast<float>(std::round(scale * 4) / 4) : 1.0f;   // nearest 25 %
        }
        compositor.set_ui_scale(k);
    };

    std::string err;
    if (compositor.start(input_cbs, err)) {
        std::cout << "[wsmd] Compositor ready on " << compositor.gpu_adapter_name() << "\n";
    } else {
        std::cerr << "[wsmd] Compositor warning: " << err << "\n";
    }
#ifndef _WIN32
    // Its connection can end before WSM does (the desktop's compositor restarted), and wsmd can be
    // there before the desktop is.
    std::thread([&, input_cbs] {
        while (g_running.load()) {
            sleep_ms(5000);
            std::string again;
            if (g_running.load() && !compositor.is_running() && compositor.start(input_cbs, again)) apply_ui_scale();
        }
    }).detach();
#endif
    // After start(): the compositor makes the process per-monitor DPI-aware, before which
    // GetDpiForSystem() always reports 96 (100 %).
    apply_ui_scale();

    // Shared clipboard: Windows <-> the Mac apps (text).
    clipboard.start([&](const std::string& text) { streamer.set_guest_clipboard(text); });
    streamer.set_on_guest_clipboard([&](const std::string& text) { clipboard.set_host_text(text); });

    // (The old in-guest agent bridge isn't started: windows, input and launching go through the
    // streamer, and nothing listens on the agent port, so it only spun reconnecting.)
    streamer.set_gpu_desktop(runtime.gpu_desktop());
    streamer.start();

    // The Windows drives in macOS (~/Windows/C, ~/Windows/D ...), like WSL's /mnt/c. A random
    // token, made once per PC, is the only way in; off when runtime\config\share-off exists.
    const std::string share_token_file = wsm_root + np("\\runtime\\config\\share-token");
    std::string share_token;
    {
        std::ifstream in(share_token_file);
        std::getline(in, share_token);
        bool good = share_token.size() == 32;
        for (char c : share_token) good = good && std::isxdigit(static_cast<unsigned char>(c));
        if (!good) {
            std::random_device rd;
            static const char* hex = "0123456789abcdef";
            share_token.clear();
            for (int i = 0; i < 32; ++i) share_token.push_back(hex[rd() % 16]);
            std::error_code dir_ec;
            std::filesystem::create_directories(wsm_root + np("\\runtime\\config"), dir_ec);
#ifdef _WIN32
            std::ofstream(share_token_file, std::ios::trunc) << share_token << "\n";
#else
            write_private_file(share_token_file, share_token + "\n");
#endif
        }
    }
    wsm::runtime::WebDavServer share(static_cast<uint16_t>(service_port + 1), share_token);   // 17422
    const std::string share_off_file = wsm_root + np("\\runtime\\config\\share-off");
    {
        std::string serr;
        bool on = !std::filesystem::exists(share_off_file);
        share.set_enabled(on);
        if (share.start(serr)) streamer.set_share(share.guest_url(), on);
        else std::fprintf(stderr, "[wsmd] This PC's files not shared with macOS: %s\n", serr.c_str());
    }

    const std::string auto_start_file = wsm_root + np("\\runtime\\config\\auto-start");
#ifdef _WIN32
    const auto configure_startup = [&](bool enabled) {
        wchar_t me[MAX_PATH]{}; GetModuleFileNameW(nullptr, me, MAX_PATH);
        const std::string launcher = std::filesystem::path(me).parent_path().string() + "\\wsmlaunch.exe";
        const std::string expected = "\"" + launcher + "\" --background";
        HKEY run{};
        if (RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
                            KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &run, nullptr) != ERROR_SUCCESS) return false;
        LONG result = ERROR_SUCCESS;
        if (enabled) {
            result = RegSetValueExA(run, "WSM", 0, REG_SZ, reinterpret_cast<const BYTE*>(expected.c_str()),
                                    static_cast<DWORD>(expected.size() + 1));
        } else {
            char value[4096]{}; DWORD type = 0, size = sizeof(value);
            if (RegQueryValueExA(run, "WSM", nullptr, &type, reinterpret_cast<BYTE*>(value), &size) == ERROR_SUCCESS &&
                type == REG_SZ && size > 0 && size < sizeof(value) && _stricmp(value, expected.c_str()) == 0)
                result = RegDeleteValueA(run, "WSM");
        }
        RegCloseKey(run);
        return result == ERROR_SUCCESS;
    };
#else
    const auto configure_startup = [](bool enabled) { return wsm::daemon::start_with_session(enabled); };
#endif
    // Register file associations; automatic startup is an explicit user preference.
    {
#ifdef _WIN32
        wchar_t me[MAX_PATH]{};
        GetModuleFileNameW(nullptr, me, MAX_PATH);
        std::string bin = std::filesystem::path(me).parent_path().string();
        std::string launcher = bin + "\\wsmlaunch.exe";
#else
        std::string launcher = (wsm::platform::executable_path().parent_path() / "wsmlaunch").string();
#endif
        std::string assoc_err;
        wsm::runtime::register_windows_shell_associations(launcher, assoc_err);
        configure_startup(std::filesystem::exists(auto_start_file));
    }

    std::atomic<bool> app_scan_busy{false};
    std::atomic<uint64_t> foreground_requests{0};
#ifndef _WIN32
    std::mutex file_opens_mu;   // files on their way to a Mac app; no value yet = still busy
    std::map<uint64_t, std::optional<std::string>> file_opens;
    uint64_t last_file_open = 0;
#endif

    // Keeps the runtime warm, like a phone keeps apps in memory: boot it in the background once
    // (so the first app opens in seconds, not minutes), and pause it (vCPUs stopped, no CPU use)
    // after a few minutes with no app window open. Opening an app resumes it instantly.
    std::thread([&] {
        sleep_ms(3000);
        std::string e;
        // Only a runtime that finished setup; a half-set-up one belongs to setup.
        if (std::filesystem::exists(auto_start_file) && runtime.status().state != wsm::runtime::RtState::NotInstalled &&
            std::filesystem::exists(wsm_root + np("\\runtime\\config\\runtime-ready.json")))
            runtime.ensure_running(e);
        macos27_builder.resume_if_interrupted();
        // iPhones and iPads connect to macOS by themselves while it runs (usb_bridge.hpp).
        std::thread([&usb_bridge] {
            while (g_running.load()) {
                usb_bridge.tick();
                sleep_ms(3000);
            }
        }).detach();
        int64_t idle_since = 0;
        int64_t idle_paused_at = 0;   // when the idle rule below paused the runtime
        for (;;) {
            sleep_ms(5000);
            auto st = runtime.status().state;
            streamer.set_gpu_desktop(runtime.gpu_desktop());   // WSM's switch to compatible graphics ends it too
            // Settings > "Free memory when idle": a pause keeps macOS's memory reserved; on PCs
            // with little RAM the user can have WSM shut macOS down instead, 10 minutes after it
            // went idle (an app then opens with a cold start).
            if (st != wsm::runtime::RtState::Paused) idle_paused_at = 0;
            else if (idle_paused_at && std::filesystem::exists(wsm_root + np("\\runtime\\config\\idle-shutdown"))) {
                const int64_t tnow = static_cast<int64_t>(tick_ms());
                if (tnow - idle_paused_at > 7 * 60 * 1000 && !installer.busy() && !provisioner.busy() && !macos27_builder.busy() &&
                    !std::filesystem::exists(wsm_root + np("\\runtime\\config\\setup-running"))) {
                    idle_paused_at = 0;
                    runtime.resume(e);
                    if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                    runtime.shutdown(e);
                    continue;
                }
            }
            {
                // The host GPU lost its Vulkan device (AMD integrated GPUs, some Radeon cards:
                // #147 #169 #184 #172). Every window stays black and nothing makes the device
                // again, so restart once on the GPU; a second loss within a day switches to
                // compatible graphics (VMware SVGA). macOS 27 stays on the GPU and Settings says so.
                static int64_t gpu_checked = 0;
                const int64_t tnow = static_cast<int64_t>(tick_ms());
                if (st == wsm::runtime::RtState::Running && tnow - gpu_checked > 15000 &&
                    !installer.busy() && !provisioner.busy() && !macos27_builder.busy() &&
                    !std::filesystem::exists(wsm_root + np("\\runtime\\config\\setup-running")) &&
                    runtime.graphics() == "reims-vgpu") {
                    gpu_checked = tnow;
                    const auto fault = static_cast<wsm::runtime::GpuFault>(runtime.gpu_fault());
                    if (fault == wsm::runtime::GpuFault::DeviceLost) {
                        const std::string lostf = wsm_root + np("\\runtime\\config\\gpu-lost");
                        const auto loss = wsm::runtime::count_gpu_loss(read_file_text(lostf),
                            static_cast<long long>(time(nullptr)), runtime.status().pid);
                        const bool is27 = runtime.is_macos27();
                        auto action = wsm::runtime::gpu_action(fault, loss.losses, is27);
                        // AMD integrated GPUs lost the device again after every restart in every report
                        // (#169 #184 #218): switch at the first loss instead of minutes more of black windows.
                        static const auto host_gpu = wsm::core::probe_primary_gpu();
                        if (!is27 && host_gpu.vendor_id == 0x1002 && host_gpu.vulkan_integrated)
                            action = wsm::runtime::GpuAction::UseCompatible;
                        static int stop_failed = 0;
                        if (loss.counted) {
                            stop_failed = 0;
                            std::ofstream(lostf, std::ios::trunc) << wsm::runtime::gpu_losses_text(loss);
                            wsm::core::LogTo(wsm_root, "runtime.log", wsm::core::LogLevel::Error, "graphics")
                                << "graphics: the GPU lost its device (" << loss.losses << " in a day)\n";
                        }
                        // Over SSH first, like Settings > Shut down: the power button alone waits on an
                        // unsaved-document dialog, which nobody can see on a lost GPU, and QEMU was then
                        // ended by force while macOS wrote its disk (#225).
                        if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                        const bool stopped = runtime.shutdown(e);
                        if (!stopped) {
                            if (is27 || ++stop_failed < 3) continue;   // ask again at the next check
                            // macOS hangs: set_graphics ends it by force, before memory runs out.
                            action = wsm::runtime::GpuAction::UseCompatible;
                        }
                        if (action == wsm::runtime::GpuAction::RestartOnGpu) {
                            runtime.ensure_running(e);
                            continue;
                        }
                        if (action == wsm::runtime::GpuAction::UseCompatible && runtime.set_graphics("vmware-svga", e)) {
                            runtime.record_graphics_fallback("device-lost");
                            runtime.ensure_running(e);
                            continue;
                        }
                        // Not left running on a lost device, whose memory only grows (#225): the
                        // next app opened starts macOS again.
                        wsm::core::LogTo(wsm_root, "runtime.log", wsm::core::LogLevel::Error, "graphics")
                            << "graphics: macOS shut down: the GPU keeps losing its device\n";
                        continue;
                    }
                }
            }
            {
                // QEMU's own memory growing without end (the GPU library after a device loss, #225):
                // shut macOS down cleanly while it still can, instead of Windows ending QEMU when
                // memory runs out, which damaged the macOS disk, after paging it all to the SSD (#234).
                static int over = 0;
                static int64_t mem_checked = 0;
                const int64_t tnow = static_cast<int64_t>(tick_ms());
                if (st == wsm::runtime::RtState::Running && tnow - mem_checked > 15000) {
                    mem_checked = tnow;
                    const auto rs = runtime.status();
                    over = wsm::runtime::qemu_memory_runaway(rs.private_mb, host_memory().total_bytes >> 20) ? over + 1 : 0;
                    if (over >= 2 && !installer.busy() && !provisioner.busy() && !macos27_builder.busy()) {
                        over = 0;
                        wsm::core::LogTo(wsm_root, "runtime.log", wsm::core::LogLevel::Error, "runtime")
                            << "runtime: QEMU uses " << rs.private_mb << " MB of its own memory; macOS shut down before this PC runs out\n";
                        if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                        runtime.shutdown(e);
                        continue;
                    }
                } else if (st != wsm::runtime::RtState::Running) {
                    over = 0;
                }
            }
            {
                // A runtime trying the virtio disk profile: keep it once macOS is up on it, or put
                // SATA back if it isn't up after 12 minutes (a hard disk boot can take 5).
                static int64_t trial_since = 0;
                int64_t tnow = static_cast<int64_t>(tick_ms());
                if (st == wsm::runtime::RtState::Running && runtime.profile_state() == "2-trial") {
                    if (trial_since == 0) trial_since = tnow;
                    if (streamer.watching()) { runtime.confirm_disk_profile(true); trial_since = 0; }
                    else if (tnow - trial_since > 12 * 60 * 1000) { runtime.confirm_disk_profile(false); trial_since = 0; }
                } else {
                    trial_since = 0;
                }
            }
            int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            // Idle = no app window, no install or setup, nothing sent to the runtime for a while
            // (a launch or install step in flight counts as activity). A file switches it off.
            bool idle = wsm::runtime::runtime_idle_ready(st == wsm::runtime::RtState::Running,
                        streamer.desktop_ready(), streamer.window_count(),
                        installer.busy() || provisioner.busy() || macos27_builder.busy() || app_scan_busy.load() || streamer.launching(),
                        now - streamer.last_activity_ms(), runtime.gpu_desktop()) &&
                        std::filesystem::exists(wsm_root + np("\\runtime\\config\\runtime-ready.json")) &&
                        !std::filesystem::exists(wsm_root + np("\\runtime\\config\\setup-running")) &&
                        !std::filesystem::exists(wsm_root + np("\\runtime\\config\\no-autopause")) &&
                        ![&] { std::lock_guard<std::mutex> l(provision.mutex); return provision.running; }();
            if (!idle) { idle_since = 0; continue; }
            if (idle_since == 0) idle_since = now;
            if (now - idle_since > 3 * 60 * 1000) {
                idle_since = 0;
                const std::string pending = wsm_root + np("\\runtime\\config\\compact-pending");
                bool requested = wsm::runtime::compact_requested(read_file_text(pending));
                if (requested && runtime.has_restore_points()) {   // made since it was asked: they would be lost
                    std::error_code rec;
                    std::filesystem::remove(pending, rec);
                    requested = false;
                }
                static int compact_tries = 0;
                if (requested && ++compact_tries > 3) {
                    std::error_code rec;   // didn't work 3 times: stop trying, keep the runtime as is
                    std::filesystem::remove(pending, rec);
                }
                if (requested && std::filesystem::exists(pending)) {
                    const auto activity = foreground_requests.load();
                    // Explicit Settings request: give the disk's free space back. Zero the
                    // free space only when QEMU stores zero writes as nothing (else the image would
                    // grow to its full size), then shut down, rewrite the image, start again.
                    std::string qb;
                    bool zeroes = runtime.qmp("{\"execute\":\"query-block\"}", qb, 5000) &&
                                  (qb.find("\"detect_zeroes\": \"on\"") != std::string::npos ||
                                   qb.find("\"detect_zeroes\":\"on\"") != std::string::npos);
                    if (zeroes && streamer.copy_to_guest(wsm::core::wsm_asset(wsm_root, "src/wsm-guest/agent/wsm-shrink.sh"),
                                                         "Library/Caches/WSM/wsm-shrink.sh"))
                        streamer.guest_exec("zsh ~/Library/Caches/WSM/wsm-shrink.sh", nullptr, 40 * 60 * 1000);
                    if (wsm::runtime::maintenance_can_shutdown(activity, foreground_requests.load(),
                            streamer.desktop_ready(), streamer.window_count(), installer.busy() || provisioner.busy() || streamer.launching())) {
                        if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                        runtime.shutdown(e);
                        uint64_t b0 = 0, b1 = 0;
                        if (zeroes && runtime.compact(e, &b0, &b1)) {
                            std::error_code rec;
                            std::filesystem::remove(pending, rec);
                            std::ofstream(wsm_root + np("\\runtime\\config\\compact-last"))
                                << (b0 >> 20) << " MB -> " << (b1 >> 20) << " MB\n";
                        }
                        runtime.ensure_running(e);   // also applies WSM's QEMU options first
                    }
                    continue;
                }
                if (runtime.pause(e)) idle_paused_at = static_cast<int64_t>(tick_ms());
            }
        }
    }).detach();

    // Apps that appear in macOS without WSM installing them (App Store downloads, an installer
    // run inside macOS) join the library, Start menu and Desktop by themselves. Apps the user
    // took off the library (hidden-apps.txt) stay off.
    std::thread([&] {
        const std::string hidden_file = wsm_root + np("\\runtime\\config\\hidden-apps.txt");
        for (;;) {
            sleep_ms(20000);
            if (!streamer.watching() || streamer.setup_active() || installer.busy() ||
                !std::filesystem::exists(wsm_root + np("\\runtime\\config\\runtime-ready.json")))
                continue;
            {
                bool checking;
                { std::lock_guard<std::mutex> l(macos27_job().m); checking = macos27_job().busy; }
                if (!checking) macos27_builder.bring_apps_if_due();
            }
            struct ScanActivity {
                std::atomic<bool>& busy;
                explicit ScanActivity(std::atomic<bool>& b) : busy(b) { busy.store(true); }
                ~ScanActivity() { busy.store(false); }
            } scan_activity(app_scan_busy);
            std::string out;
            if (streamer.quick("(setopt null_glob; for a in /Applications/*.app /Applications/*/*.app; do [ -L \"$a\" ] && continue; "
                               "i=$(defaults read \"$a/Contents/Info\" CFBundleIdentifier 2>/dev/null) && echo \"APP|$i|$a\"; "
                               "done) 2>/dev/null; true", &out, 30000, false) != 0)
                continue;
            std::set<std::string> hidden;
            {
                std::ifstream in(hidden_file);
                for (std::string l; std::getline(in, l);) if (!l.empty()) hidden.insert(l);
            }
            {
                // Hidden entries of apps no longer in macOS (removal finished) are dropped, so a
                // later App Store download of the same app shows up again. Apple's stay hidden.
                std::set<std::string> present, keep;
                std::istringstream ls(out);
                for (std::string l; std::getline(ls, l);) {
                    size_t bar = l.rfind("APP|", 0) == 0 ? l.find('|', 4) : std::string::npos;
                    if (bar != std::string::npos) present.insert(l.substr(4, bar - 4));
                }
                for (auto& h : hidden) if (h.rfind("com.apple.", 0) == 0 || present.count(h)) keep.insert(h);
                if (keep.size() != hidden.size()) {
                    std::ofstream o(hidden_file, std::ios::trunc);
                    for (auto& h : keep) o << h << "\n";
                    hidden.swap(keep);
                }
            }
            // Seed built-in apps, including the manager's System Apps folder. Respect removals;
            // the regular installer imports their real icons and creates the normal shortcuts.
            out = "APP|com.apple.Safari|/Applications/Safari.app\n"
                  "APP|com.apple.AppStore|/System/Applications/App Store.app\n" + out;
            out += "APP|com.apple.finder|/System/Library/CoreServices/Finder.app\n"
                   "APP|com.apple.systempreferences|/System/Applications/System Settings.app\n"
                   "APP|com.apple.Console|/System/Applications/Utilities/Console.app\n"
                   "APP|com.apple.DiskUtility|/System/Applications/Utilities/Disk Utility.app\n";
            std::istringstream lines(out);
            for (std::string l; std::getline(lines, l);) {
                if (!l.empty() && l.back() == '\r') l.pop_back();
                if (l.rfind("APP|", 0) != 0) continue;
                size_t bar = l.find('|', 4);
                if (bar == std::string::npos) continue;
                std::string id = l.substr(4, bar - 4), path = l.substr(bar + 1);
                if (id.empty() || hidden.count(id)) continue;
                wsm::runtime::AppBundleInfo known;
                bool have;
                { std::lock_guard<std::mutex> lk(apps_mu); have = apps.find(id, known); }
                if (have) continue;
                if (installer.start_builtin(path, false)) break;   // one at a time; the rest next round
            }
        }
    }).detach();

#ifdef _WIN32
    // Keep the macOS runtime invisible: hide any window QEMU or the GPU library opens.
    // The moment a runtime window is created or shown (an event hook), so macOS's screen never
    // flashes up while it boots; the poll stays as a safety net.
    std::thread([] {
        auto proc = [](HWINEVENTHOOK, DWORD, HWND h, LONG obj, LONG, DWORD, DWORD) {
            if (obj != OBJID_WINDOW || !h || GetAncestor(h, GA_ROOT) != h) return;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!ph) return;
            wchar_t img[MAX_PATH] = {};
            DWORD n = MAX_PATH;
            bool qemu = QueryFullProcessImageNameW(ph, 0, img, &n) && n > 22 &&
                        _wcsicmp(img + n - 22, L"qemu-system-x86_64.exe") == 0;
            CloseHandle(ph);
            if (qemu) hide_runtime_windows_once();
        };
        SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW, nullptr, proc, 0, 0,
                        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
    }).detach();
    std::thread([] { for (;;) { hide_runtime_windows_once(); sleep_ms(400); } }).detach();
#endif

    // The PC shutting down or restarting: shut macOS down properly first. Killing it mid-flight
    // marks its disk dirty, and the next start then spends many minutes checking the disk.
    static WindowStreamerHook hook{&streamer, &runtime};
    g_end_hook = &hook;
#ifdef _WIN32
    std::thread([&] {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = end_session_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"WsmSessionWatcher";
        RegisterClassExW(&wc);
        // A hidden top-level window: only those receive WM_QUERYENDSESSION.
        HWND h = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"WSM", WS_POPUP, 0, 0, 0, 0,
                                 nullptr, nullptr, wc.hInstance, nullptr);
        (void)h;
        SetProcessShutdownParameters(0x3FF, 0);   // be asked early, while the network is still up
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    }).detach();
#else
    wsm::daemon::on_shutdown(close_macos_for_session_end);
#endif

    if (audio.initialize(48000, 2)) {
        std::cout << "[wsmd] Audio bridge ready on " << audio.device_name() << "\n";
    }

    {
        std::string sf_err;
        shared_folders.add_mapping({"default", wsm::core::resolve_wsm_root() + np("\\runtime\\shared"), "/Volumes/WSM-Shared", false}, sf_err);
    }

    // Never inherited by child processes (QEMU, reims-ctl, 7z).
    const Socket listen_sock = wsm::platform::listen_loopback(service_port, 16);
    if (listen_sock == wsm::platform::kInvalidSocket) {
        std::cerr << "[wsmd] Failed to bind 127.0.0.1:" << service_port << "\n";
#ifndef _WIN32
        std::cerr << wsm::runtime::port_conflict_message() << std::endl;
        ::_exit(1);   // the threads above still use what a return would destroy
#endif
        return 1;
    }

    std::cout << "[wsmd] WSM Runtime Daemon listening on http://127.0.0.1:" << service_port << std::endl;

    std::atomic<int> tray_request{-1};
    wsm::runtime::TrayIcon tray;
    tray.start([&](wsm::runtime::TrayAction action) { tray_request.store(static_cast<int>(action)); });

#ifndef _WIN32
    wsm::daemon::notify_service("READY=1\nSTATUS=Listening on 127.0.0.1:" + std::to_string(service_port));
#endif
    std::mutex api_mutex;
    while (g_running.load()) {
        const auto tray_action = tray_request.exchange(-1);
        if (tray_action == static_cast<int>(wsm::runtime::TrayAction::Open)) {
            open_manager();
        } else if (tray_action == static_cast<int>(wsm::runtime::TrayAction::StopRuntime)) {
            if (!provisioner.busy()) {
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                std::string stop_error; runtime.shutdown(stop_error);
            }
        } else if (tray_action == static_cast<int>(wsm::runtime::TrayAction::Quit)) {
            // Finish normal guest shutdown when possible. During setup stop only our
            // supervised children; the image, partial downloads and disk stay on disk.
            if (!provisioner.busy()) {
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                std::string stop_error; runtime.shutdown(stop_error);
            }
            wsm::runtime::stop_child_processes();
            // A VM can predate this daemon (hot-swap). Its verified QMP endpoint is
            // installation-local; never terminate QEMU processes by their name.
            if (runtime.status().pid) {
                std::string reply;
                wsm::core::QmpUnixClient(runtime.qmp_socket()).execute("{\"execute\":\"quit\"}", reply, 3000);
            }
#ifdef _WIN32
            HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            PROCESSENTRY32W entry{}; entry.dwSize = sizeof(entry);
            wchar_t self[32768]{}; GetModuleFileNameW(nullptr, self, 32768);
            const auto manager = std::filesystem::path(self).parent_path() / "WsmManager.exe";
            if (snapshot != INVALID_HANDLE_VALUE && Process32FirstW(snapshot, &entry)) do {
                if (_wcsicmp(entry.szExeFile, L"WsmManager.exe") != 0 ||
                    !wsm::runtime::process_runs_executable(entry.th32ProcessID, manager)) continue;
                HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, entry.th32ProcessID);
                if (!process) continue;
                EnumWindows([](HWND window, LPARAM pid) -> BOOL {
                    DWORD owner = 0; GetWindowThreadProcessId(window, &owner);
                    if (owner == static_cast<DWORD>(pid)) PostMessageW(window, WM_CLOSE, 0, 0);
                    return TRUE;
                }, entry.th32ProcessID);
                if (WaitForSingleObject(process, 3000) == WAIT_TIMEOUT &&
                    wsm::runtime::process_runs_executable(entry.th32ProcessID, manager)) TerminateProcess(process, 0);
                CloseHandle(process);
            } while (Process32NextW(snapshot, &entry));
            if (snapshot != INVALID_HANDLE_VALUE) CloseHandle(snapshot);
#else
            const auto manager = wsm::platform::executable_path().parent_path() / "WsmManager";
            for (const uint32_t pid : wsm::platform::processes_named("WsmManager")) {
                if (!wsm::runtime::process_runs_executable(pid, manager)) continue;
                ::kill(static_cast<pid_t>(pid), SIGTERM);
                for (int i = 0; i < 30 && wsm::platform::process_alive(pid); ++i) sleep_ms(100);
                if (wsm::runtime::process_runs_executable(pid, manager)) ::kill(static_cast<pid_t>(pid), SIGKILL);
            }
#endif
            tray.stop(); wsm::platform::close_socket(listen_sock);
            // Setup workers may be unwinding after their child process exits. Exit as
            // one process rather than destroy objects still captured by those workers.
#ifdef _WIN32
            ExitProcess(0);
#else
            wsm::daemon::notify_service("STOPPING=1");
            wsm::core::log_event(wsm_root, wsm::core::LogLevel::Info, "wsm", "WSM quit");
            ::_exit(0);
#endif
        }
        if (wsm::platform::wait_readable(listen_sock, 250) <= 0) continue;

        const Socket client = wsm::platform::accept_socket(listen_sock);
        if (client == wsm::platform::kInvalidSocket) continue;
        // One request at a time: a program that never reads its answer must not hold up the rest.
        wsm::platform::set_send_timeout(client, 10000);

        std::string req = read_full_http_request(client);
        if (req.empty()) {
            wsm::platform::close_socket(client);
            continue;
        }
        std::istringstream iss(req);
        std::string method, path, query;
        iss >> method >> path;
        std::unique_lock<std::mutex> apps_lock(apps_mu);
        if (auto q = path.find('?'); q != std::string::npos) { query = path.substr(q + 1); path = path.substr(0, q); }

        std::string resp;
        std::lock_guard<std::mutex> lock(api_mutex);

        if (!request_allowed(req)) {
            resp = http_response(403, "Forbidden", "{\"ok\":false,\"error\":\"forbidden\"}");
        } else if (method == "OPTIONS") {
            resp = http_response(204, "No Content", "");
        } else if (method == "GET" && (path == "/" || path == "/index.html")) {
            std::string html = read_file_text(ui_dir + np("\\index.html"));
            resp = html.empty() ? http_response(404, "Not Found", "UI not found", "text/plain")
                                : http_response(200, "OK", html, "text/html; charset=utf-8");
        } else if (method == "GET" && (path == "/setup" || path == "/setup.html")) {
            std::string html = read_file_text(ui_dir + np("\\setup.html"));
            resp = html.empty() ? http_response(404, "Not Found", "Setup not found", "text/plain")
                                : http_response(200, "OK", html, "text/html; charset=utf-8");
        } else if ((method == "GET" && path == "/api/usb/devices") ||
                   (method == "POST" && (path == "/api/usb/attach" || path == "/api/usb/detach"))) {
            if (method == "GET") {
                const std::string list = usb_bridge.list_json();
                resp = list.empty() ? http_response(503, "Service Unavailable", "{\"ok\":false,\"error\":\"USB support is unavailable in this runtime.\"}")
                                    : http_response(200, "OK", list);
            } else {
                unsigned bus = 0, address = 0, product = 0, vendor = 0x05ac; std::string extra, error;
                std::istringstream body(extract_http_body(req));
                bool valid = bool(body >> bus >> address >> product) && bus <= 255 && address <= 255 && product <= 65535;
                if (valid && (body >> vendor)) valid = vendor <= 65535 && !(body >> extra);
                if (!valid) {
                    resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"Device unavailable. Refresh the list and start macOS.\"}");
                } else if (usb_bridge.change(path == "/api/usb/attach", bus, address, product, vendor, error)) {
                    resp = http_response(200, "OK", "{\"ok\":true}");
                } else {
                    std::cerr << "[wsmd] USB change failed: " << error << "\n";
                    resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
                }
            }
        } else if (method == "GET" && path == "/api/setup/plan") {
            auto p = provisioner.plan();
            const auto storage_utf8 = wsm::runtime::runtime_storage_path(wsm_root).u8string();
            std::ostringstream o;
            o << "{\"platform\":\"" << kPlatform << "\",\"reuse_installer\":" << (p.reuse_installer ? "true" : "false")
              << ",\"whpx_ready\":" << (p.whpx_ready ? "true" : "false")
              << ",\"whpx_problem\":\"" << json_escape_str(p.whpx_problem) << "\""
              << ",\"emulated\":" << (p.emulated ? "true" : "false")
              << ",\"macos_name\":\"" << json_escape_str(p.macos_name) << "\""
              << ",\"download_bytes\":" << p.download_bytes
              << ",\"disk_needed_bytes\":" << p.disk_needed_bytes
              << ",\"free_bytes\":" << p.free_bytes
              << ",\"drive\":\"" << json_escape_str(p.drive) << "\""
              << ",\"drive_kind\":\"" << p.drive_kind << "\""
              << ",\"fast_drive\":\"" << json_escape_str(p.fast_drive) << "\""
              << ",\"fast_drive_kind\":\"" << p.fast_drive_kind << "\""
              << ",\"fast_drive_free\":" << p.fast_drive_free
              << ",\"storage_path\":\"" << json_escape_str(std::string(reinterpret_cast<const char*>(storage_utf8.data()), storage_utf8.size())) << "\""
              << ",\"storage_custom\":" << (std::filesystem::exists(std::filesystem::path(wsm_root) / "runtime" / "config" / "storage-path.txt") ? "true" : "false")
              << ",\"storage_notice\":\"" << json_escape_str(storage_notice) << "\""
              << ",\"installer_required\":" << (p.installer_required ? "true" : "false")
#ifndef _WIN32
              // What the user runs to make the installer; WSM never starts it.
              << ",\"installer_command\":\"" << json_escape_str(p.installer_required ? wsm::runtime::installer_command(wsm_root) : "") << "\""
#endif
              << ",\"minutes\":" << p.minutes << "}";
            resp = http_response(200, "OK", o.str());
#ifndef _WIN32
        } else if (method == "GET" && path == "/api/setup/checks") {
            resp = http_response(200, "OK", "{\"checks\":" + wsm::runtime::host_checks_json(wsm::runtime::host_checks(wsm_root)) + "}");
#endif
        } else if (method == "POST" && path == "/api/setup/storage") {
            std::string error;
            if (provisioner.busy() || runtime.status().pid || std::filesystem::exists(wsm_root + np("\\runtime\\config\\setup-running"))) {
                error = "Stop setup before changing its storage location.";
            } else {
                const auto selected = pick_storage_folder();
                if (selected.empty()) {
                    resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
                } else if (wsm::runtime::select_runtime_storage(wsm_root, chosen_path(selected) / "WSM-Runtime", error)) {
                    resp = http_response(200, "OK", "{\"ok\":true}");
                }
            }
            if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
        } else if (method == "POST" && path == "/api/setup/open-existing") {
            // Setup > "Open an existing runtime…" (#235): a runtime WSM made before, instead of installing.
            std::string error, opened;
            if (provisioner.busy() || runtime.status().pid || std::filesystem::exists(wsm_root + np("\\runtime\\config\\setup-running"))) {
                error = "Stop setup before opening another runtime.";
            } else {
#ifdef _WIN32
                const auto selected = pick_storage_folder(L"Choose the folder of an existing WSM macOS runtime (or the WSM folder it came from)");
#else
                const auto selected = pick_storage_folder("Choose the folder of an existing WSM macOS runtime (or the WSM folder it came from)");
#endif
                if (selected.empty()) {
                    resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
                } else if (wsm::runtime::open_existing_runtime(wsm_root, chosen_path(selected), error, opened)) {
                    wsm::core::LogTo(wsm_root, "runtime.log", wsm::core::LogLevel::Info, "setup") << "Opened the existing runtime at " << opened << "\n";
                    // Start it now: the dashboard shows it like an installed runtime.
                    std::thread([&runtime] { std::string e; runtime.ensure_running(e); }).detach();
                    resp = http_response(200, "OK", "{\"ok\":true,\"path\":\"" + json_escape_str(opened) + "\"}");
                }
            }
            if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
        } else if (method == "POST" && path == "/api/setup/installer") {
            std::string error;
            if (provisioner.busy() || std::filesystem::exists(wsm_root + np("\\runtime\\config\\setup-running"))) {
                error = "Stop setup before choosing another installer.";
            } else {
                const auto selected = pick_installer_file();
                std::error_code ec;
                const auto file = chosen_path(selected);
                if (selected.empty()) {
                    resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
                } else if (!wsm::runtime::usable_installer_name([&] { const auto u = file.filename().u8string(); return std::string(u.begin(), u.end()); }())) {
                    error = "That isn't a macOS offline installer made by WSM (its name looks like macOS-Tahoe-26.7.3-25G342-offline-installer.img).";
                } else if (std::filesystem::file_size(file, ec) <= 10ull * 1000 * 1000 * 1000 || ec) {
                    error = "That installer is incomplete (a whole one is 13-20 GB).";
                } else if ([&] { try { (void)file.string(); return false; } catch (...) { return true; } }()) {
                    // Saved, it threw in every later setup plan; the runtime tools can't open it either.
                    error = "WSM can't use a file whose folder names have characters Windows doesn't support for older programs. "
                            "Move the installer to a folder with a plain name, such as C:\\WSM-Installers, and choose it there.";
                } else {
                    std::ofstream(wsm_root + np("\\runtime\\config\\installer-path.txt"), std::ios::binary | std::ios::trunc) << selected << "\n";
                    resp = http_response(200, "OK", "{\"ok\":true}");
                }
            }
            if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
        } else if (method == "POST" && path == "/api/setup/storage/reset") {
            std::string error;
            if (provisioner.busy() || runtime.status().pid || std::filesystem::exists(wsm_root + np("\\runtime\\config\\setup-running")))
                error = "Stop setup before changing its storage location.";
            else if (wsm::runtime::reset_runtime_storage(wsm_root, error))
                resp = http_response(200, "OK", "{\"ok\":true}");
            if (!error.empty()) resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
        } else if (method == "GET" && path == "/api/setup/progress") {
            resp = http_response(200, "OK", provisioner.to_json());
        } else if (method == "POST" && path == "/api/setup/begin") {
            std::string body = extract_http_body(req);
            bool accepted = body.find("\"license_accepted\":true") != std::string::npos;
            std::string err;
            if (provisioner.begin(accepted, err)) resp = http_response(200, "OK", "{\"ok\":true}");
            else resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(err) + "\"}");
        } else if (method == "POST" && path == "/api/setup/repair") {
            // Re-runs macOS's first-boot setup for WSM (account, key, auto-login, sudo) on an
            // installed runtime. Body: "<vm> <ssh port>" (default "wsm-default 2222"); another
            // VM is for testing the step on a copy. Progress: GET /api/setup/progress.
            std::string body = extract_http_body(req), vm_name = "wsm-default";
            int port = 2222;
            {
                std::istringstream in(body);
                std::string v; int p = 0;
                if (in >> v) vm_name = v;
                if (in >> p && p > 0 && p < 65536) port = p;
            }
            bool safe = !vm_name.empty() && vm_name.size() < 40;
            for (char c : vm_name) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) safe = false;
            std::string err = safe ? "" : "Bad runtime name.";
            if (safe && provisioner.repair_first_boot(vm_name, port, err)) resp = http_response(200, "OK", "{\"ok\":true}");
            else resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(err) + "\"}");
        } else if (method == "GET" && path.rfind("/ui/", 0) == 0 &&
                   path.find("..") == std::string::npos && path.find('\\') == std::string::npos &&
                   std::filesystem::is_regular_file(ui_dir + np("\\") + path.substr(4))) {
            // Any file of the UI folder (styles, scripts, images), typed by extension.
            std::string name = path.substr(4);
            std::ifstream f(ui_dir + np("\\") + name, std::ios::binary);
            std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            auto ext = std::filesystem::path(name).extension().string();
            const char* ct = ext == ".css" ? "text/css; charset=utf-8"
                           : ext == ".js" ? "application/javascript; charset=utf-8"
                           : ext == ".png" ? "image/png"
                           : ext == ".svg" ? "image/svg+xml"
                           : ext == ".webp" ? "image/webp" : "application/octet-stream";
            resp = http_response(200, "OK", data, ct);
        } else if (method == "GET" && path == "/ui/setup.js") {
            resp = http_response(200, "OK", read_file_text(ui_dir + np("\\setup.js")), "application/javascript; charset=utf-8");
        } else if (method == "GET" && path == "/api/apps/icon") {
            std::string id = query.rfind("id=", 0) == 0 ? url_decode(query.substr(3)) : "";
            wsm::runtime::AppBundleInfo info;
            std::string png;
            if (!id.empty() && apps.find(id, info)) png = icon_png_cached(wsm_root, info);
            // Apps that ship with macOS have icons before they are added (#141).
            bool safe_id = !id.empty() && id.size() < 200;
            for (char c : id) safe_id &= std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_';
            if (png.empty() && safe_id) png = read_file_text(wsm_root + np("\\runtime\\apps\\icons\\system\\") + id + ".png");
            resp = png.empty() ? http_response(404, "Not Found", "", "text/plain")
                               : http_response(200, "OK", png, "image/png");
        } else if (method == "POST" && path == "/api/diagnostics/export") {
            std::string out;
            bool ok = export_diagnostics(wsm_root, out);
            wsm::core::log_event(wsm_root, ok ? wsm::core::LogLevel::Info : wsm::core::LogLevel::Warn, "wsm",
                                 ok ? "diagnostic report saved: " + out : "the diagnostic report couldn't be saved");
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") +
                                 ",\"path\":\"" + json_escape_str(out) + "\"}");
        } else if (method == "GET" && path == "/ui/styles.css") {
            resp = http_response(200, "OK", read_file_text(ui_dir + np("\\styles.css")), "text/css; charset=utf-8");
        } else if (method == "GET" && (path == "/ui/app.js" || path == "/ui/i18n.js")) {
            resp = http_response(200, "OK", read_file_text(ui_dir + (path == "/ui/i18n.js" ? np("\\i18n.js") : np("\\app.js"))), "application/javascript; charset=utf-8");
        } else if (method == "GET" && path == "/api/health") {
            resp = http_response(200, "OK", std::string("{\"status\":\"ok\",\"version\":\"0.1.0\",\"service\":\"wsmd\",\"platform\":\"") + kPlatform + "\"}");
        } else if (method == "GET" && path == "/api/share") {
            resp = http_response(200, "OK", std::string("{\"enabled\":") + (share.enabled() ? "true" : "false") +
                                 ",\"mac_path\":\"" + kMacPath + "\"}");
        } else if (method == "POST" && path == "/api/share") {
            // Body "on" / "off": the Windows drives in Mac apps.
            bool on = extract_http_body(req).find("on") != std::string::npos;
            std::error_code rec;
            if (on) std::filesystem::remove(share_off_file, rec);
            else std::ofstream(share_off_file) << "off\n";
            share.set_enabled(on);
            streamer.set_share(share.guest_url(), on);
            resp = http_response(200, "OK", std::string("{\"ok\":true,\"enabled\":") + (on ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/system/storage") {
            // Follow links: the runtime's disk may live on another drive than WSM itself.
            std::string where = wsm_root;
#ifdef _WIN32
            HANDLE fh = CreateFileA((wsm_root + "\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2").c_str(), 0,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (fh != INVALID_HANDLE_VALUE) {
                char fin[MAX_PATH * 2] = {};
                DWORD fl = GetFinalPathNameByHandleA(fh, fin, sizeof(fin), FILE_NAME_NORMALIZED);
                if (fl > 6 && fl < sizeof(fin)) where = std::string(fin).substr(std::string(fin).rfind("\\\\?\\", 0) == 0 ? 4 : 0);   // drop the \\?\ prefix
                CloseHandle(fh);
            }
#else
            {
                std::error_code link_ec;
                const auto disk = std::filesystem::canonical(wsm_root + "/runtime/reims-ctl/vms/wsm-default/disk.qcow2", link_ec);
                if (!link_ec) where = disk.string();
            }
#endif
            auto st = probe_storage(where);
            bool slow = st.spinning;   // a USB SSD is fine; a spinning disk is what hurts
#ifdef _WIN32
            const std::string drive = where.substr(0, 2);
#else
            const std::string drive = wsm::runtime::volume_of(where).point;
#endif
            resp = http_response(200, "OK", "{\"drive\":\"" + json_escape_str(drive) + "\",\"bus\":\"" + st.bus +
                                 "\",\"spinning\":" + (st.spinning ? "true" : "false") + ",\"slow\":" + (slow ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/system") {
            auto rep = wsm::core::probe_host_system(wsm_root);
            resp = http_response(200, "OK", wsm::core::host_report_to_json(rep));
        } else if (method == "GET" && path == "/api/vm/status") {
            auto st = vm.status(guest_bridge.is_connected());
            auto rt = runtime.status();
            std::ostringstream body;
            // Runtime state comes from the single runtime owner (reims-ctl); "ready" additionally
            // requires the in-guest helper to be connected.
            std::string state = wsm::runtime::rt_state_name(rt.state);
            if (rt.state == wsm::runtime::RtState::Running && !streamer.desktop_ready()) state = "waiting_for_guest";
            if (rt.state == wsm::runtime::RtState::Running && streamer.setup_active() && streamer.setup_needs_attention()) state = "setup_attention";
            body << "{\"platform\":\"" << kPlatform << "\",\"state\":\"" << state << "\",\"working_set_mb\":" << rt.working_set_mb
                 << ",\"legacy_state\":\"" << vm_state_to_string(st.state)
                 << "\",\"pid\":" << rt.pid
                 << ",\"exit_code\":" << st.last_exit_code
                 << ",\"uptime_ms\":" << st.uptime_ms
                 << ",\"qmp_reachable\":" << (rt.qmp_reachable ? "true" : "false")
                 << ",\"guest_connected\":" << (streamer.watching() ? "true" : "false")
                 << ",\"open_windows\":" << streamer.window_count()
                 << ",\"last_error\":\"" << json_escape_str(st.last_error) << "\""
                 << ",\"qemu_log_tail\":\"" << json_escape_str(vm.read_qemu_log_tail(25)) << "\""
                 << ",\"vcpus\":" << runtime_size().first
                 << ",\"ram_mb\":" << runtime_size().second
                 << ",\"headless\":" << (vm_cfg.headless ? "true" : "false")
                 << ",\"reims_vgpu\":" << (vm_cfg.enable_reims_vgpu ? "true" : "false")
                 << ",\"compositor_gpu\":\"" << json_escape_str(compositor.gpu_adapter_name())
                 << "\",\"audio_device\":\"" << json_escape_str(audio.device_name())
                 << "\"}";
            resp = http_response(200, "OK", body.str());
        } else if (method == "GET" && path == "/api/vm/log") {
            resp = http_response(200, "OK", "{\"log\":\"" + json_escape_str(vm.read_qemu_log_tail(100)) + "\"}");
        } else if (method == "POST" && path == "/api/vm/start") {
            ++foreground_requests;
            std::string start_err;
            uint64_t ms = 0;
            if (runtime.ensure_running(start_err, &ms)) {
                resp = http_response(200, "OK", "{\"ok\":true,\"state\":\"" + std::string(wsm::runtime::rt_state_name(runtime.status().state)) + "\",\"ms\":" + std::to_string(ms) + "}");
            } else {
                resp = http_response(500, "Internal Server Error",
                                     "{\"ok\":false,\"error\":\"" + json_escape_str(start_err) + "\"}");
            }
        } else if (method == "POST" && path == "/api/vm/sleep") {
            // Pause: no CPU use, apps open again in seconds.
            std::string e; bool ok = runtime.pause(e);
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/vm/stop") {
            // A real OS shutdown first: macOS's normal "quit apps" shutdown waits forever on an
            // unsaved-document dialog nobody can see, and then the runtime gets powered off.
            if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
            std::string e; bool ok = runtime.shutdown(e);
            resp = http_response(ok ? 200 : 500, ok ? "OK" : "Internal Server Error", ok ? "{\"ok\":true,\"state\":\"stopped\"}" : "{\"ok\":false,\"error\":\"" + json_escape_str(e) + "\"}");
        } else if (method == "GET" && path == "/api/settings/auto-start") {
            resp = http_response(200, "OK", std::string("{\"enabled\":") + (std::filesystem::exists(auto_start_file) ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/settings/auto-start") {
            const std::string value = extract_http_body(req);
            if (value != "on" && value != "off") resp = http_response(400, "Bad Request", "{\"ok\":false}");
            else {
                const bool enabled = value == "on";
                std::error_code ec;
                if (enabled) { std::filesystem::create_directories(std::filesystem::path(auto_start_file).parent_path(), ec); }
                bool ok = !ec && configure_startup(enabled);
                if (ok && enabled) { std::ofstream f(auto_start_file); ok = static_cast<bool>(f); }
                else if (ok) { std::filesystem::remove(auto_start_file, ec); ok = !ec; }
                if (!ok && enabled) configure_startup(false);
                resp = http_response(ok ? 200 : 500, ok ? "OK" : "Internal Server Error", ok ? "{\"ok\":true}" : "{\"ok\":false}");
            }
        } else if (method == "GET" && path == "/api/settings/ui-scale") {
            resp = http_response(200, "OK", "{\"setting\":\"" + ui_scale_setting() + "\",\"scale\":" +
                                 std::to_string(static_cast<int>(std::lround(compositor.ui_scale() * 100))) +
                                 ",\"windows\":" + std::to_string(static_cast<int>(std::lround(host_scale() * 100))) + "}");
        } else if (method == "POST" && path == "/api/settings/ui-scale") {
            std::string value = extract_http_body(req);
            const int pct = std::atoi(value.c_str());
            if (value == "auto" || (pct >= 100 && pct <= 300 && pct % 25 == 0)) {
                std::error_code uec;
                std::filesystem::create_directories(wsm_root + np("\\runtime\\config"), uec);
                std::ofstream(wsm_root + np("\\runtime\\config\\ui-scale")) << (value == "auto" ? "auto" : std::to_string(pct)) << "\n";
                apply_ui_scale();
                resp = http_response(200, "OK", "{\"ok\":true}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false}");
            }
        } else if (method == "GET" && path == "/api/settings/idle-shutdown") {
            resp = http_response(200, "OK", std::string("{\"enabled\":") +
                                 (std::filesystem::exists(wsm_root + np("\\runtime\\config\\idle-shutdown")) ? "true" : "false") +
                                 ",\"host_mib\":" + std::to_string(host_memory().total_bytes >> 20) + "}");
        } else if (method == "POST" && path == "/api/settings/idle-shutdown") {
            const std::string value = extract_http_body(req);
            std::error_code iec;
            const std::string marker = wsm_root + np("\\runtime\\config\\idle-shutdown");
            if (value == "on") { std::filesystem::create_directories(wsm_root + np("\\runtime\\config"), iec); std::ofstream(marker) << "on\n"; }
            else if (value == "off") std::filesystem::remove(marker, iec);
            resp = value == "on" || value == "off" ? http_response(200, "OK", "{\"ok\":true}") : http_response(400, "Bad Request", "{\"ok\":false}");
        } else if (method == "GET" && path == "/api/settings/desktop-mode") {
            // gpu_desktop is there on Linux once macOS is installed: whether that mode is on.
            std::string gpu_mode;
#ifndef _WIN32
            if (std::filesystem::exists(wsm_root + "/runtime/config/runtime-ready.json"))
                gpu_mode = std::string(",\"gpu_desktop\":") + (runtime.gpu_desktop() ? "true" : "false");
#endif
            resp = http_response(200, "OK", std::string("{\"enabled\":") + (streamer.desktop_mode() ? "true" : "false") + gpu_mode + "}");
        } else if (method == "POST" && path == "/api/settings/desktop-mode") {
            // The whole macOS screen in one window instead of a Windows window per Mac window.
            const std::string value = extract_http_body(req);
            if (value == "on" && runtime.gpu_desktop()) {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Turn off GPU desktop first.\"}");
            } else if (value == "on" || value == "off") {
                streamer.set_desktop_mode(value == "on");
                resp = http_response(200, "OK", "{\"ok\":true}");
            } else resp = http_response(400, "Bad Request", "{\"ok\":false}");
        } else if (method == "POST" && path == "/api/settings/gpu-desktop") {
            // The engine's own window for the whole macOS desktop (Linux). macOS restarts for it.
            const std::string value = extract_http_body(req);
            std::string mode_err;
            const bool was_running = runtime.status().pid != 0;
            if (value != "on" && value != "off") resp = http_response(400, "Bad Request", "{\"ok\":false}");
            else if (installer.busy() || provisioner.busy() || macos27_builder.busy())
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Wait until setup or the app installation has finished.\"}");
            else if (runtime.set_gpu_desktop(value == "on", mode_err,
                         [&] { if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000); })) {
                streamer.set_gpu_desktop(runtime.gpu_desktop());
                if (value == "on") streamer.set_desktop_mode(false);   // one or the other
                if (was_running) std::thread([&runtime, wsm_root] {
                    std::string e;
                    if (!runtime.ensure_running(e))
                        wsm::core::LogTo(wsm_root, "runtime.log", wsm::core::LogLevel::Error, "runtime") << "restart for GPU desktop: " << e << "\n";
                }).detach();
                resp = http_response(200, "OK", std::string("{\"ok\":true,\"restarting\":") + (was_running ? "true" : "false") + "}");
            } else resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(mode_err) + "\"}");
        } else if (method == "POST" && path == "/api/desktop/open") {
            // Desktop mode's window, started or resumed like an app.
            std::string start_err;
            const bool was_running = runtime.status().state == wsm::runtime::RtState::Running;
            const bool ok = runtime.ensure_running(start_err);
            if (!was_running || !streamer.watching()) streamer.kick();
            streamer.show_desktop();
            // GPU desktop mode: the engine opened its window itself, and it stays for as long as macOS runs.
            resp = ok ? http_response(200, "OK", !runtime.gpu_desktop() ? "{\"ok\":true}"
                                      : was_running ? "{\"ok\":true,\"own_window\":\"open\"}" : "{\"ok\":true,\"own_window\":\"starting\"}")
                      : http_response(500, "Internal Server Error", "{\"ok\":false,\"error\":\"" + json_escape_str(start_err) + "\"}");
        } else if (method == "POST" && path == "/api/desktop/drop") {
            // The engine's window posts the files dropped on it (REIMS_VGPU_WINDOW_HOST_DROP_URL).
            std::vector<std::filesystem::path> files;
            for (const auto& p : json_strings_of(extract_http_body(req), "paths")) {
                std::error_code drop_ec;
                std::filesystem::path f(p);
                if (f.is_absolute() && std::filesystem::exists(f, drop_ec) && files.size() < 200) files.push_back(std::move(f));
            }
            const bool ok = !files.empty() && streamer.watching();
#ifndef _WIN32
            // One disk image or package is an app to install, as in the app library; the result
            // comes as a notification, since the library may not be open.
            std::string ext = files.empty() ? std::string() : files.front().extension().string();
            for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ok && files.size() == 1 && (ext == ".dmg" || ext == ".pkg" || ext == ".mpkg" || ext == ".xip")) {
                if (const uint64_t job = installer.start(files.front().string(), true)) {
                    files.clear();
                    std::thread([&installer, job] {
                        wsm::platform::notify("WSM", "Installing " + installer.status().file + " in macOS…");
                        for (;;) {
                            sleep_ms(1000);
                            const auto st = installer.status();
                            if (st.job != job) return;
                            if (st.running) continue;
                            wsm::platform::notify("WSM", st.ok ? st.stage : st.error);
                            return;
                        }
                    }).detach();
                }
            }
#endif
            if (ok && !files.empty()) streamer.drop_on_desktop(std::move(files));
            resp = ok ? http_response(200, "OK", "{\"ok\":true}")
                      : http_response(409, "Conflict", "{\"ok\":false,\"error\":\"macOS isn't ready, or there is no such file.\"}");
        } else if (method == "GET" && path == "/api/settings/start-menu-folder") {
            resp = http_response(200, "OK", std::string("{\"enabled\":") +
                                 (wsm::runtime::start_menu_folder_enabled() ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/settings/start-menu-folder") {
            // Mac apps at the Start menu's top level (default) or in a "WSM Apps" folder (#183):
            // every app's shortcut moves now (as `wsm relink-shortcuts` does).
            const std::string value = extract_http_body(req);
            std::error_code sec;
            const std::string marker = wsm_root + np("\\runtime\\config\\start-menu-folder");
            if (value == "on") { std::filesystem::create_directories(wsm_root + np("\\runtime\\config"), sec); std::ofstream(marker) << "on\n"; }
            else if (value == "off") std::filesystem::remove(marker, sec);
            if (value == "on" || value == "off") {
                std::vector<wsm::runtime::AppBundleInfo> list;
                list = apps.list();   // apps_mu is held for the whole request (apps_lock); locking it again throws
                std::thread([list, wsm_root] {
                    for (const auto& a : list) {
                        wsm::runtime::remove_app_shortcuts(a.name, a.id);
                        const std::string ico = wsm_root + np("\\runtime\\apps\\icons\\") + a.id + ".ico";
                        std::string lnk;
                        wsm::runtime::create_app_start_menu_shortcut(a.name, a.id, std::filesystem::exists(ico) ? ico : std::string(), lnk);
                    }
                }).detach();
                resp = http_response(200, "OK", "{\"ok\":true}");
            } else resp = http_response(400, "Bad Request", "{\"ok\":false}");
        } else if (method == "GET" && path == "/api/settings/resources") {
            int cpus = 4; uint64_t mib = 5120;
            runtime.resources(cpus, mib);
            const uint64_t host_mib = host_memory().total_bytes >> 20;
            const int host_cpus = ::host_cpus();
            // Leave Windows at least 4 GB (or a third of a small PC's memory); macOS needs 4 GB.
            const uint64_t max_mib = std::max<uint64_t>(4096, std::min<uint64_t>(host_mib - std::max<uint64_t>(4096, host_mib / 3), 65536)) / 1024 * 1024;
            const int max_cpus = std::max(2, std::min(host_cpus, 16));
            resp = http_response(200, "OK", "{\"cpus\":" + std::to_string(cpus) + ",\"memory_mib\":" + std::to_string(mib) +
                                 ",\"host_cpus\":" + std::to_string(host_cpus) + ",\"host_mib\":" + std::to_string(host_mib) +
                                 ",\"max_cpus\":" + std::to_string(max_cpus) + ",\"max_mib\":" + std::to_string(max_mib) +
                                 ",\"running\":" + (runtime.status().pid ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/settings/resources") {
            // Body: "<cpus> <memory MiB>". Checked against this PC; applied at the next start.
            std::istringstream in(extract_http_body(req));
            long long cpus = 0, mib = 0;
            in >> cpus >> mib;
            const uint64_t host_mib = host_memory().total_bytes >> 20;
            const long long host_cpus = ::host_cpus();
            const long long max_mib = static_cast<long long>(std::max<uint64_t>(4096, std::min<uint64_t>(host_mib - std::max<uint64_t>(4096, host_mib / 3), 65536)));
            std::string res_err;
            if (cpus < 2 || cpus > std::min<long long>(16, std::max<long long>(2, host_cpus))) res_err = "Choose between 2 and " + std::to_string(std::min<long long>(16, std::max<long long>(2, host_cpus))) + " CPU cores.";
            else if (mib < 4096 || mib > max_mib) res_err = "Choose between 4 GB and " + std::to_string(max_mib / 1024) + " GB of memory.";
            if (res_err.empty() && runtime.set_resources(static_cast<int>(cpus), static_cast<uint64_t>(mib / 256 * 256), res_err)) {
                const bool running = runtime.status().pid != 0;
                resp = http_response(200, "OK", std::string("{\"ok\":true,\"restart_needed\":") + (running ? "true" : "false") + "}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(res_err) + "\"}");
            }
        } else if (method == "GET" && path == "/api/settings/display") {
            // The Mac screen's size (#165). Mac windows can be at most this big, and macOS draws
            // a sharp HiDPI desktop on its own from 3840 pixels wide.
            const auto [screen_w, screen_h] = host_screen();
            resp = http_response(200, "OK", "{\"resolution\":\"" + runtime.display_resolution() + "\",\"host_width\":" +
                                 std::to_string(screen_w) + ",\"host_height\":" + std::to_string(screen_h) + "}");
        } else if (method == "POST" && path == "/api/settings/display") {
            // 16:9 and 16:10 sizes; smaller ones let Mac mode (#223) fill a small monitor.
            static const char* kSizes[] = {"1280x720", "1280x800", "1440x900", "1600x900", "1680x1050", "1920x1080",
                                           "1920x1200", "2560x1440", "2560x1600", "2880x1800", "3200x1800", "3840x2160", "3840x2400"};
            const std::string want = extract_http_body(req);
            const auto [screen_w, screen_h] = host_screen();
            const bool host_size = screen_w >= 1024 && screen_w <= 3840 && screen_h >= 720 && screen_h <= 2400 &&
                                   want == std::to_string(screen_w) + "x" + std::to_string(screen_h);
            std::string disp_err;
            if (!host_size && std::find(std::begin(kSizes), std::end(kSizes), want) == std::end(kSizes)) disp_err = "Choose one of the listed screen sizes.";
            if (disp_err.empty() && runtime.set_display_resolution(want, disp_err)) {
                const bool running = runtime.status().pid != 0;
                resp = http_response(200, "OK", std::string("{\"ok\":true,\"restart_needed\":") + (running ? "true" : "false") + "}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(disp_err) + "\"}");
            }
        } else if (method == "GET" && path == "/api/settings/graphics") {
            // GPU acceleration or compatible graphics (graphics_fallback.hpp), why WSM switched,
            // and what helps a GPU that keeps losing its device.
            static const wsm::core::GpuAdapterInfo gpu = wsm::core::probe_primary_gpu();
            std::string fallback = read_file_text(wsm_root + np("\\runtime\\config\\graphics-fallback.json"));
            while (!fallback.empty() && (fallback.back() == '\n' || fallback.back() == '\r')) fallback.pop_back();
            long long losses = 0;
            { std::istringstream in(read_file_text(wsm_root + np("\\runtime\\config\\gpu-lost"))); in >> losses; }
            const bool installed = std::filesystem::exists(runtime.vm_dir() + np("\\vm.toml"));
            resp = http_response(200, "OK",
                "{\"installed\":" + std::string(installed ? "true" : "false") +
                ",\"mode\":\"" + json_escape_str(installed ? runtime.graphics() : std::string("reims-vgpu")) + "\"" +
                ",\"macos27\":" + (installed && runtime.is_macos27() ? "true" : "false") +
                ",\"fallback\":" + (fallback.empty() ? "null" : fallback) +
                ",\"gpu_lost\":" + std::to_string(losses) +
                ",\"gpu\":\"" + json_escape_str(gpu.name) + "\"" +
                ",\"vram_mb\":" + std::to_string(gpu.dedicated_vram_bytes >> 20) +
                ",\"hint\":\"" + json_escape_str(wsm::runtime::gpu_memory_hint(gpu.vendor_id, gpu.dedicated_vram_bytes)) + "\"}");
        } else if (method == "POST" && path == "/api/settings/graphics") {
            const std::string body = extract_http_body(req);
            const std::string want = body.find("vmware-svga") != std::string::npos ? "vmware-svga"
                                   : body.find("reims-vgpu") != std::string::npos ? "reims-vgpu" : "";
            std::string gfx_err;
            if (want.empty()) gfx_err = "Choose GPU acceleration or compatible graphics.";
            const bool was_running = runtime.status().pid != 0;
            const auto ask_macos = [&] { if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000); };
            if (gfx_err.empty() && runtime.set_graphics(want, gfx_err, ask_macos)) {
                if (want == "reims-vgpu") {
                    std::error_code rec;
                    std::filesystem::remove(wsm_root + np("\\runtime\\config\\gpu-lost"), rec);
                }
                if (was_running) std::thread([&runtime] { std::string e; runtime.ensure_running(e); }).detach();
                resp = http_response(200, "OK", "{\"ok\":true,\"mode\":\"" + want + "\"}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(gfx_err) + "\"}");
            }
        } else if (method == "GET" && path == "/api/update/status") {
            resp = http_response(200, "OK", updater.state_json());
        } else if (method == "POST" && path == "/api/update/check") {
            updater.check_async();
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "POST" && path == "/api/update/auto") {
            const std::string value = extract_http_body(req);
            if (value != "on" && value != "off") resp = http_response(400, "Bad Request", "{\"ok\":false}");
            else { updater.set_automatic(value == "on"); resp = http_response(200, "OK", "{\"ok\":true}"); }
        } else if (method == "POST" && path == "/api/update/install") {
            // The installer replaces WSM's programs only while macOS is stopped: shut it down
            // the same way Settings > Shut down does, then hand over to the installer.
            std::string upd_err;
            if (provisioner.busy() || installer.busy()) upd_err = "Wait until setup or the app installation has finished.";
            else if (macos27_builder.busy()) upd_err = "Wait until macOS 27 is built.";
            if (upd_err.empty() && runtime.status().pid) {
                if (streamer.watching()) streamer.quick("sudo shutdown -h now", nullptr, 5000);
                if (!runtime.shutdown(upd_err) && upd_err.empty()) upd_err = "macOS didn't shut down.";
            }
            if (upd_err.empty() && updater.install(upd_err)) resp = http_response(200, "OK", "{\"ok\":true}");
            else resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(upd_err) + "\"}");
        } else if (method == "GET" && path == "/api/macos27/status") {
            std::string saved = read_file_text(wsm_root + np("\\runtime\\config\\macos27.json"));
            while (!saved.empty() && (saved.back() == '\n' || saved.back() == '\r')) saved.pop_back();
            std::lock_guard<std::mutex> l(macos27_job().m);
            resp = http_response(200, "OK", "{\"busy\":" + std::string(macos27_job().busy ? "true" : "false") +
                                 ",\"phase\":\"" + macos27_job().phase + "\",\"last\":" + (saved.empty() ? "null" : saved) + "}");
        } else if (method == "POST" && (path == "/api/macos27/check" || path == "/api/macos27/remove-26")) {
            // check: a dry run inside macOS (lists 26's volumes). remove-26: deletes them, keeps
            // 26's Recovery, then schedules the disk compaction that gives the space to Windows.
            const bool apply = path == "/api/macos27/remove-26";
            const std::string vm_dir = wsm_root + np("\\runtime\\reims-ctl\\vms\\wsm-default");
            std::string error;
            if (!streamer.watching()) error = "Start macOS first.";
            else if (macos27_builder.busy()) error = "WSM is still working on macOS 27. Try again when it has finished.";
            else if (apply && extract_http_body(req).find("\"confirm\":true") == std::string::npos) error = "Confirm the removal first.";
            else if (apply && !std::filesystem::exists(vm_dir + np("\\") + wsm::runtime::kRecoveryOpenCore))
                // Without 26's OpenCore configuration WSM couldn't start Recovery any more, and
                // Recovery is how it repairs a runtime it can't sign in to.
                error = "This runtime has no Recovery start-up file (" + std::string(wsm::runtime::kRecoveryOpenCore) + "), so macOS 26 stays.";
            if (error.empty()) {
                std::lock_guard<std::mutex> l(macos27_job().m);
                if (macos27_job().busy) error = "macOS 27 is already being checked or changed.";
                else { macos27_job().busy = true; macos27_job().phase = apply ? "removing" : "checking"; }
            }
            if (!error.empty()) {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
            } else {
                std::thread([&streamer, wsm_root, vm_dir, apply] {
                    std::string version, out;
                    wsm::runtime::Remove26Report r;
                    streamer.guest_exec("sw_vers -productVersion", &version, 30000);
                    while (!version.empty() && (version.back() == '\n' || version.back() == '\r' || version.back() == ' ')) version.pop_back();
                    const bool is27 = wsm::runtime::is_macos27_or_later(version);
                    if (!is27) {
                        r.nothing = true; r.ok = true;
                    } else if (!streamer.copy_to_guest(wsm::core::wsm_asset(wsm_root, std::string("src/wsm-guest/macos27/") + wsm::runtime::kRemove26Script),
                                                       std::string("Library/Caches/WSM/") + wsm::runtime::kRemove26Script)) {
                        r.error = "WSM couldn't copy its removal script into macOS.";
                    } else {
                        // Deleting 60 GB of volumes takes ~4 minutes on a settled system, ~20 while
                        // macOS is still starting.
                        streamer.guest_exec(std::string("sudo -n bash ~/Library/Caches/WSM/") + wsm::runtime::kRemove26Script +
                                            (apply ? " --apply" : ""), &out, (apply ? 60 : 5) * 60 * 1000);
                        r = wsm::runtime::parse_remove26_output(out);
                        if (apply && r.ok && !r.nothing)
                            std::ofstream(wsm_root + np("\\runtime\\config\\compact-pending")) << "asked\n";   // compact_requested() accepts only this
                    }
                    std::ofstream(wsm_root + np("\\runtime\\config\\macos27.json"), std::ios::trunc)
                        << macos27_report_json(is27, version, r, apply,
                                               std::filesystem::exists(vm_dir + np("\\") + wsm::runtime::kRecoveryOpenCore)) << "\n";
                    std::lock_guard<std::mutex> l(macos27_job().m);
                    macos27_job().busy = false; macos27_job().phase.clear();
                }).detach();
                resp = http_response(202, "Accepted", "{\"ok\":true}");
            }
        } else if (method == "POST" && path == "/api/macos27/license") {
            // A fixed address, nothing from the request: Liberator's license on its official page.
#ifdef _WIN32
            ShellExecuteW(nullptr, L"open", L"https://github.com/nullmoth/liberator/blob/main/LICENSE", nullptr, nullptr, SW_SHOWNORMAL);
#else
            std::thread([] { wsm::platform::open_external("https://github.com/nullmoth/liberator/blob/main/LICENSE"); }).detach();
#endif
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "GET" && path == "/api/macos27/build") {
            resp = http_response(200, "OK", macos27_builder.status_json());
        } else if (method == "POST" && (path == "/api/macos27/switch" || path == "/api/macos27/apps")) {
            // switch: {"confirm":true,"to":"26"|"27"}, which macOS this runtime starts. apps: copies
            // 26's apps into 27 again (WSM does it once by itself).
            const std::string body = extract_http_body(req);
            const bool apps_job = path == "/api/macos27/apps", to26 = body.find("\"to\":\"26\"") != std::string::npos;
            std::string error;
            if (!apps_job && (body.find("\"confirm\":true") == std::string::npos || (!to26 && body.find("\"to\":\"27\"") == std::string::npos)))
                error = "Confirm which macOS to start first.";
            else if (provisioner.busy() || installer.busy() || std::filesystem::exists(wsm_root + np("\\runtime\\config\\setup-running")))
                error = "Wait until setup or the app installation has finished.";
            else {
                std::lock_guard<std::mutex> l(macos27_job().m);
                if (macos27_job().busy) error = "Wait until the macOS 27 check has finished.";
            }
            if (error.empty() && (apps_job ? macos27_builder.start_apps(error) : macos27_builder.start_switch(to26, error)))
                resp = http_response(202, "Accepted", "{\"ok\":true}");
            else
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
        } else if (method == "POST" && path == "/api/macos27/build") {
            // Asked in Settings, after the user read what it does and accepted Liberator's
            // license (PolyForm Noncommercial; WSM downloads it from its official release).
            const std::string body = extract_http_body(req);
            std::string error;
            if (body.find("\"confirm\":true") == std::string::npos || body.find("\"license\":true") == std::string::npos)
                error = "Confirm the build and accept Liberator's license first.";
            else if (provisioner.busy() || installer.busy() || std::filesystem::exists(wsm_root + np("\\runtime\\config\\setup-running")))
                error = "Wait until setup or the app installation has finished.";
            else if (macos27_job().busy)
                error = "Wait until the macOS 27 check has finished.";
            if (error.empty() && macos27_builder.start(error))
                resp = http_response(202, "Accepted", "{\"ok\":true}");
            else
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(error) + "\"}");
        } else if (method == "POST" && path == "/api/vm/compact") {
            // Settings > Free up space: done the next time no Mac app is open for a few minutes.
            if (runtime.has_restore_points()) {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"Delete your restore points first: freeing up space would lose them.\"}");
            } else {
                std::ofstream(wsm_root + np("\\runtime\\config\\compact-pending")) << "asked\n";
                resp = http_response(200, "OK", "{\"ok\":true,\"scheduled\":true}");
            }
        } else if (method == "GET" && path == "/api/restore-points") {
            auto& job = restore_point_job();
            std::ostringstream o;
            bool busy;
            {
                std::lock_guard<std::mutex> l(job.m);
                busy = job.busy;
                o << "{\"busy\":" << (busy ? "true" : "false") << ",\"action\":\"" << job.action << "\",\"name\":\"" << json_escape_str(job.name)
                  << "\",\"error\":\"" << json_escape_str(job.error) << "\"";
            }
            const bool installed = std::filesystem::exists(wsm_root + np("\\runtime\\config\\runtime-ready.json"));
            o << ",\"installed\":" << (installed ? "true" : "false") << ",\"running\":" << (runtime.status().pid != 0 ? "true" : "false") << ",\"points\":[";
            std::vector<wsm::runtime::RestorePoint> points;
            std::string list_err;
            if (installed && !busy) runtime.restore_points(points, list_err);
            for (size_t i = 0; i < points.size(); ++i)
                o << (i ? "," : "") << "{\"name\":\"" << json_escape_str(points[i].name) << "\",\"taken\":\"" << json_escape_str(points[i].taken)
                  << "\",\"size\":\"" << json_escape_str(points[i].size) << "\"}";
            o << "],\"list_error\":\"" << json_escape_str(list_err) << "\"}";
            resp = http_response(200, "OK", o.str());
        } else if (method == "POST" && (path == "/api/restore-points/take" || path == "/api/restore-points/restore" || path == "/api/restore-points/delete")) {
            // Body: the name. The page asks before a restore or a delete, and offers the shutdown.
            const std::string action = path.substr(std::string("/api/restore-points/").size()), name = extract_http_body(req);
            auto& job = restore_point_job();
            std::lock_guard<std::mutex> l(job.m);
            std::string problem;
            int code = 409;
            if (!wsm::runtime::valid_restore_point_name(name)) {
                code = 400;
                problem = "A restore point's name has 1 to 64 characters, doesn't start with a dash and has no quotation marks or backslashes.";
            } else if (job.busy) problem = "Wait until the other restore point is done.";
            else if (installer.busy() || provisioner.busy() || macos27_builder.busy()) problem = "Wait until setup or the app installation has finished.";
            else if (runtime.status().pid != 0) problem = "macOS must be shut down first.";
            if (problem.empty()) {
                job.busy = true; job.action = action; job.name = name; job.error.clear();
                std::thread([&runtime, &job, action, name] {
                    std::string e;
                    const bool ok = runtime.restore_point(action, name, e);
                    std::lock_guard<std::mutex> jl(job.m);
                    job.busy = false;
                    job.error = ok ? "" : e;
                }).detach();
                resp = http_response(202, "Accepted", "{\"ok\":true}");
            } else resp = http_response(code, code == 400 ? "Bad Request" : "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(problem) + "\"}");
        } else if (method == "GET" && path == "/api/vm/cmdline") {
            std::string cmd = vm.build_qemu_command(vm_cfg);
            std::string escaped;
            for (char c : cmd) {
                if (c == '\\') escaped += "\\\\";
                else if (c == '"') escaped += "\\\"";
                else escaped.push_back(c);
            }
            resp = http_response(200, "OK", "{\"cmdline\":\"" + escaped + "\"}");
        } else if (method == "POST" && path == "/api/compositor/test-window") {
            wsm::proto::WindowDescriptor desc{};
            desc.window_id = 9001;
#ifdef _WIN32
            desc.pid = GetCurrentProcessId();
#else
            desc.pid = wsm::platform::process_id();
#endif
            desc.bounds = {160, 140, 560, 340};
            desc.visible = 1;
            compositor.create_or_update_window(desc, "WSM Hardware Surface (RTX 3060 Ti)");
            sleep_ms(120);
            std::vector<uint8_t> px(560u * 340u * 4u, 255);
            for (uint32_t y = 0; y < 340; ++y) {
                for (uint32_t x = 0; x < 560; ++x) {
                    size_t i = (y * 560u + x) * 4u;
                    px[i + 0] = static_cast<uint8_t>(40 + (x * 160) / 560);
                    px[i + 1] = static_cast<uint8_t>(32 + (y * 140) / 340);
                    px[i + 2] = 28;
                    px[i + 3] = 255;
                }
            }
            bool ok = compositor.present_bgra_frame(9001, 560, 340, 560 * 4, px.data());
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/compositor/close-test") {
            compositor.destroy_window(9001);
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "GET" && path == "/api/provision/status") {
            resp = http_response(200, "OK", provision.to_json());
        } else if (method == "POST" && path == "/api/provision/start") {
            // Retired: it made a runtime without WSM's setup (no account, no auto-login, no SSH).
            // Setup is POST /api/setup/begin (the wizard), repairs POST /api/setup/repair.
            resp = http_response(410, "Gone", "{\"ok\":false,\"error\":\"Use /api/setup/begin.\"}");
        } else if (method == "POST" && path == "/api/provision/delete") {
#ifdef _WIN32
            std::string cmd =
                "powershell.exe -NoProfile -Command \""
                "$env:XDG_DATA_HOME='" + wsm_root + "\\runtime'; $env:XDG_CACHE_HOME='" + wsm_root + "\\cache'; "
                "Get-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue; "
                "Start-Sleep -Milliseconds 400; "
                "& '" + wsm_root + "\\cache\\cargo\\bin\\reims-ctl.exe' delete wsm-default --yes 2>&1; "
                "$vmDir='" + wsm_root + "\\runtime\\reims-ctl\\vms\\wsm-default'; "
                "if (Test-Path $vmDir) { Remove-Item -Recurse -Force $vmDir }; "
                "Write-Host 'Deleted wsm-default cleanly (cached installers preserved).'\"";
            bool ok = provision.start_command(cmd, "Stopping QEMU and removing wsm-default via reims-ctl delete...");
#else
            bool ok = provision.start_job("Stopping QEMU and removing wsm-default via reims-ctl delete...",
                                          [&runtime, &provision, wsm_root] { return delete_runtime(wsm_root, runtime, provision); });
#endif
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/setup/frame") {
            wsm::core::QmpUnixClient qmp;
            std::string ppm_path = wsm::core::resolve_wsm_root() + np("\\cache\\tmp\\wsm_setup_frame.ppm");
            std::string qerr;
            std::vector<uint8_t> bmp;
            if (qmp.capture_screendump_ppm(ppm_path, qerr) && wsm::core::ppm_file_to_bmp_bytes(ppm_path, bmp)) {
                std::string body(reinterpret_cast<const char*>(bmp.data()), bmp.size());
                resp = http_response(200, "OK", body, "image/bmp");
            } else {
                resp = http_response(503, "Service Unavailable", "{\"error\":\"" + json_escape_str(qerr) + "\"}");
            }
        } else if (method == "POST" && path == "/api/setup/click") {
            std::string body = extract_http_body(req);
            int x = 0, y = 0;
            auto comma = body.find(',');
            if (comma != std::string::npos) {
                x = std::atoi(body.substr(0, comma).c_str());
                y = std::atoi(body.substr(comma + 1).c_str());
            }
            wsm::core::QmpUnixClient qmp;
            bool ok = qmp.send_mouse_click(x, y, "left");
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/setup/key") {
            std::string qcode = extract_http_body(req);
            wsm::core::QmpUnixClient qmp;
            bool ok = !qcode.empty() && qmp.send_key_qcode(qcode);
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/setup/telemetry") {
            uint64_t disk_bytes = 0;
            std::error_code ec;
            auto disk_p = std::filesystem::path(wsm::core::resolve_wsm_root() + np("\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2"));
            if (std::filesystem::exists(disk_p, ec)) disk_bytes = std::filesystem::file_size(disk_p, ec);
            bool has_template = std::filesystem::exists(wsm::core::resolve_wsm_root() + np("\\runtime\\templates\\macos-base.qcow2"), ec);
            std::ostringstream oss;
            oss << "{\"disk_mb\":" << (disk_bytes / (1024ULL * 1024ULL))
                << ",\"host_free_ram_mb\":" << (host_memory().available_bytes / (1024ULL * 1024ULL))
                << ",\"has_template\":" << (has_template ? "true" : "false") << "}";
            resp = http_response(200, "OK", oss.str());
        } else if (method == "POST" && path == "/api/template/save") {
            std::error_code dir_ec;
            std::filesystem::create_directories(wsm::core::resolve_wsm_root() + np("\\runtime\\templates"), dir_ec);
#ifdef _WIN32
            std::string cmd = "powershell.exe -NoProfile -Command \"Copy-Item '" + wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\disk.qcow2' '" + wsm::core::resolve_wsm_root() + "\\runtime\\templates\\macos-base.qcow2' -Force; Copy-Item '" + wsm::core::resolve_wsm_root() + "\\runtime\\reims-ctl\\vms\\wsm-default\\OVMF_VARS.fd' '" + wsm::core::resolve_wsm_root() + "\\runtime\\templates\\OVMF_VARS.fd' -Force; Write-Host 'Reusable runtime template saved to " + wsm::core::resolve_wsm_root() + "\\runtime\\templates'\"";
            bool ok = provision.start_command(cmd, "Saving reusable macOS runtime template to " + wsm::core::resolve_wsm_root() + "\\runtime\\templates...");
#else
            bool ok = provision.start_job("Saving reusable macOS runtime template...",
                                          [&provision, wsm_root] { return save_template(wsm_root, provision); });
#endif
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/provision/stop") {
            provision.cancel();
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "POST" && path == "/api/provision/deploy-agent") {
#ifdef _WIN32
            std::string user = extract_http_body(req);
            if (user.empty()) user = "user";
            std::string cmd = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + wsm::core::resolve_wsm_root() + "\\scripts\\provision-guest.ps1\" -DeployAgent -GuestUser \"" + user + "\"";
            bool ok = provision.start_command(cmd, "Deploying WSM Guest Agent over SSH...");
            resp = http_response(200, "OK", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
#else
            // The old in-guest agent isn't used any more (see streamer.start() above), and its script is
            // for Windows. Setup and repair do what it did.
            resp = http_response(410, "Gone", "{\"ok\":false,\"error\":\"Use /api/setup/repair.\"}");
#endif
        } else if (method == "POST" && path == "/api/fs/open") {
            // Finder at the Windows drives inside macOS (~/Windows/C, ~/Windows/D ...).
            std::string start_err;
            if (!share.enabled()) {
                resp = http_response(409, "Conflict", kShareOffAnswer);
            } else if (!runtime.ensure_running(start_err)) {
                resp = http_response(409, "Conflict", "{\"ok\":false,\"error\":\"" + json_escape_str(start_err) + "\"}");
            } else {
                std::thread([&streamer] {
                    for (int i = 0; i < 60 && !streamer.watching(); ++i) sleep_ms(1000);
                    if (streamer.watching()) streamer.reveal_windows_drives();
                }).detach();
                resp = http_response(200, "OK", "{\"ok\":true}");
            }
        } else if (method == "POST" && path == "/api/dialog/pick-app") {
            std::string picked = pick_macos_file_dialog();
            if (picked.empty()) {
                resp = http_response(200, "OK", "{\"ok\":false,\"cancelled\":true}");
            } else {
                resp = http_response(200, "OK", "{\"ok\":true,\"path\":\"" + json_escape_str(picked) + "\"}");
            }
        } else if (method == "GET" && path == "/api/apps") {
            resp = http_response(200, "OK", apps.to_json());
        } else if (method == "POST" && path == "/api/apps/import") {
            std::string app_path = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            std::string imp_err;
            if (apps.register_app(app_path, info, imp_err)) {
                std::string ico_out = wsm::core::resolve_wsm_root() + np("\\runtime\\apps\\icons\\") + info.id + ".ico";
                if (!info.icon_path.empty()) wsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
                std::string lnk;
                wsm::runtime::create_app_start_menu_shortcut(info.name, info.id, ico_out, lnk);
                resp = http_response(200, "OK", "{\"ok\":true,\"id\":\"" + json_escape_str(info.id) + "\",\"name\":\"" + json_escape_str(info.name) + "\"}");
            } else {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"" + json_escape_str(imp_err) + "\"}");
            }
        } else if (method == "POST" && path == "/api/apps/launch") {
            ++foreground_requests;
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            if (!apps.find(app_id, info)) {
                resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"App not found\"}");
            } else {
                std::string start_err;
                // Opens the app inside the runtime; its windows then appear on the Windows desktop.
                // A paused runtime resumes instantly; a cold one boots, and the open is retried
                // in the background so this request returns at once.
                auto t0 = tick_ms();
                const bool was_running = runtime.status().state == wsm::runtime::RtState::Running;
                runtime.ensure_running(start_err);
                // Reconnect the window watcher only after a resume/boot. Doing it on every launch
                // dropped and re-created every open window (flicker) and slowed the launch.
                if (!was_running || !streamer.watching()) streamer.kick();
                std::string launch_err;
                bool sent = streamer.launch_app(info.id, launch_err, info.bundle_path);
                if (!start_err.empty())
                    wsm::core::log_event(wsm_root, wsm::core::LogLevel::Error, "runtime", "macOS didn't start for " + info.name + ": " + start_err);
                if (!sent) {
                    wsm::core::log_event(wsm_root, wsm::core::LogLevel::Warn, "apps", info.name + " (" + info.id + ") didn't open at once, trying again: " + launch_err);
                    std::string id = info.id, bundle = info.bundle_path;
                    std::thread([&streamer, id, bundle] {
                        std::string e;
                        for (int i = 0; i < 60 && !streamer.launch_app(id, e, bundle); ++i) sleep_ms(3000);
                    }).detach();
                }
                // Xcode with the default 5 GB: macOS runs out of memory while it indexes or builds
                // and Xcode quits. Point at Settings > Resources.
                std::string hint;
                if (info.id == "com.apple.dt.Xcode") {
                    int cpus = 4; uint64_t mib = 5120;
                    runtime.resources(cpus, mib);
                    if (mib < 8192) hint = ",\"hint\":\"Xcode works best with at least 8 GB of memory for macOS. You can change this in Settings > Resources.\"";
                }
                resp = http_response(200, "OK",
                                     std::string("{\"ok\":true") + hint + ",\"dispatched\":" + (sent ? "true" : "false") +
                                     ",\"ms\":" + std::to_string(tick_ms() - t0) +
                                     ",\"runtime_state\":\"" + std::string(wsm::runtime::rt_state_name(runtime.status().state)) + "\"}");
            }
#ifndef _WIN32
        } else if (method == "POST" && path == "/api/apps/open-files") {
            // Body: an app's id, then the full path of each file, one a line (the file manager's
            // "Open with"). Starts macOS if need be. The app isn't launched first: it would show
            // an empty document or its file chooser too. macOS may also ask the user something:
            // the answer is a job, which GET tells the end of.
            std::istringstream lines(extract_http_body(req));
            std::string id, line;
            std::getline(lines, id);
            std::vector<std::filesystem::path> files;
            while (std::getline(lines, line)) if (!line.empty() && line.front() == '/') files.emplace_back(line);
            wsm::runtime::AppBundleInfo info;
            if (!apps.find(id, info)) {
                resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"App not found\"}");
            } else if (files.empty()) {
                resp = http_response(400, "Bad Request", "{\"ok\":false,\"error\":\"No file was named.\"}");
            } else {
                ++foreground_requests;
                uint64_t job;
                {
                    std::lock_guard<std::mutex> lk(file_opens_mu);
                    job = ++last_file_open;
                    file_opens[job] = std::nullopt;
                }
                std::thread([&runtime, &streamer, &file_opens_mu, &file_opens, job, id = info.id, files] {
                    std::string problem;
                    const bool was_running = runtime.status().state == wsm::runtime::RtState::Running;
                    if (runtime.ensure_running(problem)) {
                        problem.clear();
                        if (!was_running || !streamer.watching()) streamer.kick();
                        for (int i = 0; i < 600 && !streamer.watching(); ++i) sleep_ms(500);
                        problem = streamer.watching() ? streamer.open_files(id, files) : "macOS didn't start in time to open the file.";
                    } else if (problem.empty()) {
                        problem = "macOS didn't start.";
                    }
                    std::lock_guard<std::mutex> lk(file_opens_mu);
                    file_opens[job] = problem;
                    while (file_opens.size() > 50) file_opens.erase(file_opens.begin());   // nobody asked about those
                }).detach();
                resp = http_response(200, "OK", "{\"ok\":true,\"job\":" + std::to_string(job) + "}");
            }
        } else if (method == "GET" && path == "/api/apps/open-files") {   // ?job=N
            const uint64_t job = query.rfind("job=", 0) == 0 ? std::strtoull(query.c_str() + 4, nullptr, 10) : 0;
            std::lock_guard<std::mutex> lk(file_opens_mu);
            const auto it = file_opens.find(job);
            if (it == file_opens.end()) {
                resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"WSM doesn't know what became of the file.\"}");
            } else if (!it->second) {
                resp = http_response(200, "OK", "{\"ok\":true,\"running\":true}");
            } else {
                resp = http_response(200, "OK", it->second->empty() ? std::string("{\"ok\":true,\"running\":false}")
                                                                    : "{\"ok\":false,\"running\":false,\"error\":\"" + json_escape_str(*it->second) + "\"}");
                file_opens.erase(it);
            }
#endif
        } else if (method == "POST" && path == "/api/apps/check") {
            // The app was opened but no window came (#155): why, in words the user can act on.
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo info;
            if (!apps.find(app_id, info)) {
                resp = http_response(404, "Not Found", "{\"ok\":false,\"error\":\"App not found\"}");
            } else {
                const std::string r = streamer.check_app(info.bundle_path);
                const std::string reason = r.substr(0, r.find(' '));
                const std::string detail = r.find(' ') == std::string::npos ? "" : r.substr(r.find(' ') + 1);
                std::string msg;
                if (reason == "running") msg = detail == "menu-bar" ? info.name + " is running in the macOS menu bar (it has no window)." : "";
                else if (reason == "arm64") msg = info.name + " is built only for Apple silicon Macs and can't run in WSM's macOS. "
                                                        "Download its Intel or Universal version instead (for Visual Studio Code: \"Intel chip\" or \"Universal\" on its download page).";
                else if (reason == "needs-macos") msg = info.name + " needs a newer macOS (" + detail.substr(0, detail.find(' ')) + ") than WSM's runtime has.";
                else if (reason == "crashed") msg = info.name + " quit while starting (" + detail + "). It may need hardware or a macOS feature WSM's runtime doesn't have.";
                else if (reason == "damaged") msg = info.name + " looks damaged (" + detail + "). Try adding it again from a fresh download.";
                else if (reason == "missing")
                    msg = macos27_builder.busy() && runtime.is_macos27()
                        ? info.name + " isn't in macOS 27 yet. WSM is bringing your apps over from macOS 26; Settings > macOS shows how far it is."
                        : info.name + " is no longer installed in macOS. Add it again.";
                else if (reason == "unknown") msg = info.name + " didn't open a window. It may still be starting; try opening it again.";
                if (!msg.empty() && reason != "running")
                    wsm::core::log_event(wsm_root, wsm::core::LogLevel::Warn, "apps", reason + ": " + msg + (detail.empty() ? "" : " [" + detail + "]"));
                resp = http_response(200, "OK", "{\"ok\":true,\"reason\":\"" + json_escape_str(reason) + "\",\"message\":\"" + json_escape_str(msg) + "\"}");
            }
        } else if (method == "POST" && path == "/api/apps/remove") {
            std::string app_id = extract_http_body(req);
            wsm::runtime::AppBundleInfo gone;
            if (apps.find(app_id, gone)) {
                wsm::runtime::remove_app_shortcuts(gone.name, gone.id);
                // Remove the app from the runtime too (only bundles WSM installed in /Applications).
                // Apps that ship with macOS (Safari, …) are only taken off the library.
                if (gone.id.rfind("com.apple.", 0) != 0 &&
                    gone.bundle_path.rfind("/Applications/", 0) == 0 && gone.bundle_path.find("..") == std::string::npos &&
                    gone.bundle_path.size() > 18 && gone.bundle_path.find('\'') == std::string::npos) {
                    std::string b = gone.bundle_path;
                    std::thread([&streamer, b] {
                        streamer.quick("pkill -f '" + b + "/Contents/MacOS/'; sudo rm -rf '" + b + "'", nullptr, 60000);
                    }).detach();
                }
                std::error_code rec;
                std::filesystem::remove(wsm_root + np("\\runtime\\apps\\icons\\") + gone.id + ".ico", rec);
                std::filesystem::remove(wsm_root + np("\\runtime\\apps\\icons\\") + gone.id + ".png", rec);
            }
            bool removed = apps.remove_app(app_id);
            // Taken off on purpose: the app sync mustn't bring it back (Apple's apps stay in macOS;
            // others until their removal there has finished).
            if (removed) std::ofstream(wsm_root + np("\\runtime\\config\\hidden-apps.txt"), std::ios::app) << app_id << "\n";
            resp = http_response(200, "OK", std::string("{\"ok\":") + (removed ? "true" : "false") + "}");
        } else if (method == "POST" && path == "/api/apps/install") {
            std::string file = extract_http_body(req);
            uint64_t job = installer.start(file, true);
            resp = http_response(job ? 200 : 409, job ? "OK" : "Conflict",
                                 job ? "{\"ok\":true,\"job\":" + std::to_string(job) + "}"
                                     : std::string("{\"ok\":false,\"error\":\"Another app is being installed. Try again when it finishes.\"}"));
        } else if (method == "POST" && path == "/api/apps/add-builtin") {
            // Body: path of an app that ships with macOS, e.g. /Applications/Safari.app.
            std::string app = extract_http_body(req);
            while (!app.empty() && (app.back() == '\r' || app.back() == '\n' || app.back() == ' ')) app.pop_back();
            uint64_t job = installer.start_builtin(app, true);
            resp = http_response(job ? 200 : 409, job ? "OK" : "Conflict",
                                 job ? "{\"ok\":true,\"job\":" + std::to_string(job) + "}"
                                     : std::string("{\"ok\":false,\"error\":\"WSM is busy adding another app. Try again when it finishes.\"}"));
        } else if (method == "GET" && path == "/api/apps/install/status") {
            resp = http_response(200, "OK", installer.status_json());
        } else if (method == "GET" && path == "/api/stream/status") {
            resp = http_response(200, "OK", std::string("{\"watching\":") + (streamer.watching() ? "true" : "false") +
                                 ",\"launching\":" + (streamer.launching() ? "true" : "false") +
                                 ",\"setup_active\":" + (streamer.setup_active() ? "true" : "false") +
                                 ",\"setup_needs_attention\":" + (streamer.setup_needs_attention() ? "true" : "false") +
                                 ",\"windows\":" + std::to_string(streamer.window_count()) +
                                 ",\"frames\":" + std::to_string(streamer.frames_presented()) +
                                 ",\"transport\":\"" + (streamer.vnc_live() ? "vnc" : "screendump") + "\"}");
        } else if (method == "GET" && path == "/api/stream/latency") {
            resp = http_response(200, "OK", streamer.latency_json());
        } else if (method == "POST" && path == "/api/stream/key") {
            // Diagnostics: body = QEMU qcode ("a", "ret"); pressed through the same path as a real key.
            streamer.debug_key(extract_http_body(req));
            resp = http_response(200, "OK", "{\"ok\":true}");
        } else if (method == "GET" && path == "/api/stream/windows") {
            resp = http_response(200, "OK", streamer.debug_json());
        } else if (method == "POST" && path == "/api/stream/dump") {
            // Body: runtime window id. Saves the frame last presented for it (diagnostics).
            std::string body = extract_http_body(req);
            std::string out = wsm_root + np("\\cache\\tmp\\frame-") + std::to_string(std::strtoul(body.c_str(), nullptr, 10)) + ".bmp";
            bool ok = streamer.debug_dump_frame(static_cast<uint32_t>(std::strtoul(body.c_str(), nullptr, 10)), out);
            resp = http_response(ok ? 200 : 404, ok ? "OK" : "Not Found", std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        } else if (method == "GET" && path == "/api/windows") {
            auto wins = compositor.list_windows();
            std::ostringstream body;
            body << "[";
            for (size_t i = 0; i < wins.size(); ++i) {
                body << "{\"id\":" << wins[i].window_id
                     << ",\"pid\":" << wins[i].pid
                     << ",\"title\":\"" << json_escape_str(wins[i].title) << "\""
                     << ",\"width\":" << wins[i].width
                     << ",\"height\":" << wins[i].height
                     << ",\"frames\":" << wins[i].frames_presented << "}"
                     << (i + 1 < wins.size() ? "," : "");
            }
            // Desktop mode: every Mac app shares the one desktop window; list each app that has a
            // window there too, so the manager shows it as open (and stops "Opening…").
            bool first = wins.empty();
            for (const auto& name : streamer.desktop_app_names()) {
                body << (first ? "" : ",") << "{\"id\":0,\"pid\":0,\"title\":\"" << json_escape_str(name)
                     << "\",\"width\":0,\"height\":0,\"frames\":0,\"desktop\":true}";
                first = false;
            }
            body << "]";
            resp = http_response(200, "OK", body.str());
        } else {
            resp = http_response(404, "Not Found", "{\"error\":\"not_found\"}");
        }

        wsm::platform::send_all(client, resp.data(), resp.size());
        wsm::platform::close_socket(client);
    }

    wsm::platform::close_socket(listen_sock);
#ifndef _WIN32
    // A daemon stop or hot-swap leaves macOS running, as on Windows; the end of the session, which
    // comes as the same signal, doesn't.
    wsm::daemon::notify_service("STOPPING=1");
    if (wsm::daemon::session_ending()) {
        wsm::daemon::notify_service("EXTEND_TIMEOUT_USEC=60000000\nSTATUS=Shutting macOS down");
        close_macos_for_session_end();
    }
    tray.stop();
    streamer.stop();
#endif
    guest_bridge.stop();
    audio.shutdown();
    clipboard.stop();
    compositor.stop();
#ifdef _WIN32
    WSACleanup();
#endif
    wsm::core::log_event(wsm_root, wsm::core::LogLevel::Info, "wsm", "WSM stopped");
#ifndef _WIN32
    // Not a return: threads still sleeping in their loops would wake to destroyed objects.
    std::cout.flush();
    ::_exit(0);
#endif
    return 0;
}
