// Mac apps as Linux desktop apps: .desktop files, their icons and the documents they open. Every
// file WSM makes carries an X-WSM-* key, and only files with it are ever replaced or removed.
#include "wsm/shell_integration.hpp"

#include "wsm/app_registry.hpp"
#include "wsm/compositor.hpp"
#include "wsm/paths.hpp"
#include "wsm/platform/http.hpp"
#include "wsm/platform/process.hpp"
#include "wsm/updater.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace wsm::runtime {
namespace fs = std::filesystem;

namespace {

constexpr const char* kInstallerEntry = "wsm-installer.desktop";
constexpr const char* kBundleKey = "X-WSM-Bundle";   // an app's entry: its bundle id
constexpr const char* kOwnKey = "X-WSM-Entry";       // WSM's other files
constexpr const char* kCategory = "X-WSM-App";
// .dmg, .mpkg and .pkg (a xar archive to shared-mime-info).
constexpr const char* kInstallerTypes[] = {"application/x-apple-diskimage", "application/vnd.apple.installer+xml", "application/x-xar"};

// Complete under its name or not there at all: desktops read these the moment they appear.
bool write_atomic(const fs::path& file, const std::string& data, mode_t mode = 0644) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::string part = (file.parent_path() / ".wsm-XXXXXX").string();
    const int fd = ::mkostemp(part.data(), O_CLOEXEC);
    if (fd < 0) return false;
    size_t at = 0;
    while (at < data.size()) {
        const ssize_t n = ::write(fd, data.data() + at, data.size() - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        at += static_cast<size_t>(n);
    }
    const bool ok = at == data.size() && ::fchmod(fd, mode) == 0;
    if (::close(fd) == 0 && ok && ::rename(part.c_str(), file.c_str()) == 0) return true;
    ::unlink(part.c_str());
    return false;
}

std::string read_file(const fs::path& file) {
    std::error_code ec;
    return fs::is_regular_file(file, ec) ? platform::read_text(file.string()) : std::string();
}

// A value of a .desktop file. The app's name comes from whoever made the app: a line break in it
// must not start another key.
std::string value(const std::string& text) {
    std::string o;
    for (char c : text) {
        if (c == '\\') o += "\\\\";
        else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) o += ' ';
        else o += c;
    }
    while (!o.empty() && o.front() == ' ') o.erase(0, 1);
    return o;
}

// A key of the [Desktop Entry] group as it is written.
std::string entry_key(const std::string& text, const std::string& key) {
    std::istringstream in(text);
    bool group = false;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line[0] == '[') group = line == "[Desktop Entry]";
        else if (group && line.rfind(key + "=", 0) == 0) return line.substr(key.size() + 1);
    }
    return {};
}

// What runs wsmlaunch. An AppImage's own files are gone once it ends, so there the AppImage itself
// is started, and starts the program its first argument names.
std::vector<std::string> launcher_command() {
    if (const fs::path image = running_appimage(); !image.empty()) return {image.string(), "wsmlaunch"};
    return {(platform::executable_path().parent_path() / "wsmlaunch").string()};
}
std::string exec_line(std::vector<std::string> command, const std::vector<std::string>& args, const std::string& field) {
    command.insert(command.end(), args.begin(), args.end());
    std::string line;
    for (const auto& a : command) line += (line.empty() ? "" : " ") + desktop_exec_argument(a);
    return line + " " + field;
}

fs::path applications_dir() { return platform::data_home() / "applications"; }
fs::path config_home() { return platform::config_dir().parent_path(); }

// The Desktop folder, or "": user-dirs names the home folder itself where there is none.
fs::path desktop_dir() {
    std::error_code ec;
    const fs::path dir = platform::user_dir("DESKTOP");
    return !fs::is_directory(dir, ec) || fs::equivalent(dir, platform::home_dir(), ec) ? fs::path() : dir;
}

std::vector<fs::path> entries_in(const fs::path& dir) {
    std::vector<fs::path> files;
    std::error_code ec;
    if (dir.empty()) return files;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".desktop") files.push_back(it->path());
    return files;
}

void run_quietly(std::vector<std::string> argv) {   // a missing tool is no error
    platform::RunOptions o;
    o.spawn.argv = std::move(argv);
    o.timeout_ms = 10000;
    platform::run(o);
}

