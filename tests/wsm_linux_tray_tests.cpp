// The tray icon and the desktop dialogs against a panel, a portal and a file manager made here, on
// a D-Bus session of the test's own (dbus-run-session): the user's session is never touched.
#include "wsm/platform/dialogs.hpp"
#include "wsm/platform/process.hpp"
#include "wsm/platform/system.hpp"
#include "wsm/platform/tray.hpp"

#include <cstdio>

#if __has_include(<dbus/dbus.h>)
#include <dbus/dbus.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <thread>

using namespace wsm::platform;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

static bool soon(const std::function<bool()>& f, int ms = 5000) {
    for (int i = 0; i < ms / 20; ++i) {
        if (f()) return true;
        sleep_ms(20);
    }
    return f();
}

// One connection that owns some names, answers what `on_call` knows and notes the rest.
class FakeService {
public:
    using Handler = std::function<DBusMessage*(DBusConnection*, DBusMessage*)>;
    FakeService(std::vector<std::string> names, Handler h) : handler_(std::move(h)) {
        bus_ = dbus_bus_get_private(DBUS_BUS_SESSION, nullptr);
        dbus_connection_set_exit_on_disconnect(bus_, FALSE);
        for (const auto& n : names) CHECK(dbus_bus_request_name(bus_, n.c_str(), 0, nullptr) == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER);
        thread_ = std::thread([this] {
            while (!stop_ && dbus_connection_read_write(bus_, 20))
                while (DBusMessage* m = dbus_connection_pop_message(bus_)) {
                    if (dbus_message_get_type(m) == DBUS_MESSAGE_TYPE_METHOD_CALL) {
                        DBusMessage* r = handler_(bus_, m);
                        if (!r) r = dbus_message_new_error(m, DBUS_ERROR_UNKNOWN_METHOD, "no");
                        dbus_connection_send(bus_, r, nullptr);
                        dbus_connection_flush(bus_);
                        dbus_message_unref(r);
                    }
                    dbus_message_unref(m);
                }
        });
    }
    ~FakeService() {
        stop_ = true;
        thread_.join();
        dbus_connection_close(bus_);
        dbus_connection_unref(bus_);
    }
private:
    Handler handler_;
    DBusConnection* bus_ = nullptr;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

struct Registered {
    std::mutex m;
    std::vector<std::string> names;
    std::string last() { std::lock_guard<std::mutex> l(m); return names.empty() ? "" : names.back(); }
    size_t count() { std::lock_guard<std::mutex> l(m); return names.size(); }
};
static std::unique_ptr<FakeService> watcher(Registered& r) {
    return std::make_unique<FakeService>(std::vector<std::string>{"org.kde.StatusNotifierWatcher"}, [&r](DBusConnection*, DBusMessage* m) -> DBusMessage* {
        const char* name = nullptr;
        if (!dbus_message_is_method_call(m, "org.kde.StatusNotifierWatcher", "RegisterStatusNotifierItem") ||
            !dbus_message_get_args(m, nullptr, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID)) return nullptr;
        std::lock_guard<std::mutex> l(r.m);
        r.names.push_back(name);
        return dbus_message_new_method_return(m);
    });
}

// ---- a panel's side

struct Panel {
    DBusConnection* bus = dbus_bus_get_private(DBUS_BUS_SESSION, nullptr);
    std::string item;
    ~Panel() { dbus_connection_close(bus); dbus_connection_unref(bus); }
    DBusMessage* call(DBusMessage* m) {
        DBusError e;
        dbus_error_init(&e);
        DBusMessage* r = dbus_connection_send_with_reply_and_block(bus, m, 3000, &e);
        dbus_message_unref(m);
        error = dbus_error_is_set(&e) ? e.name : "";
        dbus_error_free(&e);
        return r;
    }
    DBusMessage* method(const char* path, const char* interface, const char* name) {
        return dbus_message_new_method_call(item.c_str(), path, interface, name);
    }
    std::string error;
};

// A value as text, containers in brackets: enough to compare a whole answer at once.
static std::string text_of(DBusMessageIter* it) {
    std::string out;
    for (int type; (type = dbus_message_iter_get_arg_type(it)) != DBUS_TYPE_INVALID; dbus_message_iter_next(it)) {
        if (!out.empty()) out += ' ';
        if (dbus_type_is_basic(type)) {
            DBusBasicValue v;
            dbus_message_iter_get_basic(it, &v);
            if (type == DBUS_TYPE_STRING || type == DBUS_TYPE_OBJECT_PATH) out += std::string("'") + v.str + "'";
            else if (type == DBUS_TYPE_BOOLEAN) out += v.bool_val ? "true" : "false";
            else out += std::to_string(type == DBUS_TYPE_INT32 ? v.i32 : static_cast<int>(v.u32));
        } else {
            DBusMessageIter sub;
            dbus_message_iter_recurse(it, &sub);
            out += "(" + text_of(&sub) + ")";
        }
    }
    return out;
}
static std::string text_of(DBusMessage* m) {
    if (!m) return "(none)";
    DBusMessageIter it;
    const std::string s = dbus_message_iter_init(m, &it) ? text_of(&it) : "";
    dbus_message_unref(m);
    return s;
}

static void test_tray() {
    std::atomic<int> opened{0}, first{0}, last{0};
    std::thread::id action_thread;
    Tray tray;
    const std::vector<TrayMenuItem> menu = {
        {"Open _WSM", [&] { ++first; }}, {"", {}}, {"Quit", [&] { action_thread = std::this_thread::get_id(); ++last; tray.stop(); }}};

    // Started before any panel: it registers when one appears.
    CHECK(tray.start("wsm-test", "WSM — test", "/some/folder/wsm.png", menu, [&] { ++opened; }));
    Registered seen;
    auto panel_service = watcher(seen);
    CHECK(soon([&] { return seen.count() == 1; }));
    Panel panel;
    panel.item = seen.last();
    CHECK(panel.item.rfind("org.kde.StatusNotifierItem-", 0) == 0);

    auto property = [&](const char* path, const char* interface, const char* name) {
        DBusMessage* m = panel.method(path, "org.freedesktop.DBus.Properties", "Get");
        dbus_message_append_args(m, DBUS_TYPE_STRING, &interface, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
        return text_of(panel.call(m));
    };
    const char *kItem = "org.kde.StatusNotifierItem", *kMenu = "com.canonical.dbusmenu";
    CHECK(property("/StatusNotifierItem", kItem, "Id") == "('wsm-test')");
    CHECK(property("/StatusNotifierItem", kItem, "Title") == "('WSM — test')");
    CHECK(property("/StatusNotifierItem", kItem, "Status") == "('Active')");
    CHECK(property("/StatusNotifierItem", kItem, "IconName") == "('wsm')");
    CHECK(property("/StatusNotifierItem", kItem, "IconThemePath") == "('/some/folder')");
    CHECK(property("/StatusNotifierItem", kItem, "ItemIsMenu") == "(false)");
    CHECK(property("/StatusNotifierItem", kItem, "ToolTip") == "(('' () 'WSM — test' ''))");
    CHECK(property("/StatusNotifierItem", kItem, "Menu") == "('/MenuBar')");
    CHECK(property("/StatusNotifierItem", kItem, "Nonsense") == "(none)");
    CHECK(panel.error == DBUS_ERROR_UNKNOWN_PROPERTY);
    CHECK(property("/MenuBar", kMenu, "Version") == "(3)");
    {
        DBusMessage* m = panel.method("/StatusNotifierItem", "org.freedesktop.DBus.Properties", "GetAll");
        dbus_message_append_args(m, DBUS_TYPE_STRING, &kItem, DBUS_TYPE_INVALID);
        const std::string all = text_of(panel.call(m));
        CHECK(all.find("'Category' ('ApplicationStatus')") != std::string::npos);
        CHECK(all.find("'IconPixmap' (())") != std::string::npos);
        m = panel.method("/MenuBar", "org.freedesktop.DBus.Introspectable", "Introspect");
        CHECK(text_of(panel.call(m)).find("GetLayout") != std::string::npos);
        m = panel.method("/Nowhere", kItem, "Activate");
        CHECK(text_of(panel.call(m)) == "(none)" && panel.error == DBUS_ERROR_UNKNOWN_OBJECT);
    }

    // The menu, as a panel reads it.
    auto layout = [&](dbus_int32_t parent, dbus_int32_t depth, std::vector<const char*> names) {
        DBusMessage* m = panel.method("/MenuBar", kMenu, "GetLayout");
        const char** list = names.data();
        dbus_message_append_args(m, DBUS_TYPE_INT32, &parent, DBUS_TYPE_INT32, &depth, DBUS_TYPE_ARRAY, DBUS_TYPE_STRING, &list,
                                 static_cast<int>(names.size()), DBUS_TYPE_INVALID);
        return text_of(panel.call(m));
    };
    CHECK(layout(0, -1, {}) ==
          "1 (0 (('children-display' ('submenu'))) ("
          "((1 (('label' ('Open __WSM')) ('enabled' (true)) ('visible' (true))) ())) "
          "((2 (('type' ('separator'))) ())) "
          "((3 (('label' ('Quit')) ('enabled' (true)) ('visible' (true))) ()))))");
    CHECK(layout(0, 0, {}) == "1 (0 (('children-display' ('submenu'))) ())");
    CHECK(layout(3, -1, {"label"}) == "1 (3 (('label' ('Quit'))) ())");
    CHECK(layout(9, -1, {}) == "(none)");
    {
        DBusMessage* m = panel.method("/MenuBar", kMenu, "GetGroupProperties");
        const dbus_int32_t ids[] = {2, 3, 42}, *list = ids;
        const char *names[] = {"label", "type"}, **wanted = names;
        dbus_message_append_args(m, DBUS_TYPE_ARRAY, DBUS_TYPE_INT32, &list, 3, DBUS_TYPE_ARRAY, DBUS_TYPE_STRING, &wanted, 2, DBUS_TYPE_INVALID);
        CHECK(text_of(panel.call(m)) == "((2 (('type' ('separator')))) (3 (('label' ('Quit')))))");
        m = panel.method("/MenuBar", kMenu, "AboutToShow");
        dbus_message_append_args(m, DBUS_TYPE_INT32, &ids[0], DBUS_TYPE_INVALID);
        CHECK(text_of(panel.call(m)) == "false");
    }

    auto event = [&](dbus_int32_t id, const char* what) {
        DBusMessage* m = panel.method("/MenuBar", kMenu, "Event");
        DBusMessageIter it, v;
        const dbus_int32_t data = 0;
        const dbus_uint32_t when = 0;
        dbus_message_iter_init_append(m, &it);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &id);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &what);
        dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "i", &v);
        dbus_message_iter_append_basic(&v, DBUS_TYPE_INT32, &data);
        dbus_message_iter_close_container(&it, &v);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &when);
        return text_of(panel.call(m));
    };
    CHECK(event(1, "hovered").empty());
    CHECK(event(2, "clicked").empty());    // the separator does nothing
    CHECK(event(77, "clicked").empty());
    CHECK(event(1, "clicked").empty());
    CHECK(soon([&] { return first == 1; }));
    {
        DBusMessage* m = panel.method("/StatusNotifierItem", kItem, "Activate");
        const dbus_int32_t x = 5, y = 6;
        dbus_message_append_args(m, DBUS_TYPE_INT32, &x, DBUS_TYPE_INT32, &y, DBUS_TYPE_INVALID);
        CHECK(text_of(panel.call(m)).empty());
        CHECK(soon([&] { return opened == 1; }));
    }

    // The panel restarts: the icon must come back by itself.
    panel_service.reset();
    panel_service = watcher(seen);
    CHECK(soon([&] { return seen.count() == 2; }));
    CHECK(seen.last() == panel.item);

    // "Quit" stops the tray from its own thread, and the icon's name leaves the bus.
    CHECK(event(3, "clicked").empty());
    CHECK(soon([&] { return last == 1; }));
    CHECK(action_thread != std::this_thread::get_id());
    CHECK(soon([&] { return !dbus_bus_name_has_owner(panel.bus, panel.item.c_str(), nullptr); }));
    CHECK(first == 1 && last == 1 && opened == 1);
    tray.stop();                                            // again: nothing to do
    CHECK(tray.start("wsm-test", "again", "wsm", menu, {}));   // and it can start once more
    CHECK(soon([&] { return seen.count() == 3; }));
}

