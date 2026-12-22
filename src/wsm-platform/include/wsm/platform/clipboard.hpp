#pragma once
// The desktop's clipboard: Wayland's ext/wlr data-control where the compositor has it (it works
// without a focused window), else X11's CLIPBOARD selection.
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace wsm::platform {

// MIME type -> bytes. Text is "text/plain;charset=utf-8", files "text/uri-list".
using ClipboardData = std::map<std::string, std::string>;

class Clipboard {
public:
    Clipboard();
    ~Clipboard();
    Clipboard(const Clipboard&) = delete;
    Clipboard& operator=(const Clipboard&) = delete;
    // on_change gets each selection another program makes (never WSM's own), on this object's thread.
    bool start(std::function<void(const ClipboardData&)> on_change, std::string* error = nullptr);
    void stop();
    bool set(ClipboardData data);
    ClipboardData get() const;
    std::string backend() const;   // "wayland", "x11" or ""
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::platform