void refresh_caches(const fs::path& programs) {
    run_quietly({"update-desktop-database", "-q", programs.string()});
    // The icon theme specification: a changed folder time tells programs to look again. A cache file
    // is only read where there is one, and is then the only thing read.
    const fs::path theme = programs.parent_path() / "icons" / "hicolor";
    std::error_code ec;
    if (!fs::is_directory(theme, ec)) return;
    ::utimensat(AT_FDCWD, theme.c_str(), nullptr, 0);
    if (fs::exists(theme / "icon-theme.cache", ec)) run_quietly({"gtk-update-icon-cache", "-q", "-t", "-f", theme.string()});
}

// ------------------------------------------------------------------ icons

// The PNG inside the .ico WSM keeps per app (or a PNG file itself).
std::string png_of(const fs::path& ico) {
    std::string data = read_file(ico);
    const auto at = data.find("\x89PNG\r\n\x1a\n");
    if (at == std::string::npos) return {};
    data.erase(0, at);
    return data.size() >= 33 && data.compare(12, 4, "IHDR") == 0 ? data : std::string();
}

int icon_folder_size(const std::string& png) {
    uint32_t width = 0;
    for (int i = 16; i < 20; ++i) width = (width << 8) | static_cast<unsigned char>(png[static_cast<size_t>(i)]);
    int best = 16;
    for (int size : {16, 24, 32, 48, 64, 96, 128, 256, 512})   // of the hicolor theme
        if (static_cast<uint32_t>(size) <= width) best = size;
    return best;
}

void remove_icon(const fs::path& programs, const std::string& name) {
    if (name.rfind("WSM.App.", 0) != 0 || name.find('/') != std::string::npos) return;
    std::error_code ec;
    for (fs::directory_iterator it(programs.parent_path() / "icons" / "hicolor", ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code one;
        fs::remove(it->path() / "apps" / (name + ".png"), one);
    }
}

bool install_icon(const fs::path& programs, const std::string& name, const std::string& ico_path) {
    const std::string png = ico_path.empty() ? std::string() : png_of(ico_path);
    if (png.empty()) return false;
    remove_icon(programs, name);   // the last one may have had another size
    const std::string size = std::to_string(icon_folder_size(png));
    return write_atomic(programs.parent_path() / "icons" / "hicolor" / (size + "x" + size) / "apps" / (name + ".png"), png);
}

// ------------------------------------------------------------------ documents

std::vector<fs::path> data_dirs() {
    std::vector<fs::path> dirs = {platform::data_home()};
    std::string list = platform::env("XDG_DATA_DIRS");
    if (list.empty()) list = "/usr/local/share:/usr/share";
    std::istringstream in(list);
    for (std::string d; std::getline(in, d, ':');)
        if (!d.empty() && d[0] == '/') dirs.emplace_back(d);
    return dirs;
}

bool ours(const std::string& entry) { return entry.rfind("WSM.App.", 0) == 0 || entry == kInstallerEntry; }

// The types some program on this PC opens, apart from WSM's own entries.
std::set<std::string> handled_types() {
    std::vector<fs::path> files = {config_home() / "mimeapps.list"};
    for (const auto& d : data_dirs())
        for (const char* name : {"mimeinfo.cache", "mimeapps.list", "defaults.list"}) files.push_back(d / "applications" / name);
    std::set<std::string> types;
    for (const auto& file : files) {
        std::istringstream in(read_file(file));
        bool counts = false;
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line[0] == '[') { counts = line != "[Removed Associations]"; continue; }
            const auto eq = line.find('=');
            if (!counts || eq == std::string::npos) continue;
            std::istringstream ids(line.substr(eq + 1));
            for (std::string id; std::getline(ids, id, ';');)
                if (!id.empty() && !ours(id)) { types.insert(line.substr(0, eq)); break; }
        }
    }
    return types;
}

bool type_name(const std::string& t) {
    const auto slash = t.find('/');
    return slash != std::string::npos && slash != 0 && slash + 1 < t.size() && t.size() < 128 &&
           std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isalnum(c) || std::strchr("/.+-_", c); });
}

fs::path types_file(const std::string& bundle_id) {
    return fs::path(wsm::core::resolve_wsm_root()) / "runtime" / "apps" / "icons" / (bundle_id + ".types");
}

