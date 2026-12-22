// org.kde.StatusNotifierItem with a com.canonical.dbusmenu menu, on libdbus alone. Panels ask for
// everything (icon, title, menu) over the bus and draw it themselves; WSM only answers.
//
// Also here, on the system bus: hearing of a shutdown before it happens (login1).
#include "wsm/platform/tray.hpp"

#include <dbus/dbus.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <set>
#include <thread>

namespace wsm::platform {
namespace detail {
DBusConnection* open_bus(bool system);   // dialogs.cpp
}

namespace {

constexpr const char* kWatcher = "org.kde.StatusNotifierWatcher";
constexpr const char* kWatcherPath = "/StatusNotifierWatcher";
constexpr const char* kItem = "org.kde.StatusNotifierItem";
constexpr const char* kItemPath = "/StatusNotifierItem";
constexpr const char* kMenuPath = "/MenuBar";
constexpr const char* kProperties = "org.freedesktop.DBus.Properties";

constexpr const char* kItemXml = R"xml(<!DOCTYPE node PUBLIC "-//freedesktop//DTD D-BUS Object Introspection 1.0//EN" "http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd">
<node><interface name="org.kde.StatusNotifierItem">
<property name="Category" type="s" access="read"/><property name="Id" type="s" access="read"/>
<property name="Title" type="s" access="read"/><property name="Status" type="s" access="read"/>
<property name="WindowId" type="i" access="read"/><property name="IconThemePath" type="s" access="read"/>
<property name="IconName" type="s" access="read"/><property name="IconPixmap" type="a(iiay)" access="read"/>
<property name="OverlayIconName" type="s" access="read"/><property name="OverlayIconPixmap" type="a(iiay)" access="read"/>
<property name="AttentionIconName" type="s" access="read"/><property name="AttentionIconPixmap" type="a(iiay)" access="read"/>
<property name="AttentionMovieName" type="s" access="read"/><property name="ToolTip" type="(sa(iiay)ss)" access="read"/>
<property name="ItemIsMenu" type="b" access="read"/><property name="Menu" type="o" access="read"/>
<method name="ContextMenu"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
<method name="Activate"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
<method name="SecondaryActivate"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
<method name="Scroll"><arg name="delta" type="i" direction="in"/><arg name="orientation" type="s" direction="in"/></method>
<signal name="NewTitle"/><signal name="NewIcon"/><signal name="NewAttentionIcon"/><signal name="NewOverlayIcon"/>
<signal name="NewToolTip"/><signal name="NewStatus"><arg name="status" type="s"/></signal>
</interface></node>)xml";

constexpr const char* kMenuXml = R"xml(<!DOCTYPE node PUBLIC "-//freedesktop//DTD D-BUS Object Introspection 1.0//EN" "http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd">
<node><interface name="com.canonical.dbusmenu">
<property name="Version" type="u" access="read"/><property name="TextDirection" type="s" access="read"/>
<property name="Status" type="s" access="read"/><property name="IconThemePath" type="as" access="read"/>
<method name="GetLayout"><arg name="parentId" type="i" direction="in"/><arg name="recursionDepth" type="i" direction="in"/><arg name="propertyNames" type="as" direction="in"/><arg name="revision" type="u" direction="out"/><arg name="layout" type="(ia{sv}av)" direction="out"/></method>
<method name="GetGroupProperties"><arg name="ids" type="ai" direction="in"/><arg name="propertyNames" type="as" direction="in"/><arg name="properties" type="a(ia{sv})" direction="out"/></method>
<method name="GetProperty"><arg name="id" type="i" direction="in"/><arg name="name" type="s" direction="in"/><arg name="value" type="v" direction="out"/></method>
<method name="Event"><arg name="id" type="i" direction="in"/><arg name="eventId" type="s" direction="in"/><arg name="data" type="v" direction="in"/><arg name="timestamp" type="u" direction="in"/></method>
<method name="EventGroup"><arg name="events" type="a(isvu)" direction="in"/><arg name="idErrors" type="ai" direction="out"/></method>
<method name="AboutToShow"><arg name="id" type="i" direction="in"/><arg name="needUpdate" type="b" direction="out"/></method>
<method name="AboutToShowGroup"><arg name="ids" type="ai" direction="in"/><arg name="updatesNeeded" type="ai" direction="out"/><arg name="idErrors" type="ai" direction="out"/></method>
<signal name="ItemsPropertiesUpdated"><arg name="updatedProps" type="a(ia{sv})"/><arg name="removedProps" type="a(ias)"/></signal>
<signal name="LayoutUpdated"><arg name="revision" type="u"/><arg name="parent" type="i"/></signal>
<signal name="ItemActivationRequested"><arg name="id" type="i"/><arg name="timestamp" type="u"/></signal>
</interface></node>)xml";

