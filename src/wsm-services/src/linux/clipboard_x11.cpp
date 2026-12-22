// The X11 clipboard (the CLIPBOARD selection), on an X server or through XWayland. XCB rather than
// Xlib: a lost connection is an error to handle, where Xlib ends the program.
#include "clipboard_backend.hpp"

#include <algorithm>
#include <cstdlib>
#include <list>

#include <xcb/xcb.h>
#include <xcb/xfixes.h>

namespace wsm::platform::clip {
namespace {

template <class T> struct Free { void operator()(T* p) const { std::free(p); } };
template <class T> using Reply = std::unique_ptr<T, Free<T>>;
template <class T> Reply<T> own(T* p) { return Reply<T>(p); }

class X11Clipboard final : public Backend {
public:
    X11Clipboard(Events& events, xcb_connection_t* c) : events_(events), c_(c) {}
    ~X11Clipboard() override { xcb_disconnect(c_); }

    bool init(int screen_number, std::string* error) {
        auto it = xcb_setup_roots_iterator(xcb_get_setup(c_));
        for (; screen_number > 0 && it.rem > 1; --screen_number) xcb_screen_next(&it);
        const auto* ext = xcb_get_extension_data(c_, &xcb_xfixes_id);
        if (!it.data || !ext || !ext->present) { if (error) *error = "The X server has no XFixes extension."; return false; }
        xfixes_event_ = ext->first_event;
        own(xcb_xfixes_query_version_reply(c_, xcb_xfixes_query_version(c_, 1, 0), nullptr));
        parent_ = it.data->root;
        win_ = new_window();
        clipboard_ = atom("CLIPBOARD");
        targets_ = atom("TARGETS");
        timestamp_ = atom("TIMESTAMP");
        multiple_ = atom("MULTIPLE");
        incr_ = atom("INCR");
        clock_ = atom("WSM_CLOCK");
        utf8_ = atom("UTF8_STRING");
        text_ = atom("TEXT");
        marker_ = atom(events_.marker());
        for (int i = 0; i < 8; ++i) props_[i] = atom("WSM_CLIPBOARD_" + std::to_string(i));
        // Well under the largest request; anything bigger goes in pieces (INCR).
        chunk_ = std::min<size_t>(256u << 10, static_cast<size_t>(xcb_get_maximum_request_length(c_)) * 4 - 256);
        xcb_xfixes_select_selection_input(c_, win_, clipboard_,
                                          XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER |
                                          XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY |
                                          XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE);
        const auto now = own(xcb_get_selection_owner_reply(c_, xcb_get_selection_owner(c_, clipboard_), nullptr));
        if (now && now->owner != XCB_NONE) begin_read(XCB_CURRENT_TIME, true);
        return xcb_connection_has_error(c_) == 0;
    }

    const char* name() const override { return "x11"; }

    void set(const ClipboardData& data) override {
        cancel_read();
        next_ = offer_table(data);
        clear_ = data.empty();
        // ICCCM wants the server's own time of the copy, which any property change reports.
        xcb_change_property(c_, XCB_PROP_MODE_APPEND, win_, clock_, XCB_ATOM_INTEGER, 32, 0, nullptr);
        claiming_ = true;
    }

    bool prepare(std::vector<pollfd>& fds, Clock::time_point& until) override {
        // Replies read events off the socket too: poll only when none is left in XCB's queue.
        if (!drain()) return false;
        expire();
        // Handling an event can queue requests: flush until a drain finds nothing left to handle,
        // or the other program waits for one that is still in the buffer.
        for (bool more = true; more;) {
            xcb_flush(c_);
            more = false;
            while (auto e = own(xcb_poll_for_event(c_))) { handle(*e); more = true; }
        }
        if (reading_) until = std::min({until, idle_, read_until_});
        for (const auto& t : transfers_) until = std::min(until, t.idle);
        fds.push_back({xcb_get_file_descriptor(c_), POLLIN, 0});
        return xcb_connection_has_error(c_) == 0;
    }

    bool dispatch(const std::vector<pollfd>&) override { return drain(); }

private:
    struct Format { xcb_atom_t type; Bytes data; };
    struct Transfer {   // one INCR send, a piece each time the other program took the last one
        xcb_window_t window;
        xcb_atom_t property, type;
        Bytes data;
        size_t at;
        Clock::time_point idle;
    };

    bool drain() {
        while (auto e = own(xcb_poll_for_event(c_))) handle(*e);
        return xcb_connection_has_error(c_) == 0;
    }

