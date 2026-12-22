#pragma once
#include <string>
#ifndef _WIN32
#include <filesystem>
#endif

namespace wsm::runtime {

// Extracts the highest-resolution PNG chunk (ic10/ic09/ic08/ic07) from an Apple .icns file
// and writes a valid Windows .ico file (PNG-in-ICO format supported since Windows Vista).
bool convert_icns_to_ico(const std::string& icns_path, const std::string& ico_out_path);

// Adds an installed Mac app to the Start menu (top level) and the Desktop with its own icon and
// taskbar identity. The shortcuts run wsmlaunch.exe <bundle_id>, which wakes the runtime if needed.
bool create_app_start_menu_shortcut(const std::string& app_name,
                                    const std::string& bundle_id,
                                    const std::string& ico_path,
                                    std::string& out_lnk_path);

// Settings > "Group Mac apps in a Start menu folder" (#183): runtime\config\start-menu-folder
// puts new shortcuts in Programs\WSM Apps instead of the top level.
// On Linux: a "WSM Apps" submenu of the app menu, in desktops whose menu has submenus.
#ifdef _WIN32
inline constexpr const wchar_t* kStartMenuFolder = L"WSM Apps";
#else
inline constexpr const char* kStartMenuFolder = "WSM Apps";
#endif
bool start_menu_folder_enabled();

// Registers HKCU\Software\Classes file associations for .dmg, .pkg, and .app
// so double-clicking them in Windows Explorer invokes `wsm.exe open "%1"` (no admin required).
// Removes the Start menu and Desktop shortcuts of an app.
void remove_app_shortcuts(const std::string& app_name, const std::string& bundle_id);

// On Linux: a "WSM Installer" entry offers wsmlaunch for these files; no default program changes.
bool register_windows_shell_associations(const std::string& wsm_exe_path, std::string& err);

#ifndef _WIN32
// The shortcuts as files: `programs` is an applications folder, icons go to icons/hicolor beside it.
// An empty `desktop` makes no Desktop shortcut.
bool create_app_shortcuts_in(const std::string& app_name, const std::string& bundle_id,
                             const std::string& ico_path, const std::filesystem::path& programs,
                             const std::filesystem::path& desktop, std::string& out_lnk_path);
// `wsm register-shell`, where the user asks for it: WSM becomes the default for installer files, in
// mimeapps.list, unless the user chose another program for them there.
bool make_default_for_installers(std::string& err);
// Everything WSM ever put into the desktop (its files are marked X-WSM-*). Returns how many files.
int remove_all_desktop_integration();
// The documents an app opens, from its Info.plist (XML; empty text forgets them). Its .desktop file
// offers those no program on this PC opens yet, so a Mac app never becomes the default for PDFs.
void record_document_types(const std::string& bundle_id, const std::string& info_plist);
// One argument of a .desktop file's Exec= line, quoted by the Desktop Entry specification.
std::string desktop_exec_argument(const std::string& arg);
#endif

} // namespace wsm::runtime
