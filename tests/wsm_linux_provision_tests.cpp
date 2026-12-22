// Setting up, starting and stopping the macOS runtime on Linux, with a stand-in for reims-ctl (a
// shell script) and for its QEMU (this program, run as --fake-qemu). Nothing here touches a real
// macOS runtime, the user's folders or keyring.
#include "wsm/host_checks.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/platform/process.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"
#include "wsm/process_identity.hpp"
#include "wsm/provisioner.hpp"
#include "wsm/qemu_extra_args.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/runtime_password.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/ssh_tools.hpp"

#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>

namespace fs = std::filesystem;
using namespace wsm::runtime;
using namespace wsm::platform;

#define CHECK(c) do { if (!(c)) { std::cerr << "line " << __LINE__ << ": " #c "\n"; return __LINE__; } } while (0)

namespace {

std::string get(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}
void put(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary | std::ios::trunc) << text;
}
bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
unsigned mode_of(const fs::path& p) {
    struct stat st{};
    return ::stat(p.c_str(), &st) == 0 ? st.st_mode & 07777 : 0;
}

// ------------------------------------------------------------------ the stand-in for QEMU

// Serves QMP on every "-qmp unix:<path>,server=on" it is given, as QEMU does: a path's comma is
// doubled, and one longer than 107 bytes is refused.
int fake_qemu(int argc, char** argv) {
    static std::string state = "running";
    static bool broken = false;
    std::vector<std::thread> servers;
    for (int i = 2; i + 1 < argc; ++i) {
        if (std::string(argv[i]) != "-qmp") continue;
        const std::string option = argv[i + 1];
        std::string path;
        for (size_t p = 5; p < option.size(); ++p) {
            if (option[p] == ',') { if (p + 1 < option.size() && option[p + 1] == ',') ++p; else break; }
            path += option[p];
        }
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        if (path.size() >= sizeof(a.sun_path)) { std::cerr << "UNIX socket path '" << path << "' is too long\n"; return 1; }
        path.copy(a.sun_path, path.size());
        ::unlink(path.c_str());
        const Socket listener = open_socket(AF_UNIX);
        if (::bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(listener, 4) != 0) {
            std::cerr << "Failed to bind socket to " << path << "\n";
            return 1;
        }
        servers.emplace_back([listener] {
            for (;;) {
                const Socket s = accept_socket(listener);
                if (s == kInvalidSocket) continue;
                const std::string hello = "{\"QMP\": {\"version\": {}}}\r\n";
                send_all(s, hello.data(), hello.size());
                std::string line;
                for (char c; recv_some(s, &c, 1) == 1;) {
                    if (c != '\n') { line += c; continue; }
                    std::string answer = "{\"return\": {}}";
                    if (has(line, "query-status"))
                        answer = "{\"return\": {\"status\": \"" + state + "\", \"running\": " + (state == "running" ? "true" : "false") + "}}";
                    else if (has(line, "\"stop\"")) state = "paused";
                    else if (has(line, "\"x-break\"")) { broken = true; state = "internal-error"; }
                    else if (has(line, "\"cont\"")) {
                        if (broken) answer = "{\"error\": {\"class\": \"GenericError\", \"desc\": \"Resetting the Virtual Machine is required\"}}";
                        else state = "running";
                    }
                    answer += "\r\n";
                    send_all(s, answer.data(), answer.size());
                    if (has(line, "\"quit\"")) ::_exit(0);
                    line.clear();
                }
                close_socket(s);
            }
        });
    }
    if (servers.empty()) { std::cerr << "no -qmp\n"; return 1; }
    sleep_ms(120000);   // never left behind by a test that stopped half-way
    ::_exit(0);
}

// ------------------------------------------------------------------ the stand-in for reims-ctl