    void handle(const xcb_generic_event_t& e) {
        const uint8_t type = e.response_type & 0x7f;   // 0: an error, such as a requestor that closed
        if (type == xfixes_event_ + XCB_XFIXES_SELECTION_NOTIFY) {
            const auto& ev = reinterpret_cast<const xcb_xfixes_selection_notify_event_t&>(e);
            if (ev.selection != clipboard_) return;
            cancel_read();
            if (ev.subtype != XCB_XFIXES_SELECTION_EVENT_SET_SELECTION_OWNER || ev.owner == XCB_NONE) events_.foreign({}, false);
            else if (ev.owner == win_) events_.own();   // the event names the owner: no guessing whose change it is
            else begin_read(ev.selection_timestamp, false);
        } else if (type == XCB_SELECTION_NOTIFY) {
            on_converted(reinterpret_cast<const xcb_selection_notify_event_t&>(e));
        } else if (type == XCB_PROPERTY_NOTIFY) {
            const auto& ev = reinterpret_cast<const xcb_property_notify_event_t&>(e);
            if (ev.window == win_ && ev.atom == clock_) {
                if (claiming_) claim(ev.time);
            } else if (ev.window == win_ || ev.window == in_) {
                if (ev.window == in_ && reading_ && in_pieces_ && ev.atom == prop_ && ev.state == XCB_PROPERTY_NEW_VALUE) take_property(true);
            } else if (ev.state == XCB_PROPERTY_DELETE) {
                send_piece(ev.window, ev.atom);
            }
        } else if (type == XCB_SELECTION_REQUEST) {
            on_request(reinterpret_cast<const xcb_selection_request_event_t&>(e));
        }
    }

    // ---- another program's selection: TARGETS, a password manager's hint, then one format at a time

    // Each selection is read into a window of its own. One that is given up halfway takes the
    // sender's remaining pieces with it, which would else land in the next read's property.
    xcb_window_t new_window() {
        const xcb_window_t w = xcb_generate_id(c_);
        const uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
        xcb_create_window(c_, XCB_COPY_FROM_PARENT, w, parent_, -10, -10, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                          XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &mask);
        return w;
    }

    void begin_read(xcb_timestamp_t time, bool initial) {
        cancel_read();
        in_ = new_window();
        reading_ = true;
        read_initial_ = initial;
        read_time_ = time;
        read_until_ = Clock::now() + kTotal;
        total_ = 0;
        events_.reading();
        convert({"", "TARGETS"}, targets_);
    }

    void convert(const Wanted& w, xcb_atom_t target) {
        now_ = w;
        in_pieces_ = false;
        data_.clear();
        idle_ = Clock::now() + kIdle;
        // Another property each time: a late answer to an earlier question isn't taken for this one.
        prop_ = props_[++turn_ % 8];
        target_ = target;
        xcb_convert_selection(c_, in_, clipboard_, target, prop_, read_time_);
    }

    void on_converted(const xcb_selection_notify_event_t& ev) {
        if (!reading_ || in_pieces_ || ev.requestor != in_ || ev.selection != clipboard_ || ev.target != target_) return;
        if (ev.property == XCB_NONE) { converted(false); return; }
        if (ev.property == prop_) take_property(false);
    }

    void take_property(bool piece) {
        const auto r = own(xcb_get_property_reply(c_, xcb_get_property(c_, 1, in_, prop_, XCB_GET_PROPERTY_TYPE_ANY, 0,
                                                  static_cast<uint32_t>(kMaxBytes / 4)), nullptr));
        if (!r || r->type == XCB_NONE) { if (!piece) converted(false); return; }
        if (!piece && r->type == incr_) {   // too big for one property; deleting it asks for the first piece
            in_pieces_ = true;
            idle_ = Clock::now() + kIdle;
            return;
        }
        const size_t n = static_cast<size_t>(xcb_get_property_value_length(r.get()));
        if (r->bytes_after || total_ + n > kMaxBytes) {
            converted(false);
            return;
        }
        total_ += n;
        data_.append(static_cast<const char*>(xcb_get_property_value(r.get())), n);
        idle_ = Clock::now() + kIdle;
        if (!piece || n == 0) converted(true);
    }

    void converted(bool ok) {
        if (now_.key.empty()) {
            std::vector<std::string> names = ok ? atom_names(data_) : std::vector<std::string>();
            if (names.empty()) names = {"UTF8_STRING"};   // a very old program without TARGETS
            if (std::find(names.begin(), names.end(), events_.marker()) != names.end()) {
                cancel_read();
                events_.own();
                return;
            }
            todo_ = choose_formats(names);
            std::reverse(todo_.begin(), todo_.end());
            if (!todo_.empty() && std::find(names.begin(), names.end(), kSecretHint) != names.end())
                todo_.push_back({kSecretHint, kSecretHint});   // first, so a secret is never asked for
        } else if (now_.key == kSecretHint) {
            if (!ok || data_.rfind("secret", 0) == 0) todo_.clear();   // no answer counts as a secret
        } else if (ok) {
            result_[now_.key] = clean(now_, std::move(data_));
        }
        if (!todo_.empty()) {
            const Wanted w = std::move(todo_.back());
            todo_.pop_back();
            convert(w, atom(w.offered));
            return;
        }
        ClipboardData data = std::move(result_);
        const bool initial = read_initial_;
        cancel_read();
        events_.foreign(std::move(data), initial);
    }

