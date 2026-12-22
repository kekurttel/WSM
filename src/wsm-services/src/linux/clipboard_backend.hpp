#pragma once
// What the Wayland and X11 clipboards share: the formats WSM reads and offers, and the calls
// between a backend and the thread in clipboard.cpp that runs it.
#include "wsm/platform/clipboard.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <poll.h>

namespace wsm::platform::clip {

using Bytes = std::shared_ptr<const std::string>;
using Clock = std::chrono::steady_clock;

// Another program may offer a whole disk image or never answer: one selection is read up to this
// size, and given up when nothing arrives for kIdle or it isn't complete after kTotal.
inline constexpr size_t kMaxBytes = 64u << 20;
inline constexpr auto kIdle = std::chrono::seconds(5);
inline constexpr auto kTotal = std::chrono::seconds(20);
// A program that stopped taking the data it asked WSM for.
inline constexpr auto kSendIdle = std::chrono::seconds(30);

inline constexpr const char* kText = "text/plain;charset=utf-8";
inline constexpr const char* kSecretHint = "x-kde-passwordManagerHint";   // "secret": a password manager's copy

// One format to read: `key` in ClipboardData, `offered` as the other program names it.
struct Wanted { std::string key, offered; };
std::vector<Wanted> choose_formats(const std::vector<std::string>& offered);

// Every name WSM's own data is offered under, and its bytes.
std::map<std::string, Bytes> offer_table(const ClipboardData& data);

// Text as UTF-8 without a trailing NUL, whatever the other program sent.
std::string clean(const Wanted& w, std::string bytes);
std::string to_latin1(const std::string& utf8);

// The backend's reports, all on the clipboard's thread.
class Events {
public:
    virtual ~Events() = default;
    virtual void reading() = 0;                                    // another program's selection is being read
    virtual void foreign(ClipboardData data, bool initial) = 0;    // read; empty: cleared, secret or unusable
    virtual void own() = 0;                                        // the selection is WSM's
    // A format only WSM offers. A selection that carries it holds WSM's data, also when a clipboard
    // manager took it over.
    virtual const std::string& marker() const = 0;
};

class Backend {
public:
    virtual ~Backend() = default;
    virtual const char* name() const = 0;
    virtual void set(const ClipboardData& data) = 0;   // empty: clears the selection
    // Handles what is queued already, then adds what to wait for. `until` is moved to the next deadline.
    virtual bool prepare(std::vector<pollfd>& fds, Clock::time_point& until) = 0;
    // The same `fds` after poll(). False (here and above): the connection is gone.
    virtual bool dispatch(const std::vector<pollfd>& fds) = 0;
};

// Null when that kind of clipboard isn't there. `only` limits Wayland to one protocol ("ext", "wlr").
std::unique_ptr<Backend> make_wayland(Events& events, const std::string& only, std::string* error);
std::unique_ptr<Backend> make_x11(Events& events, std::string* error);

} // namespace wsm::platform::clip
