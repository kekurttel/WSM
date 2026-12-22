#pragma once
// Updates for WSM itself.
//
// Once a day (and when Settings asks) the newest release of github.com/mxhm11cr/WSM is read.
// Installing an update:
//   - WSM installed with winget: `winget upgrade --id mxhm11cr.WSM` (winget verifies the
//     installer against its manifest);
//   - otherwise the release's WSM-Setup-<version>.exe is downloaded, its size and (when GitHub
//     publishes one) SHA-256 digest are checked, and it runs silently as an upgrade of this
//     installation (/VERYSILENT /UPGRADE=1).
// Either way the installer replaces WSM's program files only; the macOS runtime, apps and
// settings stay. The runtime has to be stopped first (the installer refuses otherwise), and
// WSM Manager is opened again afterwards.
//
// On Linux nothing downloaded is ever run. A distribution's package is updated by its package
// manager: WSM only says which version is out and where. An AppImage can be replaced by the
// release's own (*-x86_64.AppImage), checked against its published SHA-256; the new one is used
// the next time WSM starts.
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

namespace wsm::runtime {

// -1, 0 or 1 like strcmp, for dotted versions such as "0.2.4" or "v0.10.1" (non-digits ignored).
int compare_versions(const std::string& a, const std::string& b);

// One file of a release, from GitHub's JSON; every field empty when it has no such file.
struct ReleaseAsset {
    std::string url;
    uint64_t size = 0;
    std::string sha256;   // lowercase hex, empty when GitHub has none
};
ReleaseAsset find_release_asset(const std::string& release_json, const std::string& prefix, const std::string& suffix);

#ifndef _WIN32
// The AppImage file this program runs from, or "". $APPIMAGE alone doesn't say so: every program
// started from another AppImage (a terminal, say) inherits that one's.
std::filesystem::path running_appimage();
// Puts `fresh`, in the same folder, in the place of `target` in one step, after its size (0 = not
// known) and SHA-256 were found right. `fresh` is gone afterwards either way.
bool replace_appimage(const std::filesystem::path& target, const std::filesystem::path& fresh, uint64_t size,
                      const std::string& sha256, std::string& error);
#endif

struct UpdateState {
    std::string current;
    std::string latest;          // newest release version, without a leading "v"
    std::string installer_url;   // its WSM-Setup-*.exe (Linux: its AppImage)
    uint64_t installer_size = 0;
    std::string installer_sha256;  // lowercase hex, empty when GitHub has none
    bool available = false;
    bool checking = false;
    bool installing = false;
    bool automatic = false;      // install by itself when an update is found and macOS is stopped
    bool winget = false;         // this installation is managed by winget
    // Linux only:
    std::string page;            // the release's web page
    bool self_update = false;    // install() can do it (an AppImage); else error says what to do
    bool restart_needed = false; // installed, and used from WSM's next start
    std::string error;
    int64_t checked_at = 0;      // seconds since 1970, 0 = never
};

class Updater {
public:
    explicit Updater(std::string wsm_root);
    ~Updater();

    UpdateState state() const;
    std::string state_json() const;
    void check_async();                       // no-op while a check runs
    void set_automatic(bool on);
    // Starts the update in a process of its own (it outlives wsmd, which the installer closes).
    // The runtime must already be stopped.
    bool install(std::string& error);
    // Called periodically by wsmd: checks once a day; with automatic updates on, installs when
    // `runtime_stopped`.
    void tick(bool runtime_stopped);

#ifdef _WIN32
private:
#endif
    // What a check does with the answer (public on Linux for the tests, which use no network).
    void finish_check(bool got, const std::string& release_json, const std::string& error);

private:
    void check_now();
    bool detect_winget() const;

    std::string root_;
    mutable std::mutex mu_;
    UpdateState st_;
    std::string replaced_by_;    // the version an AppImage was replaced with; under mu_
    std::thread worker_;
    std::atomic<bool> busy_{false};
};

} // namespace wsm::runtime