void put_string(DBusMessageIter* it, const std::string& s, int type = DBUS_TYPE_STRING) {
    const char* p = s.c_str();
    if (!dbus_validate_utf8(p, nullptr)) p = "?";   // libdbus ends the program on other bytes
    dbus_message_iter_append_basic(it, type, &p);
}
template <typename Fill>
void put_variant(DBusMessageIter* it, const char* signature, Fill fill) {
    DBusMessageIter value;
    dbus_message_iter_open_container(it, DBUS_TYPE_VARIANT, signature, &value);
    fill(&value);
    dbus_message_iter_close_container(it, &value);
}
void put_variant_string(DBusMessageIter* it, const std::string& s, const char* signature = "s") {
    put_variant(it, signature, [&](DBusMessageIter* v) { put_string(v, s, signature[0]); });
}
void put_variant_int(DBusMessageIter* it, char type, dbus_uint32_t value) {   // i, u or b
    const char signature[2] = {type, 0};
    put_variant(it, signature, [&](DBusMessageIter* v) { dbus_message_iter_append_basic(v, type, &value); });
}
void put_empty_array(DBusMessageIter* it, const char* element) {
    DBusMessageIter a;
    dbus_message_iter_open_container(it, DBUS_TYPE_ARRAY, element, &a);
    dbus_message_iter_close_container(it, &a);
}

std::string next_string(DBusMessageIter* it) {
    const char* s = "";
    if (dbus_message_iter_get_arg_type(it) == DBUS_TYPE_STRING) dbus_message_iter_get_basic(it, &s);
    dbus_message_iter_next(it);
    return s;
}
dbus_int32_t next_int(DBusMessageIter* it, dbus_int32_t otherwise = 0) {
    dbus_int32_t v = otherwise;
    if (dbus_message_iter_get_arg_type(it) == DBUS_TYPE_INT32) dbus_message_iter_get_basic(it, &v);
    dbus_message_iter_next(it);
    return v;
}
std::set<std::string> next_names(DBusMessageIter* it) {
    std::set<std::string> names;
    if (dbus_message_iter_get_arg_type(it) == DBUS_TYPE_ARRAY) {
        DBusMessageIter a;
        for (dbus_message_iter_recurse(it, &a); dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_STRING;) names.insert(next_string(&a));
    }
    dbus_message_iter_next(it);
    return names;
}
std::vector<dbus_int32_t> next_ids(DBusMessageIter* it) {
    std::vector<dbus_int32_t> ids;
    if (dbus_message_iter_get_arg_type(it) == DBUS_TYPE_ARRAY) {
        DBusMessageIter a;
        for (dbus_message_iter_recurse(it, &a); dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_INT32;) ids.push_back(next_int(&a));
    }
    dbus_message_iter_next(it);
    return ids;
}

