#include "clipboard_backend.hpp"

#include "wsm/platform/system.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <mutex>
#include <optional>
#include <random>
#include <thread>

#include <strings.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace wsm::platform {

namespace clip {
namespace {

// UTF-8 names first: STRING is Latin-1 by the X11 rules, and TEXT may be anything.
constexpr const char* kTextNames[] = {kText, "UTF8_STRING", "text/plain", "TEXT", "STRING"};

bool valid_utf8(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const int more = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : -1;
        if (more < 0 || i + static_cast<size_t>(more) >= s.size() + (more == 0 ? 1 : 0)) return false;
        for (int k = 1; k <= more; ++k)
            if ((static_cast<unsigned char>(s[i + static_cast<size_t>(k)]) & 0xC0) != 0x80) return false;
        i += static_cast<size_t>(more) + 1;
    }
    return true;
}

} // namespace

std::vector<Wanted> choose_formats(const std::vector<std::string>& offered) {
    auto find = [&](const char* name) -> const std::string* {
        for (const auto& o : offered) if (strcasecmp(o.c_str(), name) == 0) return &o;
        return nullptr;
    };
    std::vector<Wanted> out;
    for (const char* name : kTextNames)
        if (const auto* o = find(name)) { out.push_back({kText, *o}); break; }
    for (const auto& [key, other] : {std::pair{"text/html", ""}, {"text/rtf", "application/rtf"}, {"image/png", ""},
                                     {"text/uri-list", ""}, {"x-special/gnome-copied-files", ""}}) {
        const auto* o = find(key);
        if (!o && *other) o = find(other);
        if (o) out.push_back({key, *o});
    }
    return out;
}

std::map<std::string, Bytes> offer_table(const ClipboardData& data) {
    std::map<std::string, Bytes> t;
    for (const auto& [key, value] : data) {
        const auto bytes = std::make_shared<const std::string>(value);
        t[key] = bytes;
        if (key == kText)
            for (const char* name : kTextNames) t.emplace(name, bytes);
        if (key == "text/rtf") t.emplace("application/rtf", bytes);
    }
    // GNOME's and Xfce's file managers paste files only from their own format.
    const auto uris = data.find("text/uri-list");
    if (uris != data.end() && !data.count("x-special/gnome-copied-files")) {
        std::string s = "copy";
        std::string line;
        for (char c : uris->second + "\n") {
            if (c == '\r') continue;
            if (c != '\n') { line += c; continue; }
            if (!line.empty() && line[0] != '#') s += "\n" + line;
            line.clear();
        }
        t["x-special/gnome-copied-files"] = std::make_shared<const std::string>(std::move(s));
    }
    return t;
}

std::string clean(const Wanted& w, std::string bytes) {
    if (w.key != kText) return bytes;
    while (!bytes.empty() && bytes.back() == '\0') bytes.pop_back();
    if (valid_utf8(bytes)) return bytes;
    std::string out;   // an old program's Latin-1
    for (unsigned char c : bytes) {
        if (c < 0x80) out += static_cast<char>(c);
        else { out += static_cast<char>(0xC0 | (c >> 6)); out += static_cast<char>(0x80 | (c & 0x3F)); }
    }
    return out;
}

std::string to_latin1(const std::string& utf8) {
    std::string out;
    for (size_t i = 0; i < utf8.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        if (c < 0x80) out += static_cast<char>(c);
        else if ((c & 0xC0) == 0x80) continue;
        else if ((c == 0xC2 || c == 0xC3) && i + 1 < utf8.size())
            out += static_cast<char>(((c & 3) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3F));
        else out += '?';
    }
    return out;
}

} // namespace clip

struct Clipboard::Impl final : clip::Events {
    std::function<void(const ClipboardData&)> on_change;
    std::thread thread;
    std::atomic<bool> stopping{false};
    int wake = -1;
    std::string mark;

    mutable std::mutex mu;
    mutable std::condition_variable read_done;
    ClipboardData current;                  // what the desktop's clipboard holds
    ClipboardData ours;                     // the last data WSM put there
    std::optional<ClipboardData> pending;   // set(), not yet with the desktop
    bool busy = false;                      // another program's selection is being read
    std::string backend_name;               // "" while there is no connection
    std::thread::id loop_id;

    const std::string& marker() const override { return mark; }
    void reading() override {
        std::lock_guard<std::mutex> lk(mu);
        busy = true;
    }
    void finish(ClipboardData data) {
        std::lock_guard<std::mutex> lk(mu);
        current = std::move(data);
        busy = false;
        read_done.notify_all();
    }
    void own() override {
        std::unique_lock<std::mutex> lk(mu);
        ClipboardData d = ours;
        lk.unlock();
        finish(std::move(d));
    }
    void foreign(ClipboardData data, bool initial) override {
        finish(data);
        // What was there before WSM looked isn't a change (Windows doesn't report it either).
        if (!initial && !data.empty() && on_change && !stopping.load()) on_change(data);
    }

