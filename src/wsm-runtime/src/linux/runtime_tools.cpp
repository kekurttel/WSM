// The macOS runtime's programs on a Linux host: where they are, and running reims-ctl.
#include "wsm/runtime_host.hpp"

#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/platform/process.hpp"
#include "wsm/qemu_extra_args.hpp"

#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;

namespace wsm::runtime {
namespace {

bool is_program(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0;
}

// The folders reims-ctl's own data can be installed in, WSM's package first: its reims-ctl and QEMU
// were built to go together.
std::vector<fs::path> installed_data_dirs() {
    std::vector<fs::path> dirs;
    const fs::path bin = wsm::platform::executable_path().parent_path();
    if (!bin.empty()) dirs.push_back(bin.parent_path() / "lib" / "wsm" / "reims-ctl");
    for (const char* prefix : {"/usr/local", "/usr"}) dirs.push_back(fs::path(prefix) / "lib" / "wsm" / "reims-ctl");
    dirs.push_back(wsm::platform::data_home() / "reims-ctl");   // upstream's install-ctl.sh
    return dirs;
}

// `link` leads to `target`. Only a link whose target is gone is ever replaced.
bool link_in(const fs::path& target, const fs::path& link) {
    std::error_code ec;
    fs::create_directories(link.parent_path(), ec);
    if (fs::is_symlink(link, ec) && !fs::exists(link, ec)) fs::remove(link, ec);
    fs::create_directory_symlink(target, link, ec);
    return !ec || fs::exists(link, ec);   // another WSM program may have just made it
}

} // namespace

std::string find_reims_ctl(const std::string& root) {
    const fs::path tool = wsm::core::wsm_tool(root, "reims-ctl");
    const fs::path bin = wsm::platform::executable_path().parent_path();
    std::vector<fs::path> places = {tool, tool / "bin" / "reims-ctl", tool / "reims-ctl", bin / "reims-ctl",
                                    wsm::platform::home_dir() / ".cargo" / "bin" / "reims-ctl"};
    std::string path = wsm::platform::env("PATH");
    for (size_t at = 0; at < path.size();) {
        size_t end = path.find(':', at);
        if (end == std::string::npos) end = path.size();
        if (path[at] == '/') places.push_back(fs::path(path.substr(at, end - at)) / "reims-ctl");
        at = end + 1;
    }
    for (const auto& p : places)
        if (is_program(p)) return p.string();
    return {};
}

std::string desktop_session_missing() {
    const std::string wayland = wsm::platform::env("WAYLAND_DISPLAY"), runtime = wsm::platform::env("XDG_RUNTIME_DIR");
    std::error_code ec;
    if (!wayland.empty() && (wayland[0] == '/' || !runtime.empty()) &&
        fs::exists(wayland[0] == '/' ? fs::path(wayland) : fs::path(runtime) / wayland, ec)) return {};
    if (!wsm::platform::env("DISPLAY").empty()) return {};
    return "WSM's service doesn't know your desktop session (neither WAYLAND_DISPLAY nor DISPLAY leads to one), so the "
           "Mac desktop's window can't open. Open WSM from your desktop's app menu, not over SSH or before you sign in.";
}

bool link_runtime_tools(const std::string& root, std::string& err) {
    std::error_code ec;
    if (find_reims_ctl(root).empty()) {
        err = "WSM's runtime program reims-ctl isn't installed. Install WSM's runtime package, or reims-ctl from "
              "github.com/steelbrain/reims-vgpu (its install-ctl.sh), then try again.";
        return false;
    }
    // Its graphics ROM and guest drivers are inside reims-ctl, which writes them out itself: QEMU is
    // all that can be missing.
    const fs::path qemu = fs::path(root) / "runtime" / "reims-ctl" / "qemu" / "current";
    const auto usable = [](const fs::path& dir) { return is_program(dir / "bin" / "qemu-system-x86_64") && is_program(dir / "bin" / "qemu-img"); };
    if (usable(qemu)) return true;
    for (const auto& dir : installed_data_dirs())
        // A package can hold one QEMU without upstream's "current" link to a version.
        for (const fs::path& from : {dir / "qemu" / "current", dir / "qemu"})
            if (usable(from) && link_in(from, qemu) && usable(qemu)) return true;
    err = "The macOS runtime's QEMU isn't installed: " + (qemu / "bin" / "qemu-system-x86_64").string() +
          " is missing. Your distribution's qemu package can't be used, because it lacks the reims-vgpu graphics device. "
          "Install WSM's runtime package, or the QEMU of github.com/steelbrain/reims-vgpu with its install-ctl.sh, then "
          "try again.";
    return false;
}

std::string reims_registry_dir(const std::string& root) {
    const std::string chosen = wsm::platform::env("REIMS_CTL_CONFIG_DIR");
    return chosen.empty() ? root + "/runtime/config/reims-ctl" : chosen;
}

int run_reims_ctl(const std::string& root, const std::string& args, std::string& output,
                  const std::function<void(const std::string&)>& on_output) {
    output.clear();
    if (!link_runtime_tools(root, output)) return -1;
    wsm::platform::RunOptions o;
    o.spawn.argv = wsm::platform::split_command_line(args);
    if (o.spawn.argv.size() > 1 && o.spawn.argv[0] == "start" &&
        !link_socket_dir(root + "/runtime/reims-ctl/vms/" + o.spawn.argv[1], output)) return -1;
    o.spawn.argv.insert(o.spawn.argv.begin(), find_reims_ctl(root));
    o.spawn.cwd = root;
    // reims-ctl keeps its VMs and downloads under XDG_DATA_HOME. Set for it alone: WSM's own
    // process goes on using the user's folders (shortcuts, icons).
    const std::string registry = reims_registry_dir(root);
    std::error_code ec;
    fs::create_directories(registry, ec);
    o.spawn.env = {{"XDG_DATA_HOME", root + "/runtime"}, {"XDG_CACHE_HOME", root + "/cache"},
                   {"REIMS_CTL_DATA_DIR", root + "/runtime/reims-ctl"}, {"REIMS_CTL_CONFIG_DIR", registry}};
    if (wsm::core::runtime_emulated()) o.spawn.env.emplace_back("REIMS_ACCEL", "tcg");
    // A daemon that is replaced while reims-ctl works must not take it down half-way.
    o.spawn.die_with_parent = false;
    std::string seen;
    if (on_output)
        o.on_output = [&](const char* data, size_t size) { seen.append(data, size); on_output(seen); };
    const auto r = wsm::platform::run(o);
    output = r.output;
    return r.started ? r.code : -1;
}

} // namespace wsm::runtime
