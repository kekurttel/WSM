// File dialogs, messages and "open with": the desktop portal over D-Bus where there is one (it shows
// the desktop's own dialogs on Wayland too), else zenity or kdialog.
#include "wsm/platform/dialogs.hpp"

#include "wsm/platform/dirs.hpp"
#include "wsm/platform/process.hpp"
#include "wsm/platform/system.hpp"

#include <dbus/dbus.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <memory>

namespace wsm::platform {
namespace detail {

// A connection of its own for each caller: a shared one's signals would go to whichever thread
// reads first. Null without a bus; never starts one (libdbus's X11 autolaunch would).
DBusConnection* open_bus(bool system) {
    dbus_threads_init_default();
    if (system) {
        DBusConnection* c = dbus_bus_get_private(DBUS_BUS_SYSTEM, nullptr);
        if (c) dbus_connection_set_exit_on_disconnect(c, FALSE);
        return c;
    }
    std::string address = env("DBUS_SESSION_BUS_ADDRESS");
    if (address.empty()) {
        const std::string dir = env("XDG_RUNTIME_DIR");
        struct stat st {};
        if (dir.empty() || ::stat((dir + "/bus").c_str(), &st) != 0) return nullptr;
        char* escaped = dbus_address_escape_value((dir + "/bus").c_str());
        if (!escaped) return nullptr;
        address = std::string("unix:path=") + escaped;
        dbus_free(escaped);
    }
    DBusConnection* c = dbus_connection_open_private(address.c_str(), nullptr);
    if (!c) return nullptr;
    dbus_connection_set_exit_on_disconnect(c, FALSE);
    if (!dbus_bus_register(c, nullptr)) {
        dbus_connection_close(c);
        dbus_connection_unref(c);
        return nullptr;
    }
    return c;
}

} // namespace detail

namespace {
namespace fs = std::filesystem;

constexpr const char* kPortal = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalPath = "/org/freedesktop/portal/desktop";

struct CloseConnection {
    void operator()(DBusConnection* c) const {
        dbus_connection_close(c);
        dbus_connection_unref(c);
    }
};
struct UnrefMessage { void operator()(DBusMessage* m) const { dbus_message_unref(m); } };
using Connection = std::unique_ptr<DBusConnection, CloseConnection>;
using Message = std::unique_ptr<DBusMessage, UnrefMessage>;

Connection session() { return Connection(detail::open_bus(false)); }

Message method(const char* service, const char* path, const char* interface, const char* name) {
    return Message(dbus_message_new_method_call(service, path, interface, name));
}
// The answer, or null for an error reply or none in time.
Message ask(DBusConnection* c, DBusMessage* m, int timeout_ms) {
    DBusError e;
    dbus_error_init(&e);
    Message reply(dbus_connection_send_with_reply_and_block(c, m, timeout_ms, &e));
    if (dbus_error_is_set(&e)) dbus_error_free(&e);
    return reply;
}

void put_string(DBusMessageIter* it, const std::string& s) {
    // libdbus ends the program on text that isn't UTF-8.
    const char* p = s.c_str();
    if (!dbus_validate_utf8(p, nullptr)) p = "?";
    dbus_message_iter_append_basic(it, DBUS_TYPE_STRING, &p);
}
template <typename Fill>
void put_option(DBusMessageIter* dict, const char* key, const char* signature, Fill fill) {
    DBusMessageIter entry, value;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, signature, &value);
    fill(&value);
    dbus_message_iter_close_container(&entry, &value);
    dbus_message_iter_close_container(dict, &entry);
}
void put_bool(DBusMessageIter* dict, const char* key, bool on) {
    put_option(dict, key, "b", [&](DBusMessageIter* v) {
        const dbus_bool_t b = on;
        dbus_message_iter_append_basic(v, DBUS_TYPE_BOOLEAN, &b);
    });
}

uint32_t portal_version(DBusConnection* c, const char* interface) {
    Message m = method(kPortal, kPortalPath, "org.freedesktop.DBus.Properties", "Get");
    const char* name = "version";
    dbus_message_append_args(m.get(), DBUS_TYPE_STRING, &interface, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
    Message reply = ask(c, m.get(), 5000);
    DBusMessageIter it, v;
    dbus_uint32_t version = 0;
    if (reply && dbus_message_iter_init(reply.get(), &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_VARIANT) {
        dbus_message_iter_recurse(&it, &v);
        if (dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_UINT32) dbus_message_iter_get_basic(&v, &version);
    }
    return version;
}

bool unreserved(unsigned char c) { return std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/'; }

std::string file_uri(const std::string& path) {
    std::error_code ec;
    const std::string full = fs::absolute(path, ec).lexically_normal().string();
    std::string out = "file://";
    for (unsigned char c : full) {
        if (c < 0x80 && unreserved(c)) { out += static_cast<char>(c); continue; }
        char hex[4];
        std::snprintf(hex, sizeof(hex), "%%%02X", c);
        out += hex;
    }
    return out;
}

// "" for anything but a file on this PC.
std::string path_of_uri(const std::string& uri) {
    if (uri.compare(0, 7, "file://") != 0) return {};
    const auto slash = uri.find('/', 7);
    if (slash == std::string::npos) return {};
    const std::string host = uri.substr(7, slash - 7);
    if (!host.empty() && host != "localhost") {
        char own[256] = {};
        if (::gethostname(own, sizeof(own) - 1) != 0 || host != own) return {};
    }
    auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; };
    std::string out;
    for (size_t i = slash; i < uri.size(); ++i) {
        if (uri[i] == '%' && i + 2 < uri.size() && digit(uri[i + 1]) >= 0 && digit(uri[i + 2]) >= 0) {
            const char c = static_cast<char>(digit(uri[i + 1]) * 16 + digit(uri[i + 2]));
            if (!c) return {};
            out += c;
            i += 2;
        } else out += uri[i];
    }
    return out;
}

enum class Picked { Chosen, Cancelled, Unavailable };

// Portal patterns are case-sensitive, and disk images are as often named .DMG.
std::vector<std::string> both_cases(const std::vector<std::string>& globs) {
    std::vector<std::string> out;
    for (const auto& g : globs) {
        std::string upper = g;
        for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        out.push_back(g);
        if (upper != g) out.push_back(upper);
    }
    return out;
}

Picked portal_pick(const std::string& title, bool folder, const std::vector<FileFilter>& filters, std::string& path) {
    Connection c = session();
    if (!c) return Picked::Unavailable;
    constexpr const char* kChooser = "org.freedesktop.portal.FileChooser";
    // Without the chooser interface there is no backend for it; "directory" came with version 3.
    const uint32_t version = portal_version(c.get(), kChooser);
    if (version == 0 || (folder && version < 3)) return Picked::Unavailable;

    // The answer is a signal of a request object whose path follows from this connection's name and
    // the token: subscribed before the call, so it can't come too early.
    static std::atomic<unsigned> next{1};
    const std::string token = "wsm" + std::to_string(::getpid()) + "_" + std::to_string(next++);
    std::string sender = dbus_bus_get_unique_name(c.get());
    if (!sender.empty() && sender[0] == ':') sender.erase(0, 1);
    std::replace(sender.begin(), sender.end(), '.', '_');
    std::string request = std::string(kPortalPath) + "/request/" + sender + "/" + token;
    auto listen = [&](const std::string& object) {
        dbus_bus_add_match(c.get(), ("type='signal',interface='org.freedesktop.portal.Request',member='Response',path='" + object + "'").c_str(), nullptr);
    };
    listen(request);
    dbus_bus_add_match(c.get(), ("type='signal',sender='org.freedesktop.DBus',member='NameOwnerChanged',arg0='" + std::string(kPortal) + "'").c_str(), nullptr);
    dbus_connection_flush(c.get());

    Message m = method(kPortal, kPortalPath, kChooser, "OpenFile");
    DBusMessageIter it, dict;
    dbus_message_iter_init_append(m.get(), &it);
    put_string(&it, "");   // no parent window
    put_string(&it, title);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
    put_option(&dict, "handle_token", "s", [&](DBusMessageIter* v) { put_string(v, token); });
    if (folder) put_bool(&dict, "directory", true);
    if (!filters.empty())
        put_option(&dict, "filters", "a(sa(us))", [&](DBusMessageIter* v) {
            DBusMessageIter list, one, globs, glob;
            dbus_message_iter_open_container(v, DBUS_TYPE_ARRAY, "(sa(us))", &list);
            for (const auto& f : filters) {
                dbus_message_iter_open_container(&list, DBUS_TYPE_STRUCT, nullptr, &one);
                put_string(&one, f.name);
                dbus_message_iter_open_container(&one, DBUS_TYPE_ARRAY, "(us)", &globs);
                for (const auto& g : both_cases(f.globs)) {
                    const dbus_uint32_t is_glob = 0;
                    dbus_message_iter_open_container(&globs, DBUS_TYPE_STRUCT, nullptr, &glob);
                    dbus_message_iter_append_basic(&glob, DBUS_TYPE_UINT32, &is_glob);
                    put_string(&glob, g);
                    dbus_message_iter_close_container(&globs, &glob);
                }
                dbus_message_iter_close_container(&one, &globs);
                dbus_message_iter_close_container(&list, &one);
            }
            dbus_message_iter_close_container(v, &list);
        });
    dbus_message_iter_close_container(&it, &dict);

    Message reply = ask(c.get(), m.get(), 30000);
    const char* handle = nullptr;
    if (!reply || !dbus_message_get_args(reply.get(), nullptr, DBUS_TYPE_OBJECT_PATH, &handle, DBUS_TYPE_INVALID)) return Picked::Unavailable;
    if (request != handle) listen(request = handle);   // portals before 0.9 made the path up

    // As long as the user takes. What came in during the call above is waiting already.
    for (;;) {
        while (Message s{dbus_connection_pop_message(c.get())}) {
            if (dbus_message_is_signal(s.get(), "org.freedesktop.DBus", "NameOwnerChanged")) {
                const char *name = "", *was = "", *now = "";
                if (dbus_message_get_args(s.get(), nullptr, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &was, DBUS_TYPE_STRING, &now, DBUS_TYPE_INVALID) &&
                    std::string(name) == kPortal && !*now) return Picked::Unavailable;   // it crashed
                continue;
            }
            if (!dbus_message_is_signal(s.get(), "org.freedesktop.portal.Request", "Response") || !dbus_message_has_path(s.get(), request.c_str())) continue;
            DBusMessageIter r, results;
            dbus_uint32_t code = 2;
            if (!dbus_message_iter_init(s.get(), &r) || dbus_message_iter_get_arg_type(&r) != DBUS_TYPE_UINT32) return Picked::Unavailable;
            dbus_message_iter_get_basic(&r, &code);
            if (code == 1) return Picked::Cancelled;
            if (code != 0 || !dbus_message_iter_next(&r) || dbus_message_iter_get_arg_type(&r) != DBUS_TYPE_ARRAY) return Picked::Unavailable;
            for (dbus_message_iter_recurse(&r, &results); dbus_message_iter_get_arg_type(&results) == DBUS_TYPE_DICT_ENTRY; dbus_message_iter_next(&results)) {
                DBusMessageIter entry, value, uris;
                const char* key = "";
                dbus_message_iter_recurse(&results, &entry);
                dbus_message_iter_get_basic(&entry, &key);
                if (std::string(key) != "uris" || !dbus_message_iter_next(&entry)) continue;
                dbus_message_iter_recurse(&entry, &value);
                if (dbus_message_iter_get_arg_type(&value) != DBUS_TYPE_ARRAY) continue;
                dbus_message_iter_recurse(&value, &uris);
                if (dbus_message_iter_get_arg_type(&uris) != DBUS_TYPE_STRING) continue;
                const char* uri = "";
                dbus_message_iter_get_basic(&uris, &uri);
                path = path_of_uri(uri);
            }
            return path.empty() ? Picked::Cancelled : Picked::Chosen;
        }
        if (!dbus_connection_read_write(c.get(), -1)) return Picked::Unavailable;
    }
}

bool has_display() { return !env("WAYLAND_DISPLAY").empty() || !env("DISPLAY").empty(); }

RunResult run_program(std::vector<std::string> argv) {
    RunOptions o;
    o.spawn.argv = std::move(argv);
    return run(o);
}

std::string joined(const std::vector<std::string>& words) {
    std::string out;
    for (const auto& w : words) out += (out.empty() ? "" : " ") + w;
    return out;
}

std::string program_pick(const std::string& title, bool folder, const std::vector<FileFilter>& filters) {
    if (!has_display()) return {};
    std::vector<std::string> zenity = {"zenity", "--file-selection", "--title=" + title};
    if (folder) zenity.push_back("--directory");
    for (const auto& f : filters) zenity.push_back("--file-filter=" + f.name + " | " + joined(both_cases(f.globs)));
    std::vector<std::string> kdialog = {"kdialog", "--title", title, folder ? "--getexistingdirectory" : "--getopenfilename", home_dir().string()};
    if (!filters.empty() && !folder) {
        std::string all;
        for (const auto& f : filters) all += (all.empty() ? "" : "\n") + f.name + " (" + joined(both_cases(f.globs)) + ")";
        kdialog.push_back(all);
    }
    for (const auto& argv : {zenity, kdialog}) {
        const RunResult r = run_program(argv);
        if (!r.started) continue;
        if (r.code != 0) return {};   // cancelled
        // GTK writes warnings to the same place, so the path is the last line that is one.
        std::string out = r.output;
        while (!out.empty() && out.back() == '\n') out.pop_back();
        const auto line = out.rfind('\n');
        if (line != std::string::npos) out.erase(0, line + 1);
        std::error_code ec;
        if (fs::exists(out, ec)) return out;
        return {};
    }
    return {};
}

std::string pick(const std::string& title, bool folder, const std::vector<FileFilter>& filters) {
    std::string path;
    switch (portal_pick(title, folder, filters, path)) {
        case Picked::Chosen: return path;
        case Picked::Cancelled: return {};
        case Picked::Unavailable: break;
    }
    return program_pick(title, folder, filters);
}

bool is_url(const std::string& s) {
    size_t i = 0;
    while (i < s.size() && (std::isalnum(static_cast<unsigned char>(s[i])) || s[i] == '+' || s[i] == '-' || s[i] == '.')) ++i;
    return (i > 1 && s.compare(i, 3, "://") == 0) || s.rfind("mailto:", 0) == 0;
}

// Programs opened for the user aren't WSM's: they stay when WSM ends.
bool open_with_xdg_open(const std::string& target) {
    if (!has_display()) return false;   // it would try text browsers
    SpawnOptions o;
    o.argv = {"xdg-open", target};
    o.owned = false;
    o.die_with_parent = false;
    o.new_session = true;
    Process p = Process::spawn(o);
    if (!p) return false;
    // On some desktops it stays until the program it opened ends; a failure shows at once.
    const auto code = p.wait(3000);
    return !code || *code == 0;
}

bool open_with_portal(const std::string& target) {
    Connection c = session();
    if (!c) return false;
    const bool url = is_url(target);
    // The portal takes files only as a descriptor.
    const int fd = url ? -1 : ::open(target.c_str(), O_RDONLY | O_CLOEXEC);
    if (!url && fd < 0) return false;
    Message m = method(kPortal, kPortalPath, "org.freedesktop.portal.OpenURI", url ? "OpenURI" : "OpenFile");
    DBusMessageIter it, dict;
    dbus_message_iter_init_append(m.get(), &it);
    put_string(&it, "");
    if (url) put_string(&it, target);
    else dbus_message_iter_append_basic(&it, DBUS_TYPE_UNIX_FD, &fd);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
    dbus_message_iter_close_container(&it, &dict);
    if (fd >= 0) ::close(fd);   // the message has its own copy
    return ask(c.get(), m.get(), 10000) != nullptr;
}

} // namespace

std::string pick_file(const std::string& title, const std::vector<FileFilter>& filters) { return pick(title, false, filters); }
std::string pick_folder(const std::string& title) { return pick(title, true, {}); }

void show_message(const std::string& title, const std::string& text, bool error) {
    if (has_display()) {
        if (run_program({"zenity", error ? "--error" : "--info", "--no-markup", "--title=" + title, "--text=" + text}).started) return;
        if (run_program({"kdialog", "--title", title, error ? "--error" : "--msgbox", text}).started) return;
    }
    if (!notify(title, text)) std::fprintf(stderr, "%s: %s\n", title.c_str(), text.c_str());
}

bool notify(const std::string& title, const std::string& text) {
    Connection c = session();
    if (!c) return false;
    constexpr const char *kService = "org.freedesktop.Notifications", *kPath = "/org/freedesktop/Notifications";
    // Servers that take markup in the body would drop a "<" and what follows.
    std::string body = text;
    Message caps = ask(c.get(), method(kService, kPath, kService, "GetCapabilities").get(), 5000);
    if (!caps) return false;
    char** list = nullptr;
    int count = 0;
    if (dbus_message_get_args(caps.get(), nullptr, DBUS_TYPE_ARRAY, DBUS_TYPE_STRING, &list, &count, DBUS_TYPE_INVALID)) {
        if (std::any_of(list, list + count, [](const char* s) { return std::string(s) == "body-markup"; })) {
            body.clear();
            for (char ch : text) body += ch == '&' ? "&amp;" : ch == '<' ? "&lt;" : ch == '>' ? "&gt;" : std::string(1, ch);
        }
        dbus_free_string_array(list);
    }
    Message m = method(kService, kPath, kService, "Notify");
    DBusMessageIter it, sub;
    dbus_message_iter_init_append(m.get(), &it);
    const dbus_uint32_t replaces = 0;
    const dbus_int32_t timeout = -1;
    put_string(&it, "WSM");
    dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &replaces);
    put_string(&it, "wsm");
    put_string(&it, title);
    put_string(&it, body);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &sub);
    dbus_message_iter_close_container(&it, &sub);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &sub);
    dbus_message_iter_close_container(&it, &sub);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &timeout);
    return ask(c.get(), m.get(), 5000) != nullptr;
}