    void cancel_read() {
        reading_ = in_pieces_ = false;
        if (in_ != XCB_NONE) xcb_destroy_window(c_, in_);
        in_ = XCB_NONE;
        todo_.clear();
        result_.clear();
        data_.clear();
    }

    std::vector<std::string> atom_names(const std::string& atoms) {
        std::vector<xcb_get_atom_name_cookie_t> asked;
        for (size_t i = 0; i + 4 <= atoms.size() && asked.size() < 256; i += 4) {
            xcb_atom_t a;
            std::copy_n(atoms.data() + i, 4, reinterpret_cast<char*>(&a));
            asked.push_back(xcb_get_atom_name(c_, a));
        }
        std::vector<std::string> names;
        for (const auto& cookie : asked) {
            xcb_generic_error_t* bad = nullptr;
            const auto r = own(xcb_get_atom_name_reply(c_, cookie, &bad));
            std::free(bad);
            if (r) names.emplace_back(xcb_get_atom_name_name(r.get()), static_cast<size_t>(xcb_get_atom_name_name_length(r.get())));
        }
        return names;
    }

    // ---- WSM's own selection

    void claim(xcb_timestamp_t time) {
        claiming_ = false;
        if (clear_) {
            xcb_set_selection_owner(c_, XCB_NONE, clipboard_, time);
            formats_.clear();
            return;
        }
        formats_.clear();
        for (const auto& [name, bytes] : next_) {
            const xcb_atom_t a = atom(name);
            // TEXT lets WSM choose the encoding; STRING is Latin-1 by definition.
            if (a == text_) formats_[a] = {utf8_, bytes};
            else if (a == XCB_ATOM_STRING) formats_[a] = {a, std::make_shared<const std::string>(to_latin1(*bytes))};
            else formats_[a] = {a, bytes};
        }
        formats_[marker_] = {marker_, std::make_shared<const std::string>("wsm")};
        next_.clear();
        owned_since_ = time;
        xcb_set_selection_owner(c_, win_, clipboard_, time);
    }

    void on_request(const xcb_selection_request_event_t& ev) {
        const xcb_atom_t property = ev.property == XCB_NONE ? ev.target : ev.property;   // obsolete clients
        bool ok = ev.selection == clipboard_ && ev.owner == win_;
        if (ok && ev.target == multiple_) {
            auto r = own(xcb_get_property_reply(c_, xcb_get_property(c_, 0, ev.requestor, property, XCB_GET_PROPERTY_TYPE_ANY, 0, 1024), nullptr));
            ok = r && r->format == 32;
            if (ok) {
                auto* pairs = static_cast<xcb_atom_t*>(xcb_get_property_value(r.get()));
                const uint32_t n = r->value_len / 2 * 2;
                for (uint32_t i = 0; i < n; i += 2)
                    if (pairs[i] == multiple_ || !answer(ev.requestor, pairs[i], pairs[i + 1])) pairs[i + 1] = XCB_NONE;
                xcb_change_property(c_, XCB_PROP_MODE_REPLACE, ev.requestor, property, r->type, 32, n, pairs);
            }
        } else if (ok) {
            ok = answer(ev.requestor, ev.target, property);
        }
        xcb_selection_notify_event_t note{};
        note.response_type = XCB_SELECTION_NOTIFY;
        note.time = ev.time;
        note.requestor = ev.requestor;
        note.selection = ev.selection;
        note.target = ev.target;
        note.property = ok ? property : static_cast<xcb_atom_t>(XCB_NONE);
        xcb_send_event(c_, 0, ev.requestor, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&note));
    }

    bool answer(xcb_window_t to, xcb_atom_t target, xcb_atom_t property) {
        if (property == XCB_NONE) return false;
        if (target == targets_) {
            std::vector<xcb_atom_t> all = {targets_, timestamp_, multiple_};
            for (const auto& [a, f] : formats_) all.push_back(a);
            xcb_change_property(c_, XCB_PROP_MODE_REPLACE, to, property, XCB_ATOM_ATOM, 32, static_cast<uint32_t>(all.size()), all.data());
            return true;
        }
        if (target == timestamp_) {
            xcb_change_property(c_, XCB_PROP_MODE_REPLACE, to, property, XCB_ATOM_INTEGER, 32, 1, &owned_since_);
            return true;
        }
        const auto it = formats_.find(target);
        if (it == formats_.end()) return false;
        const Format& f = it->second;
        if (f.data->size() <= chunk_) {
            xcb_change_property(c_, XCB_PROP_MODE_REPLACE, to, property, f.type, 8, static_cast<uint32_t>(f.data->size()), f.data->data());
            return true;
        }
        if (transfers_.size() >= 64) return false;
        // Too big for one request: the requestor deletes the property each time it wants the next piece.
        const uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
        xcb_change_window_attributes(c_, to, XCB_CW_EVENT_MASK, &mask);
        const uint32_t size = static_cast<uint32_t>(f.data->size());
        xcb_change_property(c_, XCB_PROP_MODE_REPLACE, to, property, incr_, 32, 1, &size);
        transfers_.remove_if([&](const Transfer& t) { return t.window == to && t.property == property; });
        transfers_.push_back({to, property, f.type, f.data, 0, Clock::now() + kSendIdle});
        return true;
    }