// Waits for the connection or the wake-up; false when the connection is gone.
bool wait_for_messages(DBusConnection* c, int wake) {
    int fd = -1;
    if (!dbus_connection_get_is_connected(c) || !dbus_connection_get_unix_fd(c, &fd)) return false;
    pollfd p[2] = {{fd, POLLIN, 0}, {wake, POLLIN, 0}};
    while (::poll(p, 2, -1) < 0 && errno == EINTR) {}
    return dbus_connection_read_write(c, 0);
}

} // namespace

struct Tray::Impl {
    // Shared with the thread, which goes on for a moment when an action itself called stop().
    struct Core {
        std::string id, title, icon_name, icon_folder;
        std::vector<TrayMenuItem> menu;
        std::function<void()> on_activate;
        std::string bus_name;
        DBusConnection* bus = nullptr;
        int wake = -1;
        std::atomic<bool> stopping{false};

        ~Core() { if (wake >= 0) ::close(wake); }

        void close_bus() {
            if (!bus) return;
            dbus_connection_close(bus);
            dbus_connection_unref(bus);
            bus = nullptr;
        }
        bool open_bus() {
            bus = detail::open_bus(false);
            if (!bus) return false;
            static std::atomic<unsigned> count{1};
            bus_name = std::string(kItem) + "-" + std::to_string(::getpid()) + "-" + std::to_string(count++);
            if (dbus_bus_request_name(bus, bus_name.c_str(), DBUS_NAME_FLAG_DO_NOT_QUEUE, nullptr) != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER)
                bus_name = dbus_bus_get_unique_name(bus);
            // The panel may start later, or again: register each time the watcher's name gets an owner.
            dbus_bus_add_match(bus, (std::string("type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',"
                                                 "member='NameOwnerChanged',arg0='") + kWatcher + "'").c_str(), nullptr);
            register_item();
            return true;
        }
        void register_item() {
            DBusMessage* m = dbus_message_new_method_call(kWatcher, kWatcherPath, kWatcher, "RegisterStatusNotifierItem");
            const char* name = bus_name.c_str();
            dbus_message_append_args(m, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
            dbus_message_set_auto_start(m, FALSE);
            dbus_message_set_no_reply(m, TRUE);   // no watcher yet: the signal above tells when
            dbus_connection_send(bus, m, nullptr);
            dbus_message_unref(m);
        }

        void put_item_property(DBusMessageIter* it, const std::string& name) {
            if (name == "Category") put_variant_string(it, "ApplicationStatus");
            else if (name == "Id") put_variant_string(it, id);
            else if (name == "Title") put_variant_string(it, title);
            else if (name == "Status") put_variant_string(it, "Active");
            else if (name == "IconName") put_variant_string(it, icon_name);
            else if (name == "IconThemePath") put_variant_string(it, icon_folder);
            else if (name == "Menu") put_variant_string(it, kMenuPath, "o");
            else if (name == "WindowId") put_variant_int(it, 'i', 0);
            else if (name == "ItemIsMenu") put_variant_int(it, 'b', 0);
            else if (name == "ToolTip")
                put_variant(it, "(sa(iiay)ss)", [&](DBusMessageIter* v) {
                    DBusMessageIter tip;
                    dbus_message_iter_open_container(v, DBUS_TYPE_STRUCT, nullptr, &tip);
                    put_string(&tip, "");
                    put_empty_array(&tip, "(iiay)");
                    put_string(&tip, title);
                    put_string(&tip, "");
                    dbus_message_iter_close_container(v, &tip);
                });
            else if (name.size() > 6 && name.compare(name.size() - 6, 6, "Pixmap") == 0)
                put_variant(it, "a(iiay)", [](DBusMessageIter* v) { put_empty_array(v, "(iiay)"); });
            else put_variant_string(it, "");
        }
        static const std::vector<std::string>& item_properties() {
            static const std::vector<std::string> names = {
                "Category", "Id", "Title", "Status", "WindowId", "IconThemePath", "IconName", "IconPixmap", "OverlayIconName",
                "OverlayIconPixmap", "AttentionIconName", "AttentionIconPixmap", "AttentionMovieName", "ToolTip", "ItemIsMenu", "Menu"};
            return names;
        }
        void put_menu_property(DBusMessageIter* it, const std::string& name) {
            if (name == "Version") put_variant_int(it, 'u', 3);
            else if (name == "TextDirection") put_variant_string(it, "ltr");
            else if (name == "Status") put_variant_string(it, "normal");
            else put_variant(it, "as", [](DBusMessageIter* v) { put_empty_array(v, "s"); });   // IconThemePath
        }
        static const std::vector<std::string>& menu_properties() {
            static const std::vector<std::string> names = {"Version", "TextDirection", "Status", "IconThemePath"};
            return names;
        }

        // Entries are numbered from 1; 0 is the menu itself.
        bool has_entry(dbus_int32_t entry) const { return entry >= 0 && static_cast<size_t>(entry) <= menu.size(); }
        std::vector<std::string> entry_properties(dbus_int32_t entry) const {
            if (entry == 0) return {"children-display"};
            if (menu[static_cast<size_t>(entry) - 1].label.empty()) return {"type"};
            return {"label", "enabled", "visible"};
        }
        void put_entry_property(DBusMessageIter* it, dbus_int32_t entry, const std::string& name) const {
            if (name == "children-display") put_variant_string(it, "submenu");
            else if (name == "type") put_variant_string(it, entry && menu[static_cast<size_t>(entry) - 1].label.empty() ? "separator" : "standard");
            else if (name == "label") {
                std::string text;   // a single "_" marks an access key
                if (entry) for (char c : menu[static_cast<size_t>(entry) - 1].label) text += c == '_' ? "__" : std::string(1, c);
                put_variant_string(it, text);
            } else put_variant_int(it, 'b', 1);
        }
        void put_entry_properties(DBusMessageIter* it, dbus_int32_t entry, const std::set<std::string>& wanted) const {
            DBusMessageIter dict, one;
            dbus_message_iter_open_container(it, DBUS_TYPE_ARRAY, "{sv}", &dict);
            for (const auto& name : entry_properties(entry)) {
                if (!wanted.empty() && !wanted.count(name)) continue;
                dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, nullptr, &one);
                put_string(&one, name);
                put_entry_property(&one, entry, name);
                dbus_message_iter_close_container(&dict, &one);
            }
            dbus_message_iter_close_container(it, &dict);
        }
        void put_layout(DBusMessageIter* it, dbus_int32_t entry, dbus_int32_t depth, const std::set<std::string>& wanted) const {
            DBusMessageIter node, children;
            dbus_message_iter_open_container(it, DBUS_TYPE_STRUCT, nullptr, &node);
            dbus_message_iter_append_basic(&node, DBUS_TYPE_INT32, &entry);
            put_entry_properties(&node, entry, wanted);
            dbus_message_iter_open_container(&node, DBUS_TYPE_ARRAY, "v", &children);
            if (entry == 0 && depth != 0)
                for (size_t i = 0; i < menu.size(); ++i)
                    put_variant(&children, "(ia{sv}av)", [&](DBusMessageIter* v) { put_layout(v, static_cast<dbus_int32_t>(i + 1), 0, wanted); });
            dbus_message_iter_close_container(&node, &children);
            dbus_message_iter_close_container(it, &node);
        }

