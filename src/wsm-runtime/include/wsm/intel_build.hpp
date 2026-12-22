#pragma once
// The Intel build of a Mac app, for a file that turned out to be for Apple silicon only (Linux).
#include <filesystem>
#include <string>

namespace wsm::runtime {

struct IntelBuild {
    std::string url;      // the maker's own https address, "" when there is none
    std::string sha256;   // lower-case hex, "" where the catalogue has none (an address whose file changes)
    std::string error;    // why there is none, to follow "..., and "
};

// The catalogue's name for an app: "Visual Studio Code" -> "visual-studio-code". "" if nothing is left.
std::string cask_token(const std::string& app_name);
// Reads one entry of Homebrew's catalogue (formulae.brew.sh/api/cask/<token>.json) for `app_name`.
IntelBuild intel_build_of_cask(const std::string& json, const std::string& app_name);
// The same from the whole catalogue (cask.json, a list of entries), by the app's file name: an
// entry's short name is often another one (OpenCode.app is "opencode-desktop").
IntelBuild intel_build_in_catalogue(const std::string& json, const std::string& app_name);
// Asks the catalogue. Only the app's name leaves this PC.
IntelBuild find_intel_build(const std::string& app_name);
// Downloads and checks it into `folder`; "" with the reason in `error` when that fails.
std::filesystem::path download_intel_build(const IntelBuild& build, const std::filesystem::path& folder, std::string& error);

} // namespace wsm::runtime
