#pragma once
#include "wsm/paths.hpp"
#include <cstdint>
#ifndef _WIN32
#include <filesystem>
#endif
#include <string>
#include <vector>

namespace wsm::runtime {

// An app's id (CFBundleIdentifier, set by whoever made the app) names files on Windows: its icon in
// runtime\apps\icons, and it is quoted in its Start menu shortcut. An id with a path separator,
// "..", a quote or another character Windows refuses in a file name could write, delete or quote
// outside them. Spaces are fine: an app without an id gets "local.wsm.<its name>".
inline bool safe_bundle_id(const std::string& id) {
    if (id.empty() || id.size() > 255 || id == "." || id == "..") return false;
    for (unsigned char c : id)
        if (c < 0x20 || c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            return false;
    return true;
}

enum class BinaryArch {
    Unknown,
    X86_64,
    Arm64,
    Universal,
};

struct AppBundleInfo {
    std::string id;                // CFBundleIdentifier or derived slug
    std::string name;              // CFBundleDisplayName / CFBundleName
    std::string version;           // CFBundleShortVersionString
    std::string min_macos;         // LSMinimumSystemVersion
    std::string bundle_path;       // Path to .app or Mach-O binary
    std::string executable_path;   // Resolved Contents/MacOS/<exec>
    std::string icon_path;         // Resolved Contents/Resources/<icon>.icns
    BinaryArch arch = BinaryArch::Unknown;
    bool requires_arm64_translation = false;
};

// Parses Mach-O thin (MH_MAGIC_64) and fat (FAT_MAGIC / FAT_CIGAM) headers
BinaryArch inspect_macho_architecture(const std::string& file_path);
std::string arch_to_string(BinaryArch a);

// Inspects a macOS .app bundle (Info.plist + Mach-O binary) or standalone Mach-O executable
bool inspect_macos_app(const std::string& path, AppBundleInfo& out, std::string& err);

#ifndef _WIN32
// Unpacks a .dmg, .pkg, .zip, .tar(.gz) ... into `out_dir` with bsdtar or 7-Zip. Nothing of it can land
// outside: both refuse such paths, and symbolic links that lead out are removed afterwards. Returns
// the tool's exit code, or 99 when neither is installed; `error` is for the user.
int extract_archive(const std::filesystem::path& archive, const std::filesystem::path& out_dir, std::string& error);
#endif

class AppRegistry {
public:
    explicit AppRegistry(std::string storage_file = wsm::core::resolve_wsm_root() + wsm::core::np("\\runtime\\config\\apps.json"));

    bool load();
    bool save() const;

    bool register_app(const std::string& path, AppBundleInfo& out, std::string& err);
    bool remove_app(const std::string& id);
    void upsert(const AppBundleInfo& info);   // add or replace by id (call save() after)
    std::vector<AppBundleInfo> list() const;
    bool find(const std::string& id, AppBundleInfo& out) const;
    std::string to_json() const;

private:
    std::string storage_file_;
    std::vector<AppBundleInfo> apps_;
};

} // namespace wsm::runtime
