#include "wsm/app_installer.hpp"
#ifndef _WIN32
#include "wsm/intel_build.hpp"
#endif
#include "wsm/guest_app_path.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/platform/system.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include "wsm/platform/process.hpp"
#endif

#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace wsm::runtime {

namespace fs = std::filesystem;
using wsm::platform::np;

namespace {

std::string jesc(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': break;
            case '\t': o += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) break;
                o += c;
        }
    }
    return o;
}

// A file name that's safe on the remote command line; keeps compound extensions (.tar.gz).
std::string safe_remote_name(const std::string& name) {
    std::string o;
    for (char c : name) o += (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_') ? c : '_';
    return o.empty() ? std::string("package") : o;
}

std::vector<std::string> split(const std::string& s, char d) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == d) { out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    out.push_back(cur);
    return out;
}

// Paths arrive as UTF-8 (HTTP body from the manager, Explorer handler, file picker). The narrow
// std::filesystem / CreateProcessA APIs read them in the ANSI code page instead, so any non-ASCII
// character (a Chinese, Cyrillic or accented folder name) made a present file "not found" (#123).
#ifdef _WIN32
std::wstring widen(const std::string& s, UINT cp) {
    if (s.empty()) return {};
    const DWORD flags = cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0;
    int n = MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// The file as Windows knows it: UTF-8 first, then the ANSI code page (older callers).
fs::path resolve_local(const std::string& utf8) {
    std::error_code ec;
    fs::path p(widen(utf8, CP_UTF8));
    if (!p.empty() && fs::exists(p, ec)) return p;
    fs::path a(widen(utf8, CP_ACP));
    if (!a.empty() && fs::exists(a, ec)) return a;
    return p.empty() ? a : p;
}
#else
// A path is its bytes here; a file manager may give it as an address.
fs::path resolve_local(const std::string& given) {
    std::error_code ec;
    if (given.rfind("file://", 0) != 0) return fs::absolute(given, ec);
    std::string path;
    for (size_t i = given.find('/', 7); i < given.size(); ++i) {
        if (given[i] == '%' && i + 2 < given.size() && std::isxdigit(static_cast<unsigned char>(given[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(given[i + 2]))) {
            path += static_cast<char>(std::stoi(given.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            path += given[i];
        }
    }
    return path;
}
#endif

// Last path component of a UTF-8 path, without converting through the ANSI code page.
std::string utf8_filename(const std::string& path) {
    std::string p = path;
    while (!p.empty() && (p.back() == '\\' || p.back() == '/')) p.pop_back();
#ifdef _WIN32
    const auto cut = p.find_last_of("\\/");
#else
    const auto cut = p.find_last_of('/');
#endif
    return cut == std::string::npos ? p : p.substr(cut + 1);
}

std::string utf8_stem(const std::string& path) {
    std::string n = utf8_filename(path);
    const auto dot = n.find_last_of('.');
    return dot == std::string::npos || dot == 0 ? n : n.substr(0, dot);
}

#ifdef _WIN32
bool ascii_only(const std::wstring& w) {
    for (wchar_t c : w) if (c > 126 || c < 32) return false;
    return true;
}

int run_hidden_w(std::wstring cmdline, DWORD timeout_ms) {
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return -1;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 255);
    DWORD code = 255;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}
#else
// scp's command line is made as one string: a quote or backslash, both fine in a Linux file name,
// would end the argument early.
bool plain_name(const std::string& path) {
    for (unsigned char c : path) if (c < 32 || c == '"' || c == '\\') return false;
    return true;
}
#endif

} // namespace

bool png_to_ico(const std::string& png_path, const std::string& ico_path) {
    std::ifstream in(png_path, std::ios::binary);
    if (!in) return false;
    std::string png((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (png.size() < 24 || png.compare(1, 3, "PNG") != 0) return false;
    // A copy cut short (the guest busy, SSH dropped) has no IEND chunk: it drew as an empty tile.
    if (png.find("IEND", png.size() > 64 ? png.size() - 64 : 0) == std::string::npos) return false;
    auto u32 = [](uint32_t v, std::string& o) { for (int i = 0; i < 4; ++i) o += static_cast<char>((v >> (8 * i)) & 0xFF); };
    auto u16 = [](uint16_t v, std::string& o) { o += static_cast<char>(v & 0xFF); o += static_cast<char>(v >> 8); };
    std::string ico;
    u16(0, ico); u16(1, ico); u16(1, ico);               // ICONDIR: reserved, type=icon, count
    ico += '\0'; ico += '\0'; ico += '\0'; ico += '\0';  // 256x256 (0 = 256), no palette, reserved
    u16(1, ico); u16(32, ico);                           // planes, bpp
    u32(static_cast<uint32_t>(png.size()), ico);
    u32(22, ico);                                        // data offset
    ico += png;
    fs::create_directories(fs::path(ico_path).parent_path());
    // Written next to it and renamed, so WSM's window never reads half an icon.
    {
        std::ofstream out(ico_path + ".tmp", std::ios::binary | std::ios::trunc);
        out.write(ico.data(), static_cast<std::streamsize>(ico.size()));
        if (!out) return false;
    }
    std::error_code ec;
    fs::rename(ico_path + ".tmp", ico_path, ec);
    if (ec) fs::remove(ico_path + ".tmp", ec);
    return !ec;
}

AppInstaller::AppInstaller(std::string wsm_root, RuntimeHost& runtime, WindowStreamer& streamer,
                           AppRegistry& registry, std::mutex& registry_mu)
    : root_(std::move(wsm_root)), runtime_(runtime), streamer_(streamer), registry_(registry), registry_mu_(registry_mu) {}

AppInstaller::~AppInstaller() {
    if (worker_.joinable()) worker_.join();
}

uint64_t AppInstaller::start(const std::string& raw, bool open_after) {
    if (busy_.exchange(true)) return 0;
    std::string path = raw;
    while (!path.empty() && (path.back() == '\r' || path.back() == '\n' || path.back() == ' ' || path.back() == '"')) path.pop_back();
    while (!path.empty() && (path.front() == '"' || path.front() == ' ')) path.erase(0, 1);
    uint64_t job = next_job_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_ = InstallStatus{};
        st_.job = job;
        st_.running = true;
        st_.file = utf8_filename(path);
        st_.stage = "Getting ready";
        st_.opens = open_after;
    }
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread(&AppInstaller::run, this, job, path, open_after, false, false);
    return job;
}

uint64_t AppInstaller::start_builtin(const std::string& a, bool open_after) {
    if (!is_guest_app_path(a) || busy_.exchange(true)) return 0;
    uint64_t job = next_job_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_ = InstallStatus{};
        st_.job = job;
        st_.running = true;
        st_.file = guest_app_name(a);
        st_.stage = "Getting ready";
        st_.opens = open_after;
    }
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread(&AppInstaller::run, this, job, a, open_after, true, false);
    return job;
}

InstallStatus AppInstaller::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    return st_;
}

std::string AppInstaller::status_json() const {
    InstallStatus s = status();
    std::ostringstream o;
    o << "{\"job\":" << s.job << ",\"running\":" << (s.running ? "true" : "false")
      << ",\"done\":" << (s.done ? "true" : "false") << ",\"ok\":" << (s.ok ? "true" : "false")
      << ",\"percent\":" << s.percent << ",\"stage\":\"" << jesc(s.stage) << "\",\"error\":\"" << jesc(s.error)
      << "\",\"file\":\"" << jesc(s.file) << "\",\"opens\":" << (s.opens ? "true" : "false") << ",\"apps\":[";
    for (size_t i = 0; i < s.app_ids.size(); ++i)
        o << (i ? "," : "") << "{\"id\":\"" << jesc(s.app_ids[i]) << "\",\"name\":\"" << jesc(s.app_names[i]) << "\"}";
    o << "]}";
    return o.str();
}

void AppInstaller::set(int percent, const std::string& stage) {
    std::lock_guard<std::mutex> lk(mu_);
    st_.percent = percent;
    st_.stage = stage;
}

void AppInstaller::fail(const std::string& error) {
    std::lock_guard<std::mutex> lk(mu_);
    st_.running = false;
    st_.done = true;
    st_.ok = false;
    st_.error = error;
}

void AppInstaller::run(uint64_t job, std::string path, bool open_after, bool builtin, bool intel) {
    // The second try runs inside the first one, which stays busy until both are done.
    struct Release { std::atomic<bool>& b; bool mine; ~Release() { if (mine) b.store(false); } } release{busy_, !intel};
    (void)job;
    std::error_code ec;
    fs::path source;
    if (!builtin) {
        source = path.empty() ? fs::path() : resolve_local(path);
        if (source.empty() || !fs::exists(source, ec)) { fail("That file couldn't be found. It may have been moved."); return; }
    }

    // 1. Runtime awake and reachable.
    set(5, "Starting the macOS runtime");
    std::string err;
    const bool was_running = runtime_.status().state == RtState::Running;
    if (!runtime_.ensure_running(err)) { fail("The macOS runtime couldn't start: " + err); return; }
    if (!was_running || !streamer_.watching()) streamer_.kick();
    bool up = false;
    for (int i = 0; i < 120 && !up; ++i) {
        up = streamer_.guest_exec("true", nullptr, 15000) == 0;
        if (!up) wsm::platform::sleep_ms(2000);
    }
    if (!up) { fail("The macOS runtime didn't respond. Try again in a minute."); return; }

    const std::string inbox = "Library/Caches/WSM/inbox";
    streamer_.guest_exec("mkdir -p ~/" + inbox + " ~/Library/Caches/WSM/icons", nullptr, 20000);
    if (!streamer_.copy_to_guest(wsm::core::wsm_asset(root_, "src/wsm-guest/agent/wsm-install.sh"), "Library/Caches/WSM/wsm-install.sh")) {
        fail("The installer couldn't be copied into the macOS runtime."); return;
    }
    std::string install_cmd;
    if (builtin) {
        // Ships with macOS: nothing to copy, the script only reports it (path vetted in start_builtin).
        set(45, "Adding " + guest_app_name(path));
        const std::string command = "zsh ~/Library/Caches/WSM/wsm-install.sh --builtin " +
                                    guest_shell_quote(path) + " ~/Library/Caches/WSM/icons";
        // SSH is launched through the Windows ANSI API; encode UTF-8 commands so Unicode app
        // names arrive unchanged and shell metacharacters remain inside the quoted argument.
        install_cmd = "printf %s " + guest_command_base64(command) + " | base64 -D | zsh";
    } else {
    // 2. Copy in. A folder (.app on Windows) is packed first; it can't be copied as one file.
    const std::string display_name = utf8_filename(path);
    set(20, "Copying " + display_name);
    std::string local, remote_name;
    std::string tmp_pack;     // removed after the copy
#ifdef _WIN32
    const std::wstring staging_dir = widen(root_, CP_ACP) + L"\\cache\\tmp\\wsm-import";
    fs::create_directories(staging_dir, ec);
    if (fs::is_directory(source, ec)) {
        // tar runs with the wide command line, so the source folder may have any name.
        const std::wstring pack = staging_dir + L"\\wsm-pack-" + std::to_wstring(GetTickCount64()) + L".tar";
        std::wstring cmd = L"C:\\Windows\\System32\\tar.exe -cf \"" + pack + L"\" -C \"" +
                           source.parent_path().wstring() + L"\" \"" + source.filename().wstring() + L"\"";
        if (run_hidden_w(cmd, 10 * 60 * 1000) != 0) { fail("The app folder couldn't be packed for copying."); return; }
        tmp_pack = narrow_utf8(pack);
        local = fs::path(pack).string();
        remote_name = safe_remote_name(display_name) + ".tar";
    } else if (ascii_only(source.wstring())) {
        local = source.string();
        remote_name = safe_remote_name(display_name);
    } else {
        // scp gets an ANSI command line: hand it an ASCII name for the same file. A hard link
        // costs nothing on the same volume; elsewhere the file is copied once.
        const std::wstring ext = source.extension().wstring();
        const std::wstring staged = staging_dir + L"\\import-" + std::to_wstring(GetTickCount64()) +
                                    (ascii_only(ext) ? ext : std::wstring());
        if (!CreateHardLinkW(staged.c_str(), source.c_str(), nullptr) &&
            !CopyFileExW(source.c_str(), staged.c_str(), nullptr, nullptr, nullptr, 0)) {
            fail("The file couldn't be prepared for copying. Check that there is free space on the WSM drive."); return;
        }
        tmp_pack = narrow_utf8(staged);
        local = fs::path(staged).string();
        remote_name = safe_remote_name(display_name);
    }
#else
    const fs::path staging_dir = fs::path(root_) / "cache" / "tmp" / "wsm-import";
    fs::create_directories(staging_dir, ec);
    const std::string stamp = std::to_string(wsm::platform::tick_ms());
    if (fs::is_directory(source, ec)) {
        const fs::path pack = staging_dir / ("wsm-pack-" + stamp + ".tar");
        platform::RunOptions tar;
        // "./": a folder name that starts with '-' is no option.
        fs::path folder = source.lexically_normal();
        if (!folder.has_filename()) folder = folder.parent_path();   // "/x/Some.app/"
        tar.spawn.argv = {"tar", "-cf", pack.string(), "-C", folder.parent_path().string(), "./" + folder.filename().string()};
        tar.timeout_ms = 10 * 60 * 1000;
        const auto packed = platform::run(tar);
        if (packed.code != 0) {
            fs::remove(pack, ec);
            fail(packed.started ? "The app folder couldn't be packed for copying." : "The program tar is missing. Install the package tar, then try again.");
            return;
        }
        tmp_pack = local = pack.string();
        remote_name = safe_remote_name(display_name) + ".tar";
    } else if (plain_name(source.string())) {
        local = source.string();
        remote_name = safe_remote_name(display_name);
    } else {
        // The same file under a plain name: a hard link costs nothing on the same volume; elsewhere
        // copy_file() shares the blocks where the file system can (btrfs, XFS).
        const std::string ext = source.extension().string();
        const fs::path staged = staging_dir / ("import-" + stamp + (plain_name(ext) ? ext : std::string()));
        fs::create_hard_link(source, staged, ec);
        if (ec) fs::copy_file(source, staged, ec);
        if (ec) {
            fs::remove(staged, ec);
            fail("The file couldn't be prepared for copying. Check that there is free space on the WSM drive."); return;
        }
        tmp_pack = local = staged.string();
        remote_name = safe_remote_name(display_name);
    }
#endif
    bool copied = streamer_.copy_to_guest(local, inbox + "/" + remote_name);
#ifdef _WIN32
    if (!tmp_pack.empty()) fs::remove(fs::path(widen(tmp_pack, CP_UTF8)), ec);
#else
    if (!tmp_pack.empty()) fs::remove(tmp_pack, ec);
#endif
    if (!copied) { fail("The file couldn't be copied into the macOS runtime."); return; }

    // 3. Install inside macOS.
    set(45, "Installing");
    install_cmd = "zsh ~/Library/Caches/WSM/wsm-install.sh ~/" + inbox + "/" + remote_name + " ~/Library/Caches/WSM/icons; "
                  "rc=$?; rm -f ~/" + inbox + "/" + remote_name + "; exit $rc";
    }
    struct Found { std::string id, name, ver, app, png; };
    std::vector<Found> found;
    std::string last_error;
    int rc = streamer_.guest_exec(
        install_cmd,
        nullptr, 120 * 60 * 1000,   // Xcode: unpacking a .xip and its first-launch setup
        [&](const std::string& line) {
            if (line.rfind("STAGE ", 0) == 0) set(60, line.substr(6));
            // "... is built only for Apple silicon" says why; the script's closing line only that it failed.
            else if (line.rfind("ERROR ", 0) == 0 && last_error.find("Apple silicon") == std::string::npos) last_error = line.substr(6);
            else if (line.rfind("APP ", 0) == 0) {
                auto f = split(line.substr(4), '\t');
                if (f.size() >= 5 && safe_bundle_id(f[0])) found.push_back({f[0], f[1], f[2], f[3], f[4]});
            }
        });
    if (rc != 0 || found.empty()) {
        std::string why = last_error.empty() ? "the installer stopped unexpectedly" : last_error;
#ifndef _WIN32
        // An app for Apple silicon alone: this is an Intel Mac, so its maker's Intel build is
        // looked up in Homebrew's catalogue, downloaded from the maker and installed instead.
        const auto only = last_error.find(" is built only for Apple silicon");
        if (!builtin && only != std::string::npos) {
            const std::string app = last_error.substr(0, only);
            std::string no_build;
            fs::path file;
            if (intel) no_build = "the version offered for Intel Macs is for Apple silicon as well";
            else {
                set(15, "Looking for the Intel version of " + app);
                IntelBuild build = find_intel_build(app);
                if (build.url.empty()) no_build = build.error;
                else {
                    set(20, "Downloading the Intel version of " + app);
                    const fs::path folder = fs::path(root_) / "cache" / "downloads";
                    // What came so far: minutes at one percentage looked like a hang.
                    std::atomic<bool> done{false};
                    std::thread shown([&] {
                        while (!done.load()) {
                            wsm::platform::sleep_ms(500);
                            uint64_t bytes = 0;
                            std::error_code walk;
                            for (const auto& e : fs::directory_iterator(folder, walk)) {
                                std::error_code size_ec;
                                const auto n = e.file_size(size_ec);
                                if (!size_ec) bytes += n;
                            }
                            if (bytes >= 1000000 && !done.load())
                                set(20, "Downloading the Intel version of " + app + " (" + std::to_string(bytes / 1000000) + " MB)");
                        }
                    });
                    file = download_intel_build(build, folder, no_build);
                    done.store(true);
                    shown.join();
                }
            }
            if (!file.empty()) {
                run(job, file.string(), open_after, false, true);
                fs::remove(file, ec);
                return;
            }
            fail(app + " is built only for Apple silicon Macs, and " + no_build + ".");
            return;
        }
#endif
        fail(std::string(builtin ? "Couldn't add " : "Couldn't install ") +
             (builtin ? guest_app_name(path) : utf8_stem(path)) + ": " + why + ".");
        return;
    }

    // 4. Icons, registry, shortcuts.
#ifdef _WIN32
    set(85, "Adding to Start menu and Desktop");
#else
    set(85, "Adding to the app menu");
#endif
    std::vector<std::string> ids, names;
    for (auto& a : found) {
        std::string png = root_ + np("\\runtime\\apps\\icons\\") + a.id + ".png";
        std::string ico = root_ + np("\\runtime\\apps\\icons\\") + a.id + ".ico";
        fs::create_directories(root_ + np("\\runtime\\apps\\icons"), ec);
        if (streamer_.copy_from_guest(a.png, png)) {
            // An empty placeholder (#252): the icon macOS drew for the System Apps folder.
            const std::string sys = root_ + np("\\runtime\\apps\\icons\\system\\") + a.id + ".png";
            if (fs::file_size(png, ec) < kPlaceholderIconBytes && fs::file_size(sys, ec) >= kPlaceholderIconBytes && !ec)
                fs::copy_file(sys, png, fs::copy_options::overwrite_existing, ec);
            png_to_ico(png, ico);
        }

        AppBundleInfo info;
        info.id = a.id;
        info.name = a.name;
        info.version = a.ver;
        info.bundle_path = a.app;                         // path inside the runtime
        info.executable_path = a.app;
        info.icon_path = fs::exists(png, ec) ? png : std::string();
        info.arch = BinaryArch::Universal;
        {
            std::lock_guard<std::mutex> lk(registry_mu_);
            registry_.upsert(info);
            registry_.save();
        }
#ifndef _WIN32
        std::string plist;   // the documents it opens, for its .desktop file
        if (streamer_.guest_exec("plutil -convert xml1 -o - " + guest_shell_quote(a.app + "/Contents/Info.plist"), &plist, 20000) == 0)
            record_document_types(a.id, plist);
#endif
        std::string lnk;
        create_app_start_menu_shortcut(a.name, a.id, fs::exists(ico, ec) ? ico : std::string(), lnk);
        ids.push_back(a.id);
        names.push_back(a.name);
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_.app_ids = ids;
        st_.app_names = names;
    }

    // 5. Open it.
    if (open_after) {
        set(95, "Opening " + names.front());
        std::string lerr;
        streamer_.launch_app(ids.front(), lerr);
    }
    std::lock_guard<std::mutex> lk(mu_);
    st_.percent = 100;
    st_.stage = names.size() == 1 ? (names.front() + (builtin ? " is ready" : " is installed")) : (std::to_string(names.size()) + " apps installed");
    st_.running = false;
    st_.done = true;
    st_.ok = true;
}

} // namespace wsm::runtime