// MimeType= for an app: documents of its own that nothing here opens yet. A desktop without an
// explicit default takes the first entry that lists a type, and the user's own entries come first,
// so listing PDF would make a Mac app the PDF viewer.
std::string document_mime_types(const std::string& bundle_id) {
    std::set<std::string> extensions, types;
    std::istringstream in(read_file(types_file(bundle_id)));
    for (std::string kind, what; in >> kind >> what;) (kind == "ext" ? extensions : types).insert(what);
    if (!extensions.empty())
        for (const auto& d : data_dirs()) {   // shared-mime-info: "50:application/pdf:*.pdf"
            std::istringstream globs(read_file(d / "mime" / "globs2"));
            for (std::string line; std::getline(globs, line);) {
                const auto a = line.find(':'), b = line.find(':', a + 1);
                if (b == std::string::npos || line.compare(b + 1, 2, "*.") != 0) continue;
                if (extensions.count(line.substr(b + 3, line.find(':', b + 3) - b - 3))) types.insert(line.substr(a + 1, b - a - 1));
            }
        }
    const auto handled = handled_types();
    std::string list;
    for (const auto& t : types)
        // Text opens in the text editor through its parent type.
        if (type_name(t) && t.rfind("text/", 0) != 0 && t.rfind("inode/", 0) != 0 && t != "application/octet-stream" && !handled.count(t))
            list += t + ";";
    return list;
}

// ------------------------------------------------------------------ an app's entry

// The menu section for the few apps whose id says it; the Utilities section for the rest.
std::string main_category(const std::string& id) {
    static const std::pair<const char*, const char*> known[] = {
        {"com.apple.dt.", "Development"}, {"com.apple.iWork.", "Office"}, {"com.microsoft.Word", "Office"},
        {"com.microsoft.Excel", "Office"}, {"com.microsoft.Powerpoint", "Office"}, {"com.microsoft.VSCode", "Development"},
        {"com.apple.Safari", "Network"}, {"com.apple.mail", "Network"}, {"com.apple.Music", "AudioVideo"},
        {"com.apple.TV", "AudioVideo"}, {"com.apple.garageband", "AudioVideo"}, {"com.apple.iMovie", "AudioVideo"},
        {"com.apple.FinalCut", "AudioVideo"}, {"com.apple.logic", "AudioVideo"}, {"com.apple.Photos", "Graphics"},
        {"com.adobe.", "Graphics"}, {"com.bohemiancoding.sketch", "Graphics"}, {"com.apple.systempreferences", "Settings"}};
    for (const auto& [prefix, category] : known)
        if (id.rfind(prefix, 0) == 0) return category;
    return "Utility";
}

std::string app_entry(const std::string& name, const std::string& bundle_id, const std::string& app_id, bool has_icon) {
    const std::string shown = value(name).empty() ? value(bundle_id) : value(name);
    std::ostringstream o;
    o << "[Desktop Entry]\nType=Application\nVersion=1.5\nName=" << shown << "\nComment=Mac app, opened by WSM\n"
      << "Exec=" << exec_line(launcher_command(), {bundle_id}, "%F") << "\n"
      << "Icon=" << (has_icon ? app_id : "wsm") << "\nTerminal=false\nStartupNotify=true\nStartupWMClass=" << app_id << "\n"
      << "Categories=" << (start_menu_folder_enabled() ? "" : main_category(bundle_id) + ";") << kCategory << ";\nKeywords=macOS;Mac;WSM;\n";
    if (const std::string types = document_mime_types(bundle_id); !types.empty()) o << "MimeType=" << types << "\n";
    o << kBundleKey << "=" << value(bundle_id) << "\n";
    return o.str();
}

bool is_entry_of(const fs::path& file, const std::string& bundle_id) {
    return !bundle_id.empty() && entry_key(read_file(file), kBundleKey) == value(bundle_id);
}
bool may_write(const fs::path& file, const std::string& bundle_id) {
    std::error_code ec;
    return !fs::exists(fs::symlink_status(file, ec)) || is_entry_of(file, bundle_id);
}

// GNOME's and Xfce's desktops start a file on the Desktop only once it is marked as trusted.
void trust(const fs::path& file) {
    run_quietly({"gio", "set", file.string(), "metadata::trusted", "true"});
    if (std::string sum; platform::sha256_file(file, sum))
        run_quietly({"gio", "set", "-t", "string", file.string(), "metadata::xfce-exe-checksum", sum});
}