static void test_dialogs() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("wsm-tray-test-" + std::to_string(process_id()));
    const fs::path file = dir / "50% ä+ (1).dmg";
    fs::create_directories(dir);
    std::ofstream(file) << "x";
    CHECK(pick_file("nobody there").empty());   // no portal, no display
    CHECK(!notify("nobody", "there"));

    std::mutex m;
    std::string asked, revealed, notified;
    dbus_uint32_t code = 0;
    FakeService desktop({"org.freedesktop.portal.Desktop", "org.freedesktop.FileManager1", "org.freedesktop.Notifications"},
                        [&](DBusConnection* bus, DBusMessage* call) -> DBusMessage* {
        std::lock_guard<std::mutex> l(m);
        DBusMessageIter it, sub;
        const std::string member = dbus_message_get_member(call);
        dbus_message_iter_init(call, &it);
        DBusMessage* r = dbus_message_new_method_return(call);
        if (member == "Get") {
            const dbus_uint32_t version = 4;
            dbus_message_iter_init_append(r, &it);
            dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "u", &sub);
            dbus_message_iter_append_basic(&sub, DBUS_TYPE_UINT32, &version);
            dbus_message_iter_close_container(&it, &sub);
        } else if (member == "OpenFile") {
            asked = text_of(&it);
            const auto at = asked.find("'handle_token' ('") + 17;
            std::string sender = dbus_message_get_sender(call) + 1;
            for (char& c : sender) if (c == '.') c = '_';
            const std::string path = "/org/freedesktop/portal/desktop/request/" + sender + "/" + asked.substr(at, asked.find('\'', at) - at);
            const char* handle = path.c_str();
            // The answer before the reply: the client must have subscribed already.
            DBusMessage* s = dbus_message_new_signal(handle, "org.freedesktop.portal.Request", "Response");
            DBusMessageIter dict, entry, value, uris;
            dbus_message_iter_init_append(s, &it);
            dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &code);
            dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &dict);
            if (code == 0) {
                const char* key = "uris";
                const std::string uri = "file://" + dir.string() + "/50%25%20%C3%A4+%20(1).dmg";
                const char* u = uri.c_str();
                dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
                dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
                dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "as", &value);
                dbus_message_iter_open_container(&value, DBUS_TYPE_ARRAY, "s", &uris);
                dbus_message_iter_append_basic(&uris, DBUS_TYPE_STRING, &u);
                dbus_message_iter_close_container(&value, &uris);
                dbus_message_iter_close_container(&entry, &value);
                dbus_message_iter_close_container(&dict, &entry);
            }
            dbus_message_iter_close_container(&it, &dict);
            dbus_connection_send(bus, s, nullptr);
            dbus_message_unref(s);
            dbus_message_append_args(r, DBUS_TYPE_OBJECT_PATH, &handle, DBUS_TYPE_INVALID);
        } else if (member == "ShowItems") {
            revealed = text_of(&it);
        } else if (member == "GetCapabilities") {
            const char *caps[] = {"body", "body-markup"}, **list = caps;
            dbus_message_append_args(r, DBUS_TYPE_ARRAY, DBUS_TYPE_STRING, &list, 2, DBUS_TYPE_INVALID);
        } else if (member == "Notify") {
            notified = text_of(&it);
            const dbus_uint32_t id = 1;
            dbus_message_append_args(r, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID);
        }
        return r;
    });

    CHECK(pick_file("Choose", {{"Mac apps", {"*.dmg"}}, {"All files", {"*"}}}) == file.string());
    CHECK(asked.find("'filters' ((('Mac apps' ((0 '*.dmg') (0 '*.DMG'))) ('All files' ((0 '*')))))") != std::string::npos);
    CHECK(asked.find("'directory'") == std::string::npos);
    CHECK(pick_folder("Folder") == file.string());
    CHECK(asked.find("'directory' (true)") != std::string::npos);
    { std::lock_guard<std::mutex> l(m); code = 1; }
    CHECK(pick_file("Cancelled").empty());

    CHECK(reveal_in_file_manager(file.string()));
    CHECK(revealed == "('file://" + dir.string() + "/50%25%20%C3%A4%2B%20%281%29.dmg') ''");
    CHECK(!reveal_in_file_manager((dir / "missing").string()));
    CHECK(notify("Title", "a < b & c"));
    CHECK(notified.find("'Title' 'a &lt; b &amp; c'") != std::string::npos);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

