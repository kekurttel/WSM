#pragma once
// Where WSM keeps its files on a Linux host (XDG base directories). Linux only: on Windows
// wsm/paths.hpp asks the shell itself.
#include <filesystem>
#include <string>

namespace wsm::platform {

std::filesystem::path home_dir();
std::filesystem::path config_dir();    // $XDG_CONFIG_HOME/wsm   (~/.config/wsm)
std::filesystem::path data_dir();      // $XDG_DATA_HOME/wsm     (~/.local/share/wsm)
std::filesystem::path cache_dir();     // $XDG_CACHE_HOME/wsm    (~/.cache/wsm)
std::filesystem::path runtime_dir();   // $XDG_RUNTIME_DIR/wsm, else a private folder in the temp folder
std::filesystem::path data_home();     // $XDG_DATA_HOME itself: applications/, icons/, mime/

// A folder of the user's own ("DESKTOP", "DOWNLOAD", "DOCUMENTS", ...) as xdg-user-dirs names it.
// Falls back to the English name in the home folder, then the home folder.
std::filesystem::path user_dir(const std::string& xdg_name);

std::filesystem::path executable_path();   // this program, or "" when unknown

} // namespace wsm::platform