std::string shortcut_name(const std::string& app_name, unsigned int variant) {
    std::string name = app_name;
    for (char& c : name) if (c == '/' || static_cast<unsigned char>(c) < 0x20) c = ' ';
    while (!name.empty() && (name.back() == ' ' || name.back() == '.')) name.pop_back();
    while (!name.empty() && (name.front() == ' ' || name.front() == '.')) name.erase(0, 1);   // hidden otherwise
    if (name.size() > 200) {   // of the 255 bytes a file name may have, and not in the middle of a character
        size_t n = 200;
        while (n && (static_cast<unsigned char>(name[n]) & 0xC0) == 0x80) --n;
        name.resize(n);
    }
    if (name.empty()) name = "Mac app";
    if (variant == 1) name += " (macOS)";
    else if (variant > 1) name += " (macOS " + std::to_string(variant) + ")";
    return name + ".desktop";
}

void remove_entries(const fs::path& programs, const fs::path& desktop, const std::string& bundle_id) {
    std::error_code ec;
    std::set<std::string> icons, still_used;
    for (const auto& dir : {programs, desktop})
        for (const auto& file : entries_in(dir)) {
            const std::string text = read_file(file), icon = entry_key(text, "Icon");
            if (entry_key(text, kBundleKey).empty()) continue;
            if (!bundle_id.empty() && !is_entry_of(file, bundle_id)) { still_used.insert(icon); continue; }
            if (fs::remove(file, ec)) icons.insert(icon);
        }
    for (const auto& icon : icons)
        if (!still_used.count(icon)) remove_icon(programs, icon);
}

// ------------------------------------------------------------------ the "WSM Apps" submenu

fs::path menu_file() { return config_home() / "menus" / "applications-merged" / "wsm-apps.menu"; }
fs::path menu_directory_file() { return platform::data_home() / "desktop-directories" / "wsm-apps.directory"; }

void update_submenu() {
    std::error_code ec;
    if (!start_menu_folder_enabled()) {
        if (read_file(menu_file()).find(kCategory) != std::string::npos) fs::remove(menu_file(), ec);
        if (!entry_key(read_file(menu_directory_file()), kOwnKey).empty()) fs::remove(menu_directory_file(), ec);
        return;
    }
    write_atomic(menu_directory_file(), std::string("[Desktop Entry]\nType=Directory\nName=") + kStartMenuFolder + "\nIcon=wsm\n" + kOwnKey + "=menu\n");
    write_atomic(menu_file(), std::string("<!DOCTYPE Menu PUBLIC \"-//freedesktop//DTD Menu 1.0//EN\" \"http://www.freedesktop.org/standards/menu-spec/1.0/menu.dtd\">\n"
                                          "<Menu>\n  <Name>Applications</Name>\n  <Menu>\n    <Name>WSM Apps</Name>\n    <Directory>wsm-apps.directory</Directory>\n"
                                          "    <Include><Category>") + kCategory + "</Category></Include>\n  </Menu>\n</Menu>\n");
}

// ------------------------------------------------------------------ mimeapps.list

// Often a link into the user's dotfiles: the file it leads to is what is replaced.
fs::path mimeapps_file() {
    const fs::path file = config_home() / "mimeapps.list";
    std::error_code ec;
    const fs::path real = fs::canonical(file, ec);
    return ec ? file : real;
}
bool save_mimeapps(const std::string& text) {
    struct stat st {};
    const fs::path file = mimeapps_file();
    return write_atomic(file, text, ::stat(file.c_str(), &st) == 0 ? st.st_mode & 0777 : 0644);
}
// The user's own default for a type ("" = none), in [Default Applications].
std::map<std::string, std::string> user_defaults(const std::string& text) {
    std::map<std::string, std::string> found;
    std::istringstream in(text);
    bool group = false;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line[0] == '[') group = line.rfind("[Default Applications]", 0) == 0;
        else if (const auto eq = line.find('='); group && eq != std::string::npos) found[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return found;
}

} // namespace

std::string desktop_exec_argument(const std::string& arg) {
    // Twice: the Exec key's own quoting, then the backslashes of every string in the file.
    std::string quoted;
    bool plain = !arg.empty();
    for (char c : arg) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && !std::strchr("/._-+:,@", c)) plain = false;
        if (c == '"' || c == '`' || c == '$') quoted += std::string("\\\\") + c;
        else if (c == '\\') quoted += "\\\\\\\\";
        else if (c == '%') quoted += "%%";
        else if (c == '\n') quoted += "\\n";
        else if (c == '\t') quoted += "\\t";
        else if (c == '\r') quoted += "\\r";
        else quoted += c;
    }
    return plain ? arg : "\"" + quoted + "\"";
}