const char* const kFakeReims = R"SH(#!/bin/bash
# The commands WSM uses, on the same files as reims-ctl. Every call is written to <root>/calls.
root=$PWD
data=$XDG_DATA_HOME/reims-ctl
printf '%s\n' "accel=${REIMS_ACCEL:-} data=$XDG_DATA_HOME cache=$XDG_CACHE_HOME registry=$REIMS_CTL_CONFIG_DIR stdin=$(readlink /proc/self/fd/0)" >> "$root/env"
{ printf '%s' "$1"; for a in "${@:2}"; do printf ' [%s]' "$a"; done; echo; } >> "$root/calls"
if [ "$1" = snapshot ]; then
    list=$data/vms/$3/snapshots/list
    case $2 in
        list) [ -s "$list" ] && { echo 'name                    taken                space'; cat "$list"; } || echo "$3 has no snapshots" ;;
        take) [ ! -e "$root/fail-snapshot" ] || { cat "$root/fail-snapshot"; exit 1; }
            mkdir -p "${list%/*}"; printf '%-22s  2026-12-22 14:05:00  1.2 GB, a full copy\n' "$4" >> "$list" ;;
        restore) [ "$5" = --yes ] && grep -qF "$4 " "$list" ;;
        delete) [ "$5" = --yes ] && grep -vF "$4 " "$list" > "$list.new"; rm "$list"; [ ! -s "$list.new" ] || mv "$list.new" "$list"; rm -f "$list.new" ;;
    esac
    exit