    void send_piece(xcb_window_t window, xcb_atom_t property) {
        for (auto it = transfers_.begin(); it != transfers_.end(); ++it) {
            if (it->window != window || it->property != property) continue;
            const size_t n = std::min(chunk_, it->data->size() - it->at);
            xcb_change_property(c_, XCB_PROP_MODE_REPLACE, window, property, it->type, 8, static_cast<uint32_t>(n), it->data->data() + it->at);
            it->at += n;
            it->idle = Clock::now() + kSendIdle;
            if (n == 0) end_transfer(it);   // the empty piece says it's complete
            return;
        }
    }

    std::list<Transfer>::iterator end_transfer(std::list<Transfer>::iterator it) {
        const xcb_window_t window = it->window;
        it = transfers_.erase(it);
        const bool more = std::any_of(transfers_.begin(), transfers_.end(), [&](const Transfer& t) { return t.window == window; });
        const uint32_t none = XCB_EVENT_MASK_NO_EVENT;
        if (!more) xcb_change_window_attributes(c_, window, XCB_CW_EVENT_MASK, &none);
        return it;
    }

    void expire() {
        const auto now = Clock::now();
        for (auto it = transfers_.begin(); it != transfers_.end();) it = now >= it->idle ? end_transfer(it) : std::next(it);
        // A dead or silent owner: this format is given up; past the total time, all that are left.
        while (reading_ && (now >= idle_ || now >= read_until_)) {
            if (now >= read_until_) todo_.clear();
            converted(false);
        }
    }

    xcb_atom_t atom(const std::string& name) {
        const auto it = atoms_.find(name);
        if (it != atoms_.end()) return it->second;
        const auto r = own(xcb_intern_atom_reply(c_, xcb_intern_atom(c_, 0, static_cast<uint16_t>(name.size()), name.data()), nullptr));
        const xcb_atom_t a = r ? r->atom : static_cast<xcb_atom_t>(XCB_NONE);
        if (r && atoms_.size() < 1024) atoms_[name] = a;
        return a;
    }

    Events& events_;
    xcb_connection_t* c_;
    xcb_window_t parent_ = XCB_NONE;
    xcb_window_t win_ = XCB_NONE;   // WSM's own selection's
    xcb_window_t in_ = XCB_NONE;    // the one another program's data is read into
    uint8_t xfixes_event_ = 0;
    size_t chunk_ = 0;
    std::map<std::string, xcb_atom_t> atoms_;
    xcb_atom_t clipboard_ = 0, targets_ = 0, timestamp_ = 0, multiple_ = 0, incr_ = 0, clock_ = 0, utf8_ = 0, text_ = 0, marker_ = 0;
    xcb_atom_t props_[8] = {};

    std::map<std::string, Bytes> next_;   // set(), waiting for the server's time
    bool claiming_ = false, clear_ = false;
    std::map<xcb_atom_t, Format> formats_;
    xcb_timestamp_t owned_since_ = 0;
    std::list<Transfer> transfers_;

    bool reading_ = false, read_initial_ = false, in_pieces_ = false;
    xcb_timestamp_t read_time_ = 0;
    Wanted now_;
    std::vector<Wanted> todo_;   // the next one last
    ClipboardData result_;
    std::string data_;
    size_t total_ = 0;
    unsigned turn_ = 0;
    xcb_atom_t prop_ = 0, target_ = 0;
    Clock::time_point idle_{}, read_until_{};
};

} // namespace

std::unique_ptr<Backend> make_x11(Events& events, std::string* error) {
    int screen = 0;
    xcb_connection_t* c = xcb_connect(nullptr, &screen);
    if (xcb_connection_has_error(c)) {
        xcb_disconnect(c);
        if (error) *error = "No X11 display.";
        return nullptr;
    }
    auto b = std::make_unique<X11Clipboard>(events, c);
    return b->init(screen, error) ? std::move(b) : nullptr;
}

} // namespace wsm::platform::clip
