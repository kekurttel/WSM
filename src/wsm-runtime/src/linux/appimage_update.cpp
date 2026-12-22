// Updater::install on a Linux host: replaces the AppImage WSM runs from, or says how WSM is updated.
#include "wsm/updater.hpp"

#include "wsm/platform/dirs.hpp"
#include "wsm/platform/http.hpp"
#include "wsm/platform/system.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>

#include <unistd.h>

namespace wsm::runtime {
namespace fs = std::filesystem;

namespace {
bool is_appimage(const fs::path& file) {
    char head[11] = {};
    std::ifstream in(file, std::ios::binary);
    return in.read(head, sizeof(head)) && !std::memcmp(head, "\x7f" "ELF", 4) && !std::memcmp(head + 8, "AI\x02", 3);
}
} // namespace

fs::path running_appimage() {
    const fs::path image = platform::env("APPIMAGE"), mount = platform::env("APPDIR");
    if (!image.is_absolute() || !mount.is_absolute()) return {};
    std::error_code ec;
    const fs::path exe = platform::executable_path();
    const fs::path dir = fs::weakly_canonical(mount, ec);
    if (ec || dir == dir.root_path() || std::mismatch(dir.begin(), dir.end(), exe.begin(), exe.end()).first != dir.end()) return {};
    const fs::path file = fs::canonical(image, ec);
    return !ec && fs::is_regular_file(file, ec) && is_appimage(file) ? file : fs::path();
}

bool replace_appimage(const fs::path& target, const fs::path& fresh, uint64_t size, const std::string& sha256, std::string& error) {
    std::error_code ec;
    std::string want = sha256, hex;
    std::transform(want.begin(), want.end(), want.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    error.clear();
    if (size && fs::file_size(fresh, ec) != size) error = "The downloaded update is incomplete.";
    else if (want.size() != 64) error = "This release has no published checksum, so WSM doesn't install it.";
    else if (!platform::sha256_file(fresh, hex) || hex != want) error = "The downloaded update didn't match its published checksum.";
    else if (!is_appimage(fresh)) error = "The downloaded update isn't an AppImage.";
    if (error.empty()) {
        // The old file's own permissions, and runnable by its owner in any case.
        const auto perms = fs::status(target, ec).permissions();
        if (!ec) fs::permissions(fresh, perms | fs::perms::owner_read | fs::perms::owner_exec, ec);
        if (!ec) fs::rename(fresh, target, ec);   // the running one keeps the old file open
        if (ec) error = "WSM couldn't replace " + target.string() + ": " + ec.message() + ".";
    }
    if (!error.empty()) fs::remove(fresh, ec);
    return error.empty();
}

bool Updater::install(std::string& error) {
    UpdateState s;
    {   // Check and claim in one step: the daily tick and the Manager's button can both get here.
        std::lock_guard<std::mutex> l(mu_);
        if (!st_.available) { error = st_.restart_needed ? "The update is installed. Restart WSM to use it." : "WSM is up to date."; return false; }
        if (st_.installing) { error = "The update is already being installed."; return false; }
        if (!st_.self_update) {
            error = "Update WSM " + st_.latest + " with your package manager, or download it from " + st_.page;
            return false;
        }
        st_.installing = true; st_.error.clear();
        s = st_;
    }
    const fs::path target = running_appimage();
    const fs::path fresh = target.parent_path() / ("." + target.filename().string() + ".update");
    bool ok = false;
    if (target.empty()) error = "The AppImage WSM was started from is gone. Download the new one from " + s.page;
    else if (::access(target.parent_path().c_str(), W_OK) != 0)
        error = "WSM can't write to " + target.parent_path().string() + ". Download the new version from " + s.page;
    else {
        const auto got = platform::https_get(s.installer_url, {"Accept: application/octet-stream"}, fresh,
                                             s.installer_size ? s.installer_size : 1ull << 31);
        if (!got.ok) error = "The download was interrupted: " + got.error + ".";
        else ok = replace_appimage(target, fresh, s.installer_size, s.installer_sha256, error);
    }
    std::lock_guard<std::mutex> l(mu_);
    st_.installing = false;
    if (!ok) { st_.error = error; return false; }
    st_.available = st_.self_update = false;
    st_.restart_needed = true;
    replaced_by_ = s.latest;
    return true;
}

} // namespace wsm::runtime