// xdg-open first: it uses the program the user chose, where the portal may ask again.
bool open_external(const std::string& path_or_url) {
    if (path_or_url.empty()) return false;
    std::string target = path_or_url;
    if (!is_url(target)) {
        std::error_code ec;
        const auto full = fs::absolute(target, ec);
        if (ec || !fs::exists(full, ec)) return false;
        target = full.string();   // never taken for an option either
    }
    return open_with_xdg_open(target) || open_with_portal(target);
}

bool reveal_in_file_manager(const std::string& path) {
    std::error_code ec;
    if (path.empty() || !fs::exists(path, ec)) return false;
    if (Connection c = session()) {
        Message m = method("org.freedesktop.FileManager1", "/org/freedesktop/FileManager1", "org.freedesktop.FileManager1", "ShowItems");
        DBusMessageIter it, uris;
        dbus_message_iter_init_append(m.get(), &it);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &uris);
        put_string(&uris, file_uri(path));
        dbus_message_iter_close_container(&it, &uris);
        put_string(&it, "");
        if (ask(c.get(), m.get(), 8000)) return true;
    }
    const fs::path full = fs::absolute(path, ec);
    return open_external(fs::is_directory(full, ec) ? full.string() : full.parent_path().string());
}

} // namespace wsm::platform
