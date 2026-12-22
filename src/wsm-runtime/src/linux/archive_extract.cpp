// Unpacking what a Mac app comes in, for AppRegistry on a Linux host.
#include "wsm/app_registry.hpp"

#include "wsm/platform/process.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

namespace wsm::runtime {
namespace fs = std::filesystem;

namespace {

bool inside(const fs::path& p, const fs::path& dir) {
    return std::mismatch(dir.begin(), dir.end(), p.begin(), p.end()).first == dir.end();
}

// A disk image nearly always has a link to /Applications, and a hostile one could have a "Some.app"
// that is really a folder of this PC. Folders without their write bit couldn't be deleted later.
void tidy(const fs::path& out_dir) {
    std::error_code ec;
    const fs::path root = fs::canonical(out_dir, ec);
    if (ec) return;
    std::vector<fs::path> away;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code one;
        if (it->is_symlink(one)) {
            const fs::path to = fs::weakly_canonical(it->path().parent_path() / fs::read_symlink(it->path(), one), one);
            if (one || !inside(to, root)) away.push_back(it->path());
        } else if (it->is_directory(one)) {
            fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::add, one);
        }
    }
    for (const auto& link : away) fs::remove(link, ec);
}

} // namespace

int extract_archive(const fs::path& archive, const fs::path& out_dir, std::string& error) {
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    const std::string file = fs::absolute(archive, ec).string();
    std::string ext = archive.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    // bsdtar doesn't know Apple's disk images; for the rest it goes first, as it keeps symbolic links
    // and execute bits in every version.
    std::vector<std::vector<std::string>> tools = {{"7z", "x", "-y", "-bd", "-o" + out_dir.string(), "--", file},
                                                   {"7zz", "x", "-y", "-bd", "-o" + out_dir.string(), "--", file}};
    const bool image = ext == ".dmg" || ext == ".apfs" || ext == ".hfs" || ext == ".hfsx" || ext == ".img" || ext == ".iso";
    if (!image) tools.insert(tools.begin(), {"bsdtar", "-x", "-f", file, "-C", out_dir.string()});

    int code = 99;
    std::string said;
    for (const auto& argv : tools) {
        platform::RunOptions o;
        o.spawn.argv = argv;
        o.timeout_ms = 30 * 60 * 1000;
        o.max_output = 1 << 20;
        const auto r = platform::run(o);
        if (!r.started) continue;
        code = r.timed_out ? 255 : r.code;
        said = r.output;
        tidy(out_dir);
        if (code == 0 || !fs::is_empty(out_dir, ec)) break;   // a file or two that failed don't matter here
    }
    if (code == 99)
        error = image ? "7-Zip is needed to open " + archive.filename().string() + ". Install the package 7zip (7zip or p7zip-plugins on "
                        "Fedora, p7zip-full on older Debian and Ubuntu), then try again."
                      : "Neither bsdtar nor 7-Zip is installed. Install the package libarchive (libarchive-tools on Debian and Ubuntu, "
                        "bsdtar on Fedora) or 7zip, then try again.";
    else if (code) {
        while (!said.empty() && (said.back() == '\n' || said.back() == ' ')) said.pop_back();
        error = archive.filename().string() + " couldn't be unpacked (code " + std::to_string(code) + "): " +
                said.substr(said.find_last_of('\n') == std::string::npos ? 0 : said.find_last_of('\n') + 1);
    }
    // bsdtar says 1 for everything; the caller takes 1 for 7-Zip's "warnings only".
    return code == 1 && fs::is_empty(out_dir, ec) ? 2 : code;
}

} // namespace wsm::runtime