        void send(DBusMessage* reply) {
            if (!reply) return;
            dbus_connection_send(bus, reply, nullptr);
            dbus_message_unref(reply);
        }
        void run(const std::function<void()>& action) {
            dbus_connection_flush(bus);   // the panel has its answer before the action takes its time
            if (action && !stopping) action();
        }
        void click(dbus_int32_t entry, const std::string& event) {
            if (event == "clicked" && entry > 0 && has_entry(entry)) run(menu[static_cast<size_t>(entry) - 1].action);
        }

        void handle(DBusMessage* m) {
            if (dbus_message_is_signal(m, DBUS_INTERFACE_DBUS, "NameOwnerChanged")) {
                const char *name = "", *was = "", *now = "";
                if (dbus_message_get_args(m, nullptr, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &was, DBUS_TYPE_STRING, &now, DBUS_TYPE_INVALID) &&
                    !std::strcmp(name, kWatcher) && *now) register_item();
                return;
            }
            if (dbus_message_get_type(m) != DBUS_MESSAGE_TYPE_METHOD_CALL) return;
            const bool menu_object = dbus_message_has_path(m, kMenuPath);
            if (!menu_object && !dbus_message_has_path(m, kItemPath)) return fail(m, DBUS_ERROR_UNKNOWN_OBJECT);
            const std::string interface = dbus_message_get_interface(m) ? dbus_message_get_interface(m) : "";
            const std::string member = dbus_message_get_member(m) ? dbus_message_get_member(m) : "";
            DBusMessageIter in, out, sub;
            const bool has_args = dbus_message_iter_init(m, &in);

            if (interface == DBUS_INTERFACE_PEER && member == "Ping") return send(dbus_message_new_method_return(m));
            if (interface == DBUS_INTERFACE_INTROSPECTABLE) {
                DBusMessage* r = dbus_message_new_method_return(m);
                dbus_message_iter_init_append(r, &out);
                put_string(&out, menu_object ? kMenuXml : kItemXml);
                return send(r);
            }
            const auto& names = menu_object ? menu_properties() : item_properties();
            auto put_property = [&](DBusMessageIter* it, const std::string& name) {
                if (menu_object) put_menu_property(it, name); else put_item_property(it, name);
            };
            if (interface == kProperties) {
                if (!has_args) return fail(m, DBUS_ERROR_INVALID_ARGS);
                next_string(&in);   // the interface asked about: each object has one
                if (member == "GetAll") {
                    DBusMessage* r = dbus_message_new_method_return(m);
                    dbus_message_iter_init_append(r, &out);
                    dbus_message_iter_open_container(&out, DBUS_TYPE_ARRAY, "{sv}", &sub);
                    for (const auto& name : names) {
                        DBusMessageIter entry;
                        dbus_message_iter_open_container(&sub, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
                        put_string(&entry, name);
                        put_property(&entry, name);
                        dbus_message_iter_close_container(&sub, &entry);
                    }
                    dbus_message_iter_close_container(&out, &sub);
                    return send(r);
                }
                if (member != "Get") return fail(m, DBUS_ERROR_PROPERTY_READ_ONLY);
                const std::string name = next_string(&in);
                for (const auto& known : names) {
                    if (known != name) continue;
                    DBusMessage* r = dbus_message_new_method_return(m);
                    dbus_message_iter_init_append(r, &out);
                    put_property(&out, name);
                    return send(r);
                }
                return fail(m, DBUS_ERROR_UNKNOWN_PROPERTY);
            }

            if (!menu_object) {
                if (member != "Activate" && member != "SecondaryActivate" && member != "ContextMenu" && member != "Scroll")
                    return fail(m, DBUS_ERROR_UNKNOWN_METHOD);
                answer_empty(m);
                if (member == "Activate") run(on_activate);
                return;
            }

            if (member == "Event") {
                const dbus_int32_t entry = has_args ? next_int(&in, -1) : -1;
                const std::string event = has_args ? next_string(&in) : "";
                answer_empty(m);
                return click(entry, event);
            }
            DBusMessage* r = dbus_message_new_method_return(m);
            dbus_message_iter_init_append(r, &out);
            std::vector<std::pair<dbus_int32_t, std::string>> events;
            bool known = has_args;
            if (member == "GetLayout" && has_args) {
                const dbus_int32_t entry = next_int(&in), depth = next_int(&in, -1);
                const auto wanted = next_names(&in);
                known = has_entry(entry);
                if (known) {
                    const dbus_uint32_t revision = 1;
                    dbus_message_iter_append_basic(&out, DBUS_TYPE_UINT32, &revision);
                    put_layout(&out, entry, depth, wanted);
                }
            } else if (member == "GetGroupProperties" && has_args) {
                auto ids = next_ids(&in);
                const auto wanted = next_names(&in);
                if (ids.empty()) for (size_t i = 0; i <= menu.size(); ++i) ids.push_back(static_cast<dbus_int32_t>(i));
                dbus_message_iter_open_container(&out, DBUS_TYPE_ARRAY, "(ia{sv})", &sub);
                for (const dbus_int32_t entry : ids) {
                    if (!has_entry(entry)) continue;
                    DBusMessageIter one;
                    dbus_message_iter_open_container(&sub, DBUS_TYPE_STRUCT, nullptr, &one);
                    dbus_message_iter_append_basic(&one, DBUS_TYPE_INT32, &entry);
                    put_entry_properties(&one, entry, wanted);
                    dbus_message_iter_close_container(&sub, &one);
                }
                dbus_message_iter_close_container(&out, &sub);
            } else if (member == "GetProperty" && has_args) {
                const dbus_int32_t entry = next_int(&in, -1);
                const std::string name = next_string(&in);
                known = has_entry(entry);
                if (known) put_entry_property(&out, entry, name);
            } else if (member == "AboutToShow") {
                const dbus_bool_t update = FALSE;   // the menu never changes
                dbus_message_iter_append_basic(&out, DBUS_TYPE_BOOLEAN, &update);
            } else if (member == "AboutToShowGroup") {
                put_empty_array(&out, "i");
                put_empty_array(&out, "i");
            } else if (member == "EventGroup" && has_args) {
                DBusMessageIter list, one;
                if (dbus_message_iter_get_arg_type(&in) == DBUS_TYPE_ARRAY)
                    for (dbus_message_iter_recurse(&in, &list); dbus_message_iter_get_arg_type(&list) == DBUS_TYPE_STRUCT; dbus_message_iter_next(&list)) {
                        dbus_message_iter_recurse(&list, &one);
                        const dbus_int32_t entry = next_int(&one, -1);
                        events.emplace_back(entry, next_string(&one));
                    }
                put_empty_array(&out, "i");
            } else {
                dbus_message_unref(r);
                return fail(m, DBUS_ERROR_UNKNOWN_METHOD);
            }
            if (!known) {
                dbus_message_unref(r);
                return fail(m, DBUS_ERROR_INVALID_ARGS);
            }
            send(r);
            for (const auto& [entry, event] : events) click(entry, event);
        }
        void answer_empty(DBusMessage* m) {
            if (!dbus_message_get_no_reply(m)) send(dbus_message_new_method_return(m));
        }
        void fail(DBusMessage* m, const char* error) {
            if (!dbus_message_get_no_reply(m)) send(dbus_message_new_error(m, error, "not known here"));
        }

        void loop() {
            while (!stopping) {
                if (!bus) {
                    // The session bus went away (its daemon restarted): look for it every few seconds.
                    pollfd p{wake, POLLIN, 0};
                    if (::poll(&p, 1, 5000) == 0) open_bus();
                    continue;
                }
                while (DBusMessage* m = stopping ? nullptr : dbus_connection_pop_message(bus)) {
                    handle(m);
                    dbus_message_unref(m);
                }
                if (stopping) break;
                dbus_connection_flush(bus);
                if (dbus_connection_get_dispatch_status(bus) == DBUS_DISPATCH_DATA_REMAINS) continue;
                if (!wait_for_messages(bus, wake)) close_bus();
            }
            close_bus();   // the watcher sees the name go and drops the icon
        }
    };
    std::shared_ptr<Core> core;
    std::thread thread;
};

Tray::Tray() : impl_(std::make_unique<Impl>()) {}
Tray::~Tray() { stop(); }

bool Tray::start(const std::string& id, const std::string& title, const std::string& icon,
                 std::vector<TrayMenuItem> menu, std::function<void()> on_activate) {
    stop();
    auto core = std::make_shared<Impl::Core>();
    core->id = id;
    core->title = title;
    core->icon_name = icon;
    // A file goes out as its folder and its name without the ending, as the specification has it.
    if (const std::filesystem::path file(icon); file.is_absolute()) {
        core->icon_folder = file.parent_path().string();
        core->icon_name = file.stem().string();
    }
    core->menu = std::move(menu);
    core->on_activate = std::move(on_activate);
    core->wake = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (core->wake < 0 || !core->open_bus()) return false;
    impl_->core = core;
    impl_->thread = std::thread([core] { core->loop(); });
    return true;
}

void Tray::stop() {
    if (!impl_->core) return;
    impl_->core->stopping = true;
    const uint64_t one = 1;
    [[maybe_unused]] const auto n = ::write(impl_->core->wake, &one, sizeof(one));
    if (impl_->thread.get_id() == std::this_thread::get_id()) impl_->thread.detach();   // called by an action
    else if (impl_->thread.joinable()) impl_->thread.join();
    impl_->core.reset();
}

namespace detail {

// Calls `closing` when the PC is about to shut down or restart, on a thread of its own, and holds
// the shutdown back until it returns (login1 allows 5 seconds unless told otherwise; the PC then goes
// on, and WSM with it). wsmd uses it to shut macOS down. False when login1 isn't there.
bool on_shutdown(std::function<void()> closing) {
    DBusConnection* bus = open_bus(true);
    if (!bus) return false;
    constexpr const char *kLogin = "org.freedesktop.login1", *kLoginPath = "/org/freedesktop/login1", *kManager = "org.freedesktop.login1.Manager";
    auto inhibit = [bus] {
        DBusMessage* m = dbus_message_new_method_call(kLogin, kLoginPath, kManager, "Inhibit");
        const char *what = "shutdown", *who = "WSM", *why = "Closing your Mac apps safely", *mode = "delay";
        dbus_message_append_args(m, DBUS_TYPE_STRING, &what, DBUS_TYPE_STRING, &who, DBUS_TYPE_STRING, &why, DBUS_TYPE_STRING, &mode, DBUS_TYPE_INVALID);
        DBusError e;
        dbus_error_init(&e);
        DBusMessage* reply = dbus_connection_send_with_reply_and_block(bus, m, 5000, &e);
        dbus_message_unref(m);
        if (dbus_error_is_set(&e)) dbus_error_free(&e);
        int fd = -1;
        if (reply) {
            if (!dbus_message_get_args(reply, nullptr, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID)) fd = -1;
            dbus_message_unref(reply);
        }
        return fd;
    };
    dbus_bus_add_match(bus, "type='signal',sender='org.freedesktop.login1',interface='org.freedesktop.login1.Manager',member='PrepareForShutdown'", nullptr);
    const int lock = inhibit();
    if (lock < 0) {
        dbus_connection_close(bus);
        dbus_connection_unref(bus);
        return false;
    }
    std::thread([bus, lock, inhibit, closing = std::move(closing)]() mutable {
        int held = lock;
        do {
            while (DBusMessage* m = dbus_connection_pop_message(bus)) {
                dbus_bool_t start = FALSE;
                if (dbus_message_is_signal(m, kManager, "PrepareForShutdown") &&
                    dbus_message_get_args(m, nullptr, DBUS_TYPE_BOOLEAN, &start, DBUS_TYPE_INVALID)) {
                    if (start) closing();
                    if (start && held >= 0) { ::close(held); held = -1; }
                    if (!start && held < 0) held = inhibit();   // called off
                }
                dbus_message_unref(m);
            }
        } while (dbus_connection_read_write(bus, -1));
        if (held >= 0) ::close(held);
        dbus_connection_close(bus);
        dbus_connection_unref(bus);
    }).detach();
    return true;
}

} // namespace detail
} // namespace wsm::platform