int main(int argc, char** argv) {
    if (argc < 2 || std::strcmp(argv[1], "--on-private-bus") != 0) {
        // A bus without service folders: the usual configuration would start the desktop's real portal
        // and notification programs on it. No display either: no dialog may open on the user's screen.
        const auto conf = std::filesystem::temp_directory_path() / ("wsm-tray-test-bus-" + std::to_string(process_id()) + ".conf");
        std::ofstream(conf) << "<busconfig><type>session</type><listen>unix:tmpdir=/tmp</listen><auth>EXTERNAL</auth>"
                               "<policy context=\"default\"><allow send_destination=\"*\" eavesdrop=\"true\"/>"
                               "<allow eavesdrop=\"true\"/><allow own=\"*\"/></policy></busconfig>\n";
        RunOptions o;
        o.spawn.argv = {"env", "-u", "DISPLAY", "-u", "WAYLAND_DISPLAY", "dbus-run-session", "--config-file=" + conf.string(), "--",
                        std::filesystem::read_symlink("/proc/self/exe").string(), "--on-private-bus"};
        o.timeout_ms = 60000;
        const auto r = run(o);
        std::error_code ec;
        std::filesystem::remove(conf, ec);
        std::printf("%s", r.output.c_str());
        if (!r.started || r.code == 127) { std::printf("skipped: no dbus-run-session\n"); return 77; }
        return r.code;
    }
    dbus_threads_init_default();
    test_tray();
    test_dialogs();
    if (!failures) std::printf("tray and dialog tests passed\n");
    return failures ? 1 : 0;
}
#else
int main() {
    std::printf("skipped: built without libdbus's headers\n");
    return 77;
}
#endif
