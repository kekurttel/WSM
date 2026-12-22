#pragma once
// The notification-area icon: org.kde.StatusNotifierItem with a com.canonical.dbusmenu menu, both
// spoken directly over the session bus.
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace wsm::platform {

struct TrayMenuItem {
    std::string label;             // "" = a separator
    std::function<void()> action;
};

class Tray {
public:
    Tray();
    ~Tray();
    Tray(const Tray&) = delete;
    Tray& operator=(const Tray&) = delete;
    // icon: a theme icon name or a PNG's full path. Actions run on the tray's own thread. False
    // when there is no session bus; an icon whose watcher starts later appears then.
    bool start(const std::string& id, const std::string& title, const std::string& icon,
               std::vector<TrayMenuItem> menu, std::function<void()> on_activate);
    void stop();   // safe from an action
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::platform