    std::unique_ptr<clip::Backend> connect(std::string* error) {
        // Data-control first: it sees every copy without a focused window. GNOME has none, and
        // there XWayland's CLIPBOARD is used. That is only as good as the compositor's own copying
        // between the two clipboards: some pass one side's data on only while a window of the
        // other side has the focus, so a copy can arrive late or not at all.
        // WSM_CLIPBOARD=ext, wlr or x11 forces one (diagnostics).
        const std::string only = env("WSM_CLIPBOARD");
        std::string wayland_error, x11_error;
        std::unique_ptr<clip::Backend> b;
        if (only != "x11") b = clip::make_wayland(*this, only, &wayland_error);
        if (!b && (only.empty() || only == "x11")) b = clip::make_x11(*this, &x11_error);
        if (!b && error) *error = wayland_error + (wayland_error.empty() || x11_error.empty() ? "" : "; ") + x11_error;
        return b;
    }

    // Returns when the connection is lost or stop() was called.
    void serve(clip::Backend& b) {
        std::vector<pollfd> fds;
        while (!stopping.load()) {
            std::optional<ClipboardData> next;
            {
                std::lock_guard<std::mutex> lk(mu);
                next.swap(pending);
                if (next) {
                    ours = current = *next;
                    busy = false;
                    read_done.notify_all();
                }
            }
            if (next) b.set(*next);
            fds.assign(1, pollfd{wake, POLLIN, 0});
            const auto forever = clip::Clock::time_point::max();
            auto until = forever;
            if (!b.prepare(fds, until)) return;
            int timeout = -1;
            if (until != forever)
                timeout = static_cast<int>(std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
                    until - clip::Clock::now()).count() + 1));
            if (::poll(fds.data(), fds.size(), timeout) < 0)
                for (auto& p : fds) p.revents = 0;
            if (fds[0].revents) { uint64_t n; (void)!::read(wake, &n, sizeof(n)); }
            if (!b.dispatch(fds)) return;
        }
    }

    void set_backend(const char* name) {
        std::lock_guard<std::mutex> lk(mu);
        backend_name = name;
        if (*name) return;
        busy = false;
        read_done.notify_all();
    }

    void run(std::unique_ptr<clip::Backend> b) {
        // A pipe whose reader went away must end that transfer, not the program.
        sigset_t pipe;
        sigemptyset(&pipe);
        sigaddset(&pipe, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &pipe, nullptr);
        {
            std::lock_guard<std::mutex> lk(mu);
            loop_id = std::this_thread::get_id();
        }
        for (;;) {
            if (b) {
                set_backend(b->name());
                serve(*b);
                set_backend("");
                b.reset();
            }
            if (stopping.load()) return;
            // The compositor or XWayland restarted: try again until it's back.
            pollfd p{wake, POLLIN, 0};
            if (::poll(&p, 1, 2000) > 0) { uint64_t n; (void)!::read(wake, &n, sizeof(n)); }
            if (stopping.load()) return;
            b = connect(nullptr);
        }
    }

    void poke() const {
        const uint64_t one = 1;
        if (wake >= 0) (void)!::write(wake, &one, sizeof(one));
    }
};

Clipboard::Clipboard() : impl_(std::make_unique<Impl>()) {}
Clipboard::~Clipboard() { stop(); }

bool Clipboard::start(std::function<void(const ClipboardData&)> on_change, std::string* error) {
    if (impl_->thread.joinable()) return true;
    impl_->on_change = std::move(on_change);
    impl_->stopping.store(false);
    std::random_device rd;
    impl_->mark = "application/x-wsm-clipboard-" + std::to_string(process_id()) + "-" + std::to_string(rd()) + std::to_string(rd());
    impl_->wake = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    auto b = impl_->wake >= 0 ? impl_->connect(error) : nullptr;
    if (!b) {
        if (impl_->wake >= 0) ::close(impl_->wake);
        impl_->wake = -1;
        return false;
    }
    impl_->set_backend(b->name());
    impl_->thread = std::thread([this, b = std::move(b)]() mutable { impl_->run(std::move(b)); });
    return true;
}

void Clipboard::stop() {
    if (!impl_->thread.joinable()) return;
    impl_->stopping.store(true);
    impl_->poke();
    impl_->thread.join();
    ::close(impl_->wake);
    impl_->wake = -1;
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->current.clear();
    impl_->ours.clear();
    impl_->pending.reset();
}

bool Clipboard::set(ClipboardData data) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->backend_name.empty()) return false;
    impl_->pending = std::move(data);
    impl_->poke();
    return true;
}

ClipboardData Clipboard::get() const {
    std::unique_lock<std::mutex> lk(impl_->mu);
    if (impl_->pending) return *impl_->pending;
    // A selection that another program is still sending; on_change itself must not wait for it.
    if (std::this_thread::get_id() != impl_->loop_id)
        impl_->read_done.wait_for(lk, clip::kIdle, [&] { return !impl_->busy; });
    return impl_->pending ? *impl_->pending : impl_->current;
}

std::string Clipboard::backend() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->backend_name;
}

} // namespace wsm::platform
