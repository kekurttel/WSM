#include "wsm/platform/dirs.hpp"

#include "wsm/platform/system.hpp"

#include <fstream>

#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

namespace wsm::platform {
namespace fs = std::filesystem;

fs::path home_dir() {
    const std::string home = env("HOME");
    if (!home.empty() && home[0] == '/') return home;
    const passwd* pw = ::getpwuid(::getuid());
    return pw && pw->pw_dir ? fs::path(pw->pw_dir) : fs::path("/");
}

namespace {
// The XDG specification: a relative path in one of these variables is ignored.
fs::path xdg(const char* var, const char* fallback) {
    const std::string v = env(var);
    return !v.empty() && v[0] == '/' ? fs::path(v) : home_dir() / fallback;
}
} // namespace

fs::path data_home() { return xdg("XDG_DATA_HOME", ".local/share"); }
fs::path config_dir() { return xdg("XDG_CONFIG_HOME", ".config") / "wsm"; }
fs::path data_dir() { return data_home() / "wsm"; }
fs::path cache_dir() { return xdg("XDG_CACHE_HOME", ".cache") / "wsm"; }

fs::path runtime_dir() {
    const std::string v = env("XDG_RUNTIME_DIR");
    std::error_code ec;
    if (!v.empty() && v[0] == '/') {
        const fs::path dir = fs::path(v) / "wsm";
        fs::create_directories(dir, ec);
        ::chmod(dir.c_str(), 0700);
        return dir;
    }
    // No login session: a folder of this user's alone. One someone else made is never used.
    const fs::path dir = fs::temp_directory_path(ec) / ("wsm-" + std::to_string(::getuid()));
    ::mkdir(dir.c_str(), 0700);
    struct stat st {};
    if (::lstat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == ::getuid() && (st.st_mode & 077) == 0) return dir;
    const fs::path own = cache_dir() / "run";
    fs::create_directories(own, ec);
    ::chmod(own.c_str(), 0700);
    return own;
}

fs::path user_dir(const std::string& xdg_name) {
    const std::string key = "XDG_" + xdg_name + "_DIR=";
    std::ifstream in(xdg("XDG_CONFIG_HOME", ".config") / "user-dirs.dirs");
    for (std::string line; std::getline(in, line);) {
        if (line.rfind(key, 0) != 0) continue;
        std::string v = line.substr(key.size());
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        for (size_t i = 0; i + 1 < v.size(); ++i)   // xdg-user-dirs escapes " $ ` and the backslash
            if (v[i] == '\\') v.erase(i, 1);
        if (v.rfind("$HOME", 0) == 0) return fs::path(home_dir().string() + v.substr(5)).lexically_normal();
        if (!v.empty() && v[0] == '/') return v;
    }
    std::string name = xdg_name == "DOWNLOAD" ? "Downloads" : xdg_name;
    for (size_t i = 1; xdg_name != "DOWNLOAD" && i < name.size(); ++i)
        if (name[i] >= 'A' && name[i] <= 'Z') name[i] = static_cast<char>(name[i] + 32);
    std::error_code ec;
    const fs::path dir = home_dir() / name;
    return fs::is_directory(dir, ec) ? dir : home_dir();
}

fs::path executable_path() {
    std::error_code ec;
    std::string p = fs::read_symlink("/proc/self/exe", ec).string();
    const std::string gone = " (deleted)";   // replaced by an update while it runs
    if (p.size() > gone.size() && p.compare(p.size() - gone.size(), gone.size(), gone) == 0) p.resize(p.size() - gone.size());
    return ec ? fs::path() : fs::path(p);
}

} // namespace wsm::platform