bool create_app_shortcuts_in(const std::string& app_name, const std::string& bundle_id, const std::string& ico_path,
                             const fs::path& programs, const fs::path& desktop, std::string& out_lnk_path) {
    if (programs.empty() || !safe_bundle_id(bundle_id)) return false;
    const std::string app_id = compositor::desktop_app_id("WSM.App." + bundle_id);
    // Two ids can give the same app_id ("a b" and "a-b"): the second one's file gets a number.
    fs::path entry;
    for (unsigned int variant = 1; variant < 100 && entry.empty(); ++variant) {
        const fs::path file = programs / (app_id + (variant == 1 ? "" : "-" + std::to_string(variant)) + ".desktop");
        if (may_write(file, bundle_id)) entry = file;
    }
    if (entry.empty()) return false;
    const bool has_icon = install_icon(programs, app_id, ico_path);
    const std::string text = app_entry(app_name, bundle_id, app_id, has_icon);
    bool ok = write_atomic(entry, text);
    if (ok) out_lnk_path = entry.string();
    if (!desktop.empty()) {
        fs::path shortcut;
        for (unsigned int variant = 0; variant < 100 && shortcut.empty(); ++variant)
            if (const fs::path file = desktop / shortcut_name(app_name, variant); may_write(file, bundle_id)) shortcut = file;
        std::error_code ec;
        for (const auto& old : entries_in(desktop))   // the app's name before an update
            if (old != shortcut && is_entry_of(old, bundle_id)) fs::remove(old, ec);
        if (!shortcut.empty() && write_atomic(shortcut, text, 0755)) trust(shortcut);
        else ok = false;
    }
    refresh_caches(programs);
    return ok;
}

bool create_app_start_menu_shortcut(const std::string& app_name, const std::string& bundle_id, const std::string& ico_path,
                                    std::string& out_lnk_path) {
    update_submenu();
    return create_app_shortcuts_in(app_name, bundle_id, ico_path, applications_dir(), desktop_dir(), out_lnk_path);
}

void remove_app_shortcuts(const std::string&, const std::string& bundle_id) {
    if (bundle_id.empty()) return;
    remove_entries(applications_dir(), desktop_dir(), bundle_id);
    refresh_caches(applications_dir());
}

bool register_windows_shell_associations(const std::string& launcher, std::string& err) {
    const fs::path file = applications_dir() / kInstallerEntry;
    std::error_code ec;
    const std::string existing = read_file(file);
    if (fs::exists(file, ec) && entry_key(existing, kOwnKey).empty()) { err = file.string() + " isn't WSM's."; return false; }
    const auto chosen = user_defaults(read_file(mimeapps_file()));
    const auto handled = handled_types();
    std::string types;
    for (const char* t : kInstallerTypes) {
        const auto mine = chosen.find(t);
        if (!handled.count(t) || (mine != chosen.end() && mine->second.rfind(kInstallerEntry, 0) == 0)) types += std::string(t) + ";";
    }
    const std::vector<std::string> command = running_appimage().empty() ? std::vector<std::string>{launcher} : launcher_command();
    const std::string text = std::string("[Desktop Entry]\nType=Application\nVersion=1.5\nName=Install with WSM\n"
                                         "Comment=Install a Mac app\nExec=") + exec_line(command, {"--install"}, "%f") +
                             "\nIcon=wsm\nTerminal=false\nNoDisplay=true\n" + (types.empty() ? "" : "MimeType=" + types + "\n") + kOwnKey + "=installer\n";
    if (text == existing) return true;   // wsmd asks at each start
    if (!write_atomic(file, text)) { err = "WSM couldn't write " + file.string() + "."; return false; }
    refresh_caches(applications_dir());
    return true;
}

bool make_default_for_installers(std::string& err) {
    std::string text = read_file(mimeapps_file()), lines, kept;
    const auto chosen = user_defaults(text);
    for (const char* t : kInstallerTypes) {
        const auto it = chosen.find(t);
        if (it == chosen.end()) lines += std::string(t) + "=" + kInstallerEntry + "\n";
        else if (it->second.rfind(kInstallerEntry, 0) != 0) kept += std::string(kept.empty() ? "" : ", ") + t + " (" + it->second + ")";
    }
    if (!lines.empty()) {
        const std::string group = "[Default Applications]\n";
        if (!text.empty() && text.back() != '\n') text += '\n';
        auto at = text.rfind(group, 0) == 0 ? 0 : text.find("\n" + group);
        if (at == std::string::npos) text += (text.empty() ? "" : "\n") + group + lines;
        else text.insert(at + (at ? 1 : 0) + group.size(), lines);
        if (!save_mimeapps(text)) { err = "WSM couldn't write " + mimeapps_file().string() + "."; return false; }
    }
    if (!register_windows_shell_associations(launcher_command().front(), err)) return false;
    if (!kept.empty()) err = "Your own choice stays for " + kept + ".";
    return true;
}