fi
command=$1 name=$2; shift 2
dir=$data/vms/$name toml=$data/vms/$name/vm.toml
key() { { grep -v "^$1 = " "$toml"; printf '%s = %s\n' "$1" "$2"; } > "$toml.new" && mv "$toml.new" "$toml"; }
case $command in
    create)
        [ ! -e "$root/fail-create" ] || { cat "$root/fail-create"; exit 1; }
        [ ! -e "$toml" ] || { echo "a VM named $name already exists"; exit 1; }
        while [ $# -gt 0 ]; do case $1 in --installer) installer=$2; shift;; --ssh-port) port=$2; shift;; esac; shift; done
        [ -f "$installer" ] || { echo "no installer"; exit 1; }
        mkdir -p "$dir/logs"
        printf 'name = "%s"\ngraphics = "reims-vgpu"\n' "$name" > "$toml"
        key ssh_port "$port" ;;
    set)
        while [ $# -gt 0 ]; do
            case $1 in
                --ssh-port) key ssh_port "$2" ;;
                --graphics) key graphics "\"$2\"" ;;
                --env) key "${2%%=*}" "\"${2#*=}\"" ;;
                --extra-args)
                    printf '%s' "$2" > "$dir/extra"
                    eval "set_args=($2)"
                    { grep -v '^extra ' "$toml"; for a in "${set_args[@]}"; do printf 'extra %s\n' "$a"; done; } > "$toml.new"
                    mv "$toml.new" "$toml" ;;
            esac
            shift 2
        done ;;
    start)
        mkdir -p "$dir/logs"
        [ ! -e "$root/fail-start" ] || { cat "$root/fail-start"; exit 3; }
        : > "$dir/logs/qemu.log"
        eval "qemu_args=($(cat "$dir/extra"))"
        # reims-ctl's own monitor, in the VM's folder while its path is short.
        [ $((${#dir} + 9)) -ge 100 ] || qemu_args+=(-qmp "unix:${dir//,/,,}/qmp.sock,server=on,wait=off")
        # In the background with this script's own output open, as a careless daemon would be.
        "$data/qemu/current/bin/qemu-system-x86_64" --fake-qemu "${qemu_args[@]}" &
        echo $! > "$dir/qemu.pid"
        for i in $(seq 100); do [ -S "$dir/qmp.sock" ] && exit 0; kill -0 $! 2>/dev/null || exit 1; sleep 0.05; done
        exit 1 ;;
    stop)
        [ -e "$dir/qemu.pid" ] || exit 0
        kill "$(cat "$dir/qemu.pid")" 2>/dev/null
        rm -f "$dir/qemu.pid" "$dir/qmp.sock" ;;
esac
exit 0
)SH";

fs::path self() { std::error_code ec; return fs::read_symlink("/proc/self/exe", ec); }

void install_tool(const fs::path& root) {
    const auto tool = root / "cache/cargo/bin/reims-ctl";
    put(tool, kFakeReims);
    fs::permissions(tool, fs::perms::owner_all);
}
void install_data(const fs::path& data) {
    fs::create_directories(data / "qemu/v1/bin");
    for (const char* program : {"qemu-system-x86_64", "qemu-img"})
        fs::copy_file(self(), data / "qemu/v1/bin" / program, fs::copy_options::overwrite_existing);
    std::error_code ec;
    fs::create_directory_symlink("v1", data / "qemu/current", ec);
}
fs::path installer_in(const fs::path& folder) {
    const auto file = folder / "macOS-Tahoe-26.7.3-25G342-offline-installer.img";
    put(file, "");
    fs::resize_file(file, 10100000000ull);   // a hole: takes no space
    return file;
}
// A runtime that is set up already.
void make_vm(const fs::path& root, int port) {
    const auto vm = root / "runtime/reims-ctl/vms/wsm-default";
    fs::create_directories(vm / "logs");
    put(vm / "vm.toml", "name = \"wsm-default\"\ngraphics = \"reims-vgpu\"\nmemory_mib = 4096\nssh_port = " + std::to_string(port) + "\n");
}
std::string status_of(const RuntimeHost& host) { return rt_state_name(host.status().state); }

// ------------------------------------------------------------------ tests

int tools_tests(const fs::path& base) {
    std::string err;
    const auto root = base / "tools";
    fs::create_directories(root);
    // Nothing installed: each missing part is named.
    if (find_reims_ctl(root.string()).empty()) {
        CHECK(!link_runtime_tools(root.string(), err) && has(err, "reims-ctl isn't installed"));
        std::string out;
        CHECK(run_reims_ctl(root.string(), "list", out) == -1 && has(out, "reims-ctl isn't installed"));
    }
    install_tool(root);
    if (!fs::exists("/usr/lib/wsm") && !fs::exists("/usr/local/lib/wsm")) {
        CHECK(!link_runtime_tools(root.string(), err) && has(err, "QEMU isn't installed") && !has(err, "Windows"));
        CHECK(!fs::exists(root / "runtime/reims-ctl/qemu/current"));
        // Upstream's own install, in the user's data folder.
        const auto user = fs::path(env("XDG_DATA_HOME")) / "reims-ctl";
        install_data(user);
        const auto current = root / "runtime/reims-ctl/qemu/current";
        CHECK(link_runtime_tools(root.string(), err) && fs::is_symlink(current) && fs::equivalent(current, user / "qemu/v1"));
        // A link left over from an install that is gone is replaced; one that works stays.
        fs::remove(current);
        fs::create_directory_symlink(base / "gone", current);
        CHECK(link_runtime_tools(root.string(), err) && fs::equivalent(current, user / "qemu/v1"));
        fs::remove_all(user);
    }
    // The WSM folder's own are used as they are.
    const auto own = base / "own";
    install_tool(own);
    install_data(own / "runtime/reims-ctl");
    CHECK(link_runtime_tools(own.string(), err) && fs::read_symlink(own / "runtime/reims-ctl/qemu/current") == "v1");
    return 0;
}

int runtime_tests(const fs::path&) {
    // A space, a comma (QEMU's option separator) and a quote, all of which a folder can have.
    // Short enough that QEMU gets the sockets' own paths.
    const auto root = fs::path(env("XDG_RUNTIME_DIR")) / "it's a WSM, folder";
    install_tool(root);
    install_data(root / "runtime/reims-ctl");
    const auto vm = root / "runtime/reims-ctl/vms/wsm-default";
    RuntimeHost host(root.string());
    std::string err;
    CHECK(qemu_socket_dir(vm.string()) == vm.string() && reims_ctl_makes_qmp(vm.string()));
    CHECK(status_of(host) == "not_installed");
    CHECK(!host.ensure_running(err) && has(err, "isn't installed"));

    // Another program has the SSH port: the runtime moves to a free one before it starts.
    const Socket taken = listen_loopback(0);
    sockaddr_in a{};
    socklen_t len = sizeof(a);
    CHECK(taken != kInvalidSocket && ::getsockname(taken, reinterpret_cast<sockaddr*>(&a), &len) == 0);
    const int port = ntohs(a.sin_port);
    CHECK(!tcp_port_free(port));
    make_vm(root, port);
    CHECK(runtime_ssh_port(root.string()) == port && status_of(host) == "stopped");
    err.clear();
    if (!host.ensure_running(err)) { std::cerr << err << "\n" << get(root / "logs/runtime.log"); return __LINE__; }
    close_socket(taken);
    CHECK(runtime_ssh_port(root.string()) != port && has(get(root / "calls"), "set [wsm-default] [--ssh-port]"));
    CHECK(has(get(root / "logs/wsm.log"), "is used by another program"));
    // Its own folders and no input, for reims-ctl alone.
    const std::string environment = get(root / "env");
    CHECK(has(environment, "data=" + (root / "runtime").string() + " cache=" + (root / "cache").string() + " registry=" + (root / "runtime/config/reims-ctl").string() + " stdin=/dev/null"));
    CHECK(env("XDG_DATA_HOME") != (root / "runtime").string());
    CHECK(has(environment, "accel=tcg") == wsm::core::runtime_emulated());

    // What QMP says, as WSM's states.
    CHECK(status_of(host) == "ready" && host.status().pid != 0 && host.status().qmp_reachable);
    CHECK(!has(get(vm / "extra"), "/qmp.sock") && has(get(vm / "extra"), "/wsm-in.sock"));   // one monitor per path
    CHECK(host.pause(err) && status_of(host) == "paused");
    CHECK(host.ensure_running(err) && status_of(host) == "ready");
    for (const char* name : {"qmp.sock", "wsm-in.sock", "wsm-cap.sock"}) CHECK(fs::is_socket(vm / name));
    // Started once more it changes nothing: the options are found in vm.toml again.
    const uint32_t first = host.status().pid;
    CHECK(host.shutdown(err) && status_of(host) == "stopped" && !process_alive(first));
    const std::string calls = get(root / "calls");
    CHECK(host.ensure_running(err) && !has(get(root / "calls").substr(calls.size()), "--extra-args"));

    // KVM gave up on a virtual CPU: "cont" is refused, so QEMU is started again.
    const uint32_t broken = host.status().pid;
    std::string reply;
    CHECK(host.qmp("{\"execute\":\"x-break\"}", reply) && status_of(host) == "paused");
    CHECK(!host.ensure_running(err) && host.status().pid == broken);                 // no reason in its log: left alone
    put(vm / "logs/qemu.log", "KVM internal error. Suberror: 1\nemulation failure\n");
    CHECK(host.ensure_running(err) && status_of(host) == "ready" && host.status().pid != broken);

    // An update replaces the program while it runs ("... (deleted)" in /proc): still ours.
    const auto program = root / "runtime/reims-ctl/qemu/v1/bin/qemu-system-x86_64";
    fs::copy_file(program, program.string() + ".new");
    fs::rename(program.string() + ".new", program);
    CHECK(status_of(host) == "ready");
    CHECK(host.shutdown(err) && status_of(host) == "stopped");

    // qemu.pid names a program that isn't the runtime (a PID used again): never touched.
    SpawnOptions o;
    o.argv = {"sleep", "60"};
    Process other = Process::spawn(o);
    CHECK(other);
    put(vm / "qemu.pid", std::to_string(other.pid()) + "\n");
    CHECK(status_of(host) == "stopped");
    const std::string before = get(root / "calls");
    CHECK(host.shutdown(err) && get(root / "calls") == before);                       // not even asked to stop
    CHECK(host.ensure_running(err) && status_of(host) == "ready" && other.running());
    bool kept = false;
    for (const auto& e : fs::directory_iterator(vm)) kept |= has(e.path().filename().string(), "qemu.pid.stale-");
    CHECK(kept && host.shutdown(err) && other.running());
    other.kill();

    // GPU desktop mode: refused where the engine couldn't open its window, then its value is written
    // at the next start and put back when the mode ends. Changing it stops macOS.
    CHECK(!host.set_gpu_desktop(true, err) && has(err, "isn't installed"));
    put(root / "runtime/config/runtime-ready.json", "{}\n");
    set_env("WAYLAND_DISPLAY", "nothing-here");
    set_env("DISPLAY", "");
    CHECK(!host.set_gpu_desktop(true, err) && has(err, "desktop session") && !host.gpu_desktop());
    set_env("DISPLAY", ":99");
    CHECK(host.ensure_running(err) && has(get(vm / "vm.toml"), "REIMS_VGPU_WINDOW = \"0\""));
    bool asked = false;
    CHECK(host.set_gpu_desktop(true, err, [&] { asked = true; }) && asked && status_of(host) == "stopped" && host.gpu_desktop());
    CHECK(host.ensure_running(err) && has(get(vm / "vm.toml"), "REIMS_VGPU_WINDOW = \"1\""));
    CHECK(host.shutdown(err));
    set_env("DISPLAY", "");
    CHECK(!host.ensure_running(err) && has(err, "desktop session") && status_of(host) == "stopped");   // no silent headless run
    CHECK(host.set_graphics("vmware-svga", err) && !host.gpu_desktop() && host.ensure_running(err) && has(get(vm / "vm.toml"), "REIMS_VGPU_WINDOW = \"0\""));
    CHECK(host.set_graphics("reims-vgpu", err) && host.gpu_desktop());
    CHECK(host.set_gpu_desktop(false, err) && host.ensure_running(err) && has(get(vm / "vm.toml"), "REIMS_VGPU_WINDOW = \"0\""));
    CHECK(host.shutdown(err));

    // Restore points: only with macOS shut down, and a name is always one argument.
    std::vector<RestorePoint> points;
    CHECK(host.restore_points(points, err) && points.empty() && !host.has_restore_points());
    CHECK(host.ensure_running(err) && !host.restore_point("take", "one", err) && has(err, "shut down first") && host.shutdown(err));
    const std::string untouched = get(root / "calls");
    for (const char* bad : {"", "--yes", "-y", " x", "a\nb", "a\" --yes \"b", "a\\"}) CHECK(!host.restore_point("take", bad, err));
    CHECK(!host.restore_point("rename", "x", err) && !host.restore_point("take", std::string(65, 'x'), err) && get(root / "calls") == untouched);
    CHECK(host.restore_point("take", "Before  it's; $(rm) ü", err) && has(get(root / "calls"), "snapshot [take] [wsm-default] [Before  it's; $(rm) ü]\n"));
    CHECK(host.restore_points(points, err) && points.size() == 1 && points[0].name == "Before  it's; $(rm) ü");
    CHECK(points[0].taken == "2026-12-22 14:05:00" && points[0].size == "1.2 GB, a full copy" && host.has_restore_points());
    CHECK(!host.compact(err) && has(err, "restore points"));                          // it would lose them
    CHECK(host.restore_point("restore", points[0].name, err) && has(get(root / "calls"), "snapshot [restore] [wsm-default] [Before  it's; $(rm) ü] [--yes]"));
    CHECK(host.restore_point("delete", points[0].name, err) && !host.has_restore_points());
    put(root / "fail-snapshot", "Error: qemu-img could not take the snapshot\n\nCaused by: No space left on device\n");
    CHECK(!host.restore_point("take", "two", err) && has(err, "enough free space"));

    // The installer's command, as a shell takes it.
    put(root / "cache/cargo/bin/reims-util", "#!/bin/bash\nprintf '%s|' \"$@\"\n");
    fs::permissions(root / "cache/cargo/bin/reims-util", fs::perms::owner_all);
    RunOptions shell;
    shell.spawn.argv = {"sh", "-c", installer_command(root.string())};
    CHECK(run(shell).output == "offline-installer|26.7.3|-o|" + root.string() + "/runtime/reims-ctl/installers|");

    // A failure is in the logs, with what reims-ctl printed.
    put(root / "fail-start", "qemu-system-x86_64: cannot set up guest memory 'pc.ram': Cannot allocate memory\n");
    err.clear();
    CHECK(!host.ensure_running(err) && has(err, "didn't start"));
    CHECK(has(get(root / "logs/runtime.log"), "reims-ctl start wsm-default -> 3") && has(get(root / "logs/runtime.log"), "cannot set up guest memory"));
    CHECK(has(get(root / "logs/wsm.log"), "WARN") && has(get(root / "logs/wsm.log"), "Cannot allocate memory"));
    fs::remove(root / "fail-start");
    put(root / "runtime/config/setup-running", "setup\n");
    CHECK(!host.ensure_running(err) && has(err, "still being set up"));
    return 0;
}

// A folder too deep for a socket's 107 bytes: QEMU gets a short way to it, WSM still finds the socket.
int deep_folder_tests(const fs::path& base) {
    fs::path root = base;
    for (int i = 0; i < 4; ++i) root /= "a folder with quite a long name " + std::to_string(i);
    install_tool(root);
    install_data(root / "runtime/reims-ctl");
    make_vm(root, pick_free_ssh_port(0));
    const std::string vm = (root / "runtime/reims-ctl/vms/wsm-default").string();
    CHECK(vm.size() > 107 && qemu_socket_dir(vm).size() + sizeof("/wsm-cap.sock") <= 108);
    CHECK(qemu_socket_dir(vm) == qemu_socket_dir(vm) && qemu_socket_dir("/short") == "/short");
    RuntimeHost host(root.string());
    std::string err;
    if (!host.ensure_running(err)) { std::cerr << err << "\n" << get(root / "logs/runtime.log"); return __LINE__; }
    CHECK(status_of(host) == "ready" && fs::is_socket(fs::path(vm) / "wsm-cap.sock") && host.shutdown(err));
    return 0;
}

int password_tests(const fs::path& base) {
    const auto root = base / "password";
    std::string value, err;
    CHECK(!read_runtime_password(root.string(), value, err) && !err.empty());         // no file, no keyring: at once
    put(root / "runtime/config/guest/password", "secret 123\n");
    CHECK(read_runtime_password(root.string(), value, err) && value == "secret 123");
    CHECK(!change_runtime_password(root.string(), "another 456", err));               // nothing answers on the SSH port
    CHECK(!runtime_password_pending(root.string()) && read_runtime_password(root.string(), value, err) && value == "secret 123");
    return 0;
}

ProvSnapshot wait_for_setup(const Provisioner& p, int seconds) {
    for (int i = 0; i < seconds * 10 && p.busy(); ++i) sleep_ms(100);
    return p.snapshot();
}

int setup_tests(const fs::path& base) {
    const auto root = base / "setup, here";
    install_tool(root);
    install_data(root / "runtime/reims-ctl");
    Provisioner p(root.string());
    std::string err;
    // Without an installer nothing starts and nothing is downloaded; the wizard can ask for one.
    CHECK(p.plan().installer_required && !p.plan().reuse_installer && p.plan().download_bytes == 0);
    CHECK(has(p.to_json(), "\"installer_required\":true"));
    CHECK(!p.begin(false, err) && has(err, "license"));                               // the licence comes first
    CHECK(!p.begin(true, err) && has(err, "wsm setup --installer <file>") && !has(err, "Windows") && !p.busy());
    CHECK(!fs::exists(root / "calls") && !fs::exists(root / "runtime/config/license-acceptance.json"));
    // One that isn't whole doesn't count.
    put(root / "runtime/reims-ctl/installers/macOS-Tahoe-26.7.3-25G342-offline-installer.img", "partial");
    CHECK(p.plan().installer_required);
    fs::remove_all(root / "runtime/reims-ctl/installers");

    // The user's own file, where it is.
    const auto installer = installer_in(base / "my installers' folder");
    put(root / "runtime/config/installer-path.txt", installer.string() + "\n");
    const auto plan = p.plan();
    CHECK(plan.reuse_installer && !plan.installer_required && plan.installer_path == installer.string());
    CHECK(plan.macos_name == "macOS Tahoe 26.7.3" && plan.download_bytes == 0 && plan.free_bytes > 0 && has(plan.drive, "/"));
    CHECK(has(p.to_json(), "\"installer_required\":false"));

    // The whole way to the first start needs this PC's graphics, memory and disk to be enough.
    const bool able = wsm::core::probe_primary_gpu().vulkan_supported && ssh_tools_available() && plan.free_bytes > 45000000000ull &&
                      memory().commit_available_bytes > 9ull << 30;
    if (!able) { std::cout << "SKIPPED: creating a runtime (no Vulkan GPU, OpenSSH, 45 GB of disk or 9 GB of memory here)\n"; return 0; }
    put(root / "fail-start", "qemu-system-x86_64: cannot set up guest memory 'pc.ram': Cannot allocate memory\n");
    CHECK(p.begin(true, err));
    auto s = wait_for_setup(p, 30);
    if (s.state != ProvState::Failed || !has(s.error, "didn't have enough free memory")) { std::cerr << s.error << "\n" << get(root / "logs/provision.log"); return __LINE__; }
    CHECK(!has(s.error, "Windows") && has(get(root / "runtime/config/license-acceptance.json"), "\"accepted\":true"));
    const std::string calls = get(root / "calls");
    CHECK(has(calls, "create [wsm-default] [--installer] [" + installer.string() + "] [--memory]"));
    CHECK(!has(calls, "--macos") && !has(calls, "--offline") && !has(calls, "dsound"));
    CHECK(has(calls, "drive.disk.cache.no-flush=on") && has(calls, "REIMS_VGPU_WINDOW=0") && !has(calls, "REIMS_VGPU_WINDOW=1"));
    CHECK(!fs::exists(root / "runtime/config/setup-running"));
    CHECK(has(get(root / "logs/provision.log"), "reims-ctl start wsm-default -> 3"));

    // What `create` prints when it fails reaches the user.
    fs::remove_all(root / "runtime/reims-ctl/vms");
    put(root / "fail-create", "write disk.qcow2: No space left on device (os error 28)\n");
    CHECK(p.begin(true, err));
    s = wait_for_setup(p, 30);
    CHECK(s.state == ProvState::Failed && has(s.error, "drive is full"));
    fs::remove(root / "fail-create");

    // The runtime's account: its key and password are this user's alone, on disk and on the way in.
    make_vm(root, pick_free_ssh_port(0));
    fs::create_directories(root / "src/wsm-guest");
    fs::copy(fs::path(WSM_TEST_SOURCE_DIR) / "src/wsm-guest/provision", root / "src/wsm-guest/provision", fs::copy_options::recursive);
    CHECK(p.repair_first_boot("wsm-default", 2222, err) && !p.repair_first_boot("wsm-default", 2222, err));
    const auto payload = root / "cache/tmp/wsm-payload";
    for (int i = 0; i < 150 && !fs::exists(payload / "wsm-offline-setup.sh"); ++i) sleep_ms(100);
    CHECK(mode_of(payload) == 0700);
    for (const char* name : {"password", "kcpassword", "authorized_keys"}) CHECK(mode_of(payload / name) == 0600);
    CHECK(mode_of(root / "runtime/config/guest/password") == 0600 && mode_of(root / "runtime/config/guest/id_ed25519") == 0600);
    CHECK(get(root / "runtime/config/guest/password").size() == 20 && has(get(payload / "authorized_keys"), "ssh-ed25519 "));
    s = wait_for_setup(p, 90);
    CHECK(s.state == ProvState::Failed && has(s.error, "recovery system") && !fs::exists(payload));
    CHECK(has(get(root / "calls"), "driver=vvfat,dir=" + qemu_option_path(payload.string()) + ","));
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--fake-qemu") return fake_qemu(argc, argv);
    const std::string id = std::to_string(process_id());
    const fs::path base = fs::current_path() / ("wsm-provision-test-" + id), run = fs::temp_directory_path() / ("wsm-pt-" + id);
    fs::create_directories(base);
    fs::create_directories(run);
    // None of the user's folders, and no keyring.
    set_env("HOME", (base / "home").string());
    set_env("XDG_DATA_HOME", (base / "home/data").string());
    set_env("XDG_CONFIG_HOME", (base / "home/config").string());
    set_env("XDG_CACHE_HOME", (base / "home/cache").string());
    set_env("XDG_RUNTIME_DIR", run.string());
    set_env("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + (run / "no-bus").string());
    struct { const char* name; int (*test)(const fs::path&); } tests[] = {
        {"tools", tools_tests}, {"runtime", runtime_tests}, {"deep folder", deep_folder_tests},
        {"password", password_tests}, {"setup", setup_tests}};
    int failed = 0;
    for (const auto& t : tests) {
        const uint64_t start = tick_ms();
        const int rc = t.test(base);
        std::cout << t.name << ": " << (rc ? "FAILED" : "ok") << " (" << (tick_ms() - start) / 1000 << " s)" << std::endl;
        if (rc && !failed) failed = 1;
    }
    // Stand-ins still running after a failed check: only programs in this test's own folder.
    for (uint32_t pid : processes_named("qemu-system-x86_64"))
        if (process_executable(pid).rfind(base.string() + "/", 0) == 0) ::kill(static_cast<pid_t>(pid), SIGKILL);
    std::error_code ec;
    if (!failed) fs::remove_all(base, ec);
    fs::remove_all(run, ec);
    return failed;
}
