#pragma once
// AppInstaller — "drop a Mac app on WSM and it's installed".
//
// Takes any .dmg, .pkg/.mpkg, .zip, .tar(.gz) or .app on Windows and:
//   1. wakes the macOS runtime (boot, or resume when paused),
//   2. copies the file into it over SSH,
//   3. installs it *inside* macOS (wsm-install.sh: hdiutil/ditto/installer), which keeps code
//      signatures, symlinks and extended attributes intact,
//   4. fetches each installed app's icon as Finder renders it and converts it to .ico,
//   5. records the app, puts it on the Start menu and Desktop, and opens it.
// One job runs at a time; status() reports its stage for the UI and the Explorer handler.
#include "wsm/app_registry.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/window_streamer.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wsm::runtime {

struct InstallStatus {
    uint64_t job = 0;
    bool running = false;
    bool done = false;
    bool ok = false;
    bool opens = true;               // the app is opened afterwards (false: added quietly)
    int percent = 0;
    std::string stage;               // user-facing, e.g. "Installing CotEditor"
    std::string error;               // user-facing on failure
    std::string file;                // what is being installed
    std::vector<std::string> app_ids, app_names;
};

class AppInstaller {
public:
    AppInstaller(std::string wsm_root, RuntimeHost& runtime, WindowStreamer& streamer,
                 AppRegistry& registry, std::mutex& registry_mu);
    ~AppInstaller();

    // Starts installing `path`. Returns the job id, or 0 when another install is running.
    uint64_t start(const std::string& path, bool open_after = true);
    // Adds an app that ships with macOS (e.g. "/Applications/Safari.app") to the library:
    // nothing is copied, only its icon, Start menu entry and Desktop shortcut are made.
    uint64_t start_builtin(const std::string& guest_app_path, bool open_after = true);
    InstallStatus status() const;
    bool busy() const { return busy_.load(); }
    std::string status_json() const;

private:
    // `intel` = the second try, with the Intel build of an app that came for Apple silicon only.
    void run(uint64_t job, std::string path, bool open_after, bool builtin, bool intel = false);
    void set(int percent, const std::string& stage);
    void fail(const std::string& error);

    std::string root_;
    RuntimeHost& runtime_;
    WindowStreamer& streamer_;
    AppRegistry& registry_;
    std::mutex& registry_mu_;

    mutable std::mutex mu_;
    InstallStatus st_;
    std::atomic<bool> busy_{false};
    std::atomic<uint64_t> next_job_{1};
    std::thread worker_;
};

// Writes a Windows .ico holding one 256x256 PNG (the format Explorer uses for large icons).
bool png_to_ico(const std::string& png_path, const std::string& ico_path);
// Some of Apple's apps ship an empty placeholder AppIcon.icns (Books: 256 px, every pixel
// transparent, 1.8 KB as PNG) and keep their real icon in the asset catalog (#252). A real
// 256 px icon is 10 KB or more: a smaller one is taken for a placeholder.
inline constexpr size_t kPlaceholderIconBytes = 4096;

} // namespace wsm::runtime