int remove_all_desktop_integration() {
    int removed = 0;
    std::error_code ec;
    const fs::path programs = applications_dir(), desktop = desktop_dir();
    for (const auto& dir : {programs, desktop})
        for (const auto& file : entries_in(dir))
            if (!entry_key(read_file(file), kBundleKey).empty()) ++removed;
    remove_entries(programs, desktop, "");
    for (const auto& file : {programs / kInstallerEntry, menu_directory_file()})
        if (!entry_key(read_file(file), kOwnKey).empty() && fs::remove(file, ec)) ++removed;
    if (read_file(menu_file()).find(kCategory) != std::string::npos && fs::remove(menu_file(), ec)) ++removed;

    std::istringstream in(read_file(mimeapps_file()));
    std::string text;
    bool changed = false;
    for (std::string line; std::getline(in, line);) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) {
            std::string list;
            bool had = false;
            std::istringstream ids(line.substr(eq + 1));
            for (std::string id; std::getline(ids, id, ';');) {
                if (id.empty()) continue;
                if (ours(id)) had = true;
                else list += id + ";";
            }
            if (had) {
                changed = true;
                if (list.empty()) continue;
                line = line.substr(0, eq + 1) + list;
            }
        }
        text += line + "\n";
    }
    if (changed) save_mimeapps(text);
    refresh_caches(programs);
    return removed;
}

namespace {
// The text between a key's <array> and its </array>.
std::string plist_array(const std::string& xml, const std::string& key, size_t& from) {
    const std::string name = "<key>" + key + "</key>";
    const size_t at = xml.find(name, from);
    if (at == std::string::npos) { from = std::string::npos; return {}; }
    from = at + name.size();
    size_t p = xml.find_first_not_of(" \t\r\n", from);
    if (p == std::string::npos) return {};
    if (xml.compare(p, 8, "<string>") == 0) return xml.substr(p, xml.find("</string>", p) - p + 9);   // one value, no array
    if (xml.compare(p, 7, "<array>") != 0) return {};
    const size_t begin = p + 7;
    for (int depth = 1; depth;) {
        const size_t open = xml.find("<array>", p + 7), close = xml.find("</array>", p + 7);
        if (close == std::string::npos) return {};
        depth += open < close ? 1 : -1;
        p = std::min(open, close);
    }
    return xml.substr(begin, p - begin);
}
void collect(const std::string& xml, const std::string& key, const char* kind, std::set<std::string>& out) {
    for (size_t from = 0; from != std::string::npos;) {
        const std::string list = plist_array(xml, key, from);
        for (size_t p = 0; (p = list.find("<string>", p)) != std::string::npos;) {
            const size_t e = list.find("</string>", p += 8);
            if (e == std::string::npos) break;
            std::string s = list.substr(p, e - p);
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const bool good = !s.empty() && s.size() < 100 && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isalnum(c) || std::strchr("/.+-_", c); });
            if (good && out.size() < 500) out.insert(std::string(kind) + " " + s);
        }
    }
}
} // namespace

void record_document_types(const std::string& bundle_id, const std::string& info_plist) {
    if (!safe_bundle_id(bundle_id)) return;
    std::set<std::string> lines;
    size_t from = 0;
    const std::string documents = plist_array(info_plist, "CFBundleDocumentTypes", from);
    from = 0;
    const std::string exported = plist_array(info_plist, "UTExportedTypeDeclarations", from);
    collect(documents, "CFBundleTypeExtensions", "ext", lines);
    collect(documents, "CFBundleTypeMIMETypes", "mime", lines);
    collect(exported, "public.filename-extension", "ext", lines);
    collect(exported, "public.mime-type", "mime", lines);
    std::error_code ec;
    const fs::path file = types_file(bundle_id);
    if (lines.empty()) { fs::remove(file, ec); return; }
    std::string text;
    for (const auto& l : lines) text += l + "\n";
    write_atomic(file, text);
}

} // namespace wsm::runtime
