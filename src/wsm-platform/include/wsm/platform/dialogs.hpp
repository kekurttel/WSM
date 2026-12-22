#pragma once
// The desktop's own dialogs and openers: xdg-desktop-portal first, then zenity or kdialog.
#include <string>
#include <vector>

namespace wsm::platform {

struct FileFilter {
    std::string name;                  // "macOS apps and installers"
    std::vector<std::string> globs;    // {"*.dmg", "*.pkg"}
};
// Block until the user answers; "" when cancelled or no dialog is available. UTF-8 paths.
std::string pick_file(const std::string& title, const std::vector<FileFilter>& filters = {});
std::string pick_folder(const std::string& title);
void show_message(const std::string& title, const std::string& text, bool error = false);
bool notify(const std::string& title, const std::string& text);

bool open_external(const std::string& path_or_url);       // the default program for it
bool reveal_in_file_manager(const std::string& path);     // its folder, with the item selected where supported

} // namespace wsm::platform
