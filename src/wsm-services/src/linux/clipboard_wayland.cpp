// The Wayland clipboard through data-control, which needs no window of WSM's to have the focus.
// ext-data-control-v1 and the older wlr-data-control-unstable-v1 (Hyprland, KDE, sway, wlroots)
// are the same protocol under two names, so the code is written once over a small traits class.
#include "clipboard_backend.hpp"

#include "ext-data-control-v1-client.h"
#include "wlr-data-control-unstable-v1-client.h"

#include <cerrno>
#include <cstring>
#include <list>

#include <fcntl.h>
#include <unistd.h>

namespace wsm::platform::clip {
namespace {

#define WSM_DATA_CONTROL(Traits, prefix)                                                                   \
    struct Traits {                                                                                        \
        using Manager = prefix##_manager_v1;                                                               \
        using Device = prefix##_device_v1;                                                                 \
        using Source = prefix##_source_v1;                                                                 \
        using Offer = prefix##_offer_v1;                                                                   \
        using DeviceListener = prefix##_device_v1_listener;                                                \
        using SourceListener = prefix##_source_v1_listener;                                                \
        using OfferListener = prefix##_offer_v1_listener;                                                  \
        static const wl_interface* interface() { return &prefix##_manager_v1_interface; }                  \
        static Device* device(Manager* m, wl_seat* s) { return prefix##_manager_v1_get_data_device(m, s); } \
        static Source* source(Manager* m) { return prefix##_manager_v1_create_data_source(m); }            \
        static void listen(Device* d, const DeviceListener* l, void* p) { prefix##_device_v1_add_listener(d, l, p); } \
        static void listen(Source* s, const SourceListener* l, void* p) { prefix##_source_v1_add_listener(s, l, p); } \
        static void listen(Offer* o, const OfferListener* l, void* p) { prefix##_offer_v1_add_listener(o, l, p); } \
        static void offer(Source* s, const char* mime) { prefix##_source_v1_offer(s, mime); }              \
        static void receive(Offer* o, const char* mime, int fd) { prefix##_offer_v1_receive(o, mime, fd); } \
        static void select(Device* d, Source* s) { prefix##_device_v1_set_selection(d, s); }               \
        static void destroy(Manager* m) { prefix##_manager_v1_destroy(m); }                                \
        static void destroy(Device* d) { prefix##_device_v1_destroy(d); }                                  \
        static void destroy(Source* s) { prefix##_source_v1_destroy(s); }                                  \
        static void destroy(Offer* o) { prefix##_offer_v1_destroy(o); }                                    \
    };
WSM_DATA_CONTROL(Ext, ext_data_control)
WSM_DATA_CONTROL(Wlr, zwlr_data_control)
#undef WSM_DATA_CONTROL

struct Globals {
    uint32_t seat = 0, ext = 0, wlr = 0;   // registry names
};

const wl_registry_listener kRegistry = {
    [](void* data, wl_registry*, uint32_t name, const char* interface, uint32_t) {
        if (!data) return;
        auto& g = *static_cast<Globals*>(data);
        if (!std::strcmp(interface, wl_seat_interface.name) && !g.seat) g.seat = name;
        else if (!std::strcmp(interface, ext_data_control_manager_v1_interface.name)) g.ext = name;
        else if (!std::strcmp(interface, zwlr_data_control_manager_v1_interface.name)) g.wlr = name;
    },
    [](void*, wl_registry*, uint32_t) {}};

template <class P>
class WaylandClipboard final : public Backend {
public:
    using Offer = typename P::Offer;
    using Source = typename P::Source;

    WaylandClipboard(Events& events, wl_display* display, wl_registry* registry)
        : events_(events), display_(display), registry_(registry) {}

    ~WaylandClipboard() override {
        cancel_read();
        for (auto& w : writers_) ::close(w.fd);
        for (auto& [offer, mimes] : offers_) P::destroy(offer);
        for (auto& s : sources_) P::destroy(s.source);
        if (device_) P::destroy(device_);
        if (manager_) P::destroy(manager_);
        if (seat_) wl_seat_destroy(seat_);
        wl_registry_destroy(registry_);
        wl_display_flush(display_);
        wl_display_disconnect(display_);
    }

    bool init(uint32_t manager_name, uint32_t seat_name) {
        // Version 1: the wlr protocol's version 2 only adds the primary selection, which WSM doesn't use.
        manager_ = static_cast<typename P::Manager*>(wl_registry_bind(registry_, manager_name, P::interface(), 1));
        seat_ = static_cast<wl_seat*>(wl_registry_bind(registry_, seat_name, &wl_seat_interface, 1));
        device_ = P::device(manager_, seat_);
        P::listen(device_, &kDevice, this);
        // The compositor answers with the selection as it is now.
        initial_ = true;
        const bool ok = wl_display_roundtrip(display_) >= 0;
        initial_ = false;
        return ok && device_;
    }

    const char* name() const override { return "wayland"; }

    void set(const ClipboardData& data) override {
        cancel_read();
        if (data.empty()) { P::select(device_, nullptr); return; }
        SourceState& s = sources_.emplace_back();
        s.owner = this;
        s.table = offer_table(data);
        s.table.emplace(events_.marker(), std::make_shared<const std::string>("wsm"));
        s.source = P::source(manager_);
        P::listen(s.source, &kSource, &s);
        for (const auto& [mime, bytes] : s.table) P::offer(s.source, mime.c_str());
        P::select(device_, s.source);   // the previous source hears `cancelled`
    }

    bool prepare(std::vector<pollfd>& fds, Clock::time_point& until) override {
        while (wl_display_prepare_read(display_) != 0)
            if (wl_display_dispatch_pending(display_) < 0) return false;
        short want = POLLIN;
        if (wl_display_flush(display_) < 0) {
            if (errno != EAGAIN) { wl_display_cancel_read(display_); return false; }
            want |= POLLOUT;
        }
        first_ = fds.size();
        fds.push_back({wl_display_get_fd(display_), want, 0});
        for (const auto& r : readers_) { fds.push_back({r.fd, POLLIN, 0}); until = std::min({until, r.idle, read_until_}); }
        for (const auto& w : writers_) { fds.push_back({w.fd, POLLOUT, 0}); until = std::min(until, w.idle); }
        return true;
    }

    bool dispatch(const std::vector<pollfd>& fds) override {
        bool alive = true;
        if (fds[first_].revents) alive = wl_display_read_events(display_) >= 0;
        else wl_display_cancel_read(display_);
        // The pipes before the events: those change the two lists that `fds` follows.
        size_t i = first_ + 1;
        const auto now = Clock::now();
        const bool was_reading = !readers_.empty();
        for (auto it = readers_.begin(); it != readers_.end(); ++i)
            it = pump_read(*it, fds[i].revents != 0, now) ? std::next(it) : readers_.erase(it);
        for (auto it = writers_.begin(); it != writers_.end(); ++i)
            it = pump_write(*it, fds[i].revents != 0, now) ? std::next(it) : writers_.erase(it);
        if (was_reading && readers_.empty()) read_step();
        return alive && wl_display_dispatch_pending(display_) >= 0 && !finished_;
    }

private:
    struct SourceState {
        WaylandClipboard* owner = nullptr;
        Source* source = nullptr;
        std::map<std::string, Bytes> table;
    };
    struct Reader {
        int fd;
        Wanted what;
        std::string data;
        Clock::time_point idle;
    };
    struct Writer {
        int fd;
        Bytes data;
        size_t at;
        Clock::time_point idle;
    };

    static WaylandClipboard& self(void* p) { return *static_cast<WaylandClipboard*>(p); }

    // ---- another program's selection

    void selection(Offer* offer) {
        cancel_read();
        if (!offer) { events_.foreign({}, initial_); return; }
        const std::vector<std::string> mimes = std::move(offers_[offer]);
        offers_.erase(offer);
        reading_ = offer;
        for (const auto& m : mimes)
            if (m == events_.marker()) { cancel_read(); events_.own(); return; }
        wanted_ = choose_formats(mimes);
        if (wanted_.empty()) { cancel_read(); events_.foreign({}, initial_); return; }
        read_initial_ = initial_;
        read_until_ = Clock::now() + kTotal;
        total_ = 0;
        result_.clear();
        events_.reading();
        // A password manager's hint is read alone first, so a secret is never asked for.
        hint_step_ = false;
        for (const auto& m : mimes)
            if (m == kSecretHint) { hint_step_ = true; receive({kSecretHint, m}); break; }
        if (readers_.empty()) { hint_step_ = false; read_step(); }
    }

    // All pipes of a step are done: the hint, then the formats, then the report.
    void read_step() {
        if (!reading_) return;
        if (hint_step_) {
            hint_step_ = false;
            const auto it = result_.find(kSecretHint);
            // No answer counts as a secret.
            if (it == result_.end() || it->second.rfind("secret", 0) == 0) wanted_.clear();
            result_.clear();
        }
        if (!wanted_.empty()) {
            for (const auto& w : wanted_) receive(w);
            wanted_.clear();
            if (!readers_.empty()) return;
        }
        ClipboardData data = std::move(result_);
        const bool initial = read_initial_;
        cancel_read();
        events_.foreign(std::move(data), initial);
    }

    void receive(const Wanted& w) {
        int p[2];
        if (::pipe2(p, O_CLOEXEC) != 0) return;
        ::fcntl(p[0], F_SETFL, O_NONBLOCK);   // WSM's end only; the other program gets an ordinary pipe
        P::receive(reading_, w.offered.c_str(), p[1]);
        wl_display_flush(display_);
        ::close(p[1]);
        readers_.push_back({p[0], w, {}, Clock::now() + kIdle});
    }

    bool pump_read(Reader& r, bool ready, Clock::time_point now) {
        bool ok = true;
        while (ready) {
            char buf[65536];
            const ssize_t n = ::read(r.fd, buf, sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) break;
            if (n > 0 && total_ + static_cast<size_t>(n) <= kMaxBytes) {
                r.data.append(buf, static_cast<size_t>(n));
                total_ += static_cast<size_t>(n);
                r.idle = now + kIdle;
                if (n < static_cast<ssize_t>(sizeof(buf))) break;   // let the others have a turn
                continue;
            }
            if (n == 0) result_[r.what.key] = clean(r.what, std::move(r.data));
            ok = false;   // complete, too large or failed
            break;
        }
        if (ok && now < r.idle && now < read_until_) return true;
        ::close(r.fd);
        return false;
    }

    void cancel_read() {
        for (auto& r : readers_) ::close(r.fd);
        readers_.clear();
        wanted_.clear();
        result_.clear();
        hint_step_ = false;
        if (reading_) P::destroy(reading_);
        reading_ = nullptr;
    }

    // ---- WSM's own selection

    void send(const Bytes& data, int fd) {
        // A reader that takes its time waits in the poll loop with everything else.
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
        if (writers_.size() >= 64) { ::close(fd); return; }
        writers_.push_back({fd, data, 0, Clock::now() + kSendIdle});
    }

    bool pump_write(Writer& w, bool ready, Clock::time_point now) {
        bool ok = true;
        if (ready && w.at < w.data->size()) {
            const ssize_t n = ::write(w.fd, w.data->data() + w.at, w.data->size() - w.at);
            if (n > 0) { w.at += static_cast<size_t>(n); w.idle = now + kSendIdle; }
            else if (n < 0 && errno != EAGAIN && errno != EINTR) ok = false;   // the reader left
        }
        if (ok && w.at < w.data->size() && now < w.idle) return true;
        ::close(w.fd);
        return false;
    }

    // ---- listeners

    static constexpr typename P::OfferListener kOffer = {[](void* p, Offer* o, const char* mime) {
        auto& mimes = self(p).offers_[o];
        if (mimes.size() < 256) mimes.emplace_back(mime);
    }};
    static constexpr typename P::DeviceListener kDevice = {
        [](void* p, typename P::Device*, Offer* o) {
            self(p).offers_[o];
            P::listen(o, &kOffer, p);
        },
        [](void* p, typename P::Device*, Offer* o) { self(p).selection(o); },
        [](void* p, typename P::Device*) { self(p).finished_ = true; },   // the seat is gone: connect again
        [](void* p, typename P::Device*, Offer* o) {                      // the primary selection
            if (o) { self(p).offers_.erase(o); P::destroy(o); }
        }};
    static constexpr typename P::SourceListener kSource = {
        [](void* p, Source*, const char* mime, int fd) {
            auto& s = *static_cast<SourceState*>(p);
            const auto it = s.table.find(mime);
            if (it == s.table.end()) ::close(fd);
            else s.owner->send(it->second, fd);
        },
        [](void* p, Source* source) {
            auto& s = *static_cast<SourceState*>(p);
            P::destroy(source);
            s.owner->sources_.remove_if([&](const SourceState& x) { return x.source == source; });
        }};

    Events& events_;
    wl_display* display_;
    wl_registry* registry_;
    typename P::Manager* manager_ = nullptr;
    wl_seat* seat_ = nullptr;
    typename P::Device* device_ = nullptr;
    std::map<Offer*, std::vector<std::string>> offers_;
    std::list<SourceState> sources_;
    size_t first_ = 0;
    bool finished_ = false;
    bool initial_ = false;

    Offer* reading_ = nullptr;
    std::list<Reader> readers_;
    std::vector<Wanted> wanted_;
    ClipboardData result_;
    size_t total_ = 0;
    bool hint_step_ = false, read_initial_ = false;
    Clock::time_point read_until_{};
    std::list<Writer> writers_;
};

template <class P>
std::unique_ptr<Backend> begin(Events& events, wl_display* d, wl_registry* r, uint32_t manager, uint32_t seat, std::string* error) {
    auto b = std::make_unique<WaylandClipboard<P>>(events, d, r);
    if (b->init(manager, seat)) return b;
    if (error) *error = "The Wayland compositor closed the clipboard connection.";
    return nullptr;
}

} // namespace

std::unique_ptr<Backend> make_wayland(Events& events, const std::string& only, std::string* error) {
    wl_display* d = wl_display_connect(nullptr);
    if (!d) { if (error) *error = "No Wayland compositor."; return nullptr; }
    wl_registry* r = wl_display_get_registry(d);
    Globals g;
    wl_registry_add_listener(r, &kRegistry, &g);
    const bool ok = wl_display_roundtrip(d) >= 0;
    if (only == "ext") g.wlr = 0;
    if (only == "wlr") g.ext = 0;
    if (!ok || !g.seat || (!g.ext && !g.wlr)) {
        if (error) *error = "The Wayland compositor offers no data-control clipboard.";
        wl_registry_destroy(r);
        wl_display_disconnect(d);
        return nullptr;
    }
    wl_registry_set_user_data(r, nullptr);   // `g` ends here; later globals don't matter
    return g.ext ? begin<Ext>(events, d, r, g.ext, g.seat, error) : begin<Wlr>(events, d, r, g.wlr, g.seat, error);
}

} // namespace wsm::platform::clip
