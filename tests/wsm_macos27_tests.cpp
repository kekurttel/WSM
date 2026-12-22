#include "wsm/macos27.hpp"
#include "wsm/opencore_switch.hpp"
#ifdef _WIN32
#include <windows.h>
#else
#include "wsm/platform/system.hpp"
#include <sys/stat.h>
#endif
#include <iostream>

using namespace wsm::runtime;

#define CHECK(c) do { if (!(c)) { std::cerr << "line " << __LINE__ << ": " #c "\n"; return __LINE__; } } while (0)

namespace fs = std::filesystem;
static void put(const std::string& p, const std::string& t) { std::ofstream(p, std::ios::binary | std::ios::trunc) << t; }
static std::string get(const std::string& p) { std::ifstream f(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), {}); }

static unsigned own_pid() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return wsm::platform::process_id();
#endif
}

#ifndef _WIN32
// An OpenCore image is mostly empty: its copy keeps the data and the holes.
static int sparse_copy_tests() {
    const fs::path base = fs::temp_directory_path() / ("wsm-sparse-" + std::to_string(own_pid()));
    fs::create_directories(base);
    const std::string from = (base / "a.img").string(), to = (base / "b.img").string();
    const off_t size = 64 << 20;
    { std::ofstream f(from, std::ios::binary); f << "head"; f.seekp(40 << 20); f << "middle"; }
    fs::resize_file(from, static_cast<uintmax_t>(size));
    put(to, "an older, longer file");
    CHECK(copy_whole(from, to) && !fs::exists(to + ".tmp"));
    struct stat st{};
    CHECK(::stat(to.c_str(), &st) == 0 && st.st_size == size && st.st_blocks * 512 < size / 4);
    CHECK(get(from) == get(to));
    CHECK(!copy_whole((base / "missing").string(), to) && get(from) == get(to));   // a failed copy leaves the old one
    fs::remove_all(base);
    return 0;
}
#endif

// Going back to 26 and returning, with reims-ctl changing the image in between.
static int switch_tests() {
    const fs::path base = fs::temp_directory_path() / ("wsm-oc-switch-" + std::to_string(own_pid()));
    fs::remove_all(base); fs::create_directories(base);
    const std::string d = base.string(), toml = d + np("\\vm.toml");
    auto with = [](const std::string& f, const std::string& fmt) {
        return "name = \"x\"\n[q35]\nopencore = \"" + f + "\"\nopencore_format = \"" + fmt + "\"\nfirmware_code = \"F\"\n[gpu]\nopencore = \"no\"\n"; };
    std::string err;

    put(toml, with("opencore.img", "raw")); put(d + np("\\opencore.img"), "27");
    CHECK(!switch_opencore(d, true, err) && !err.empty());            // no 26 image: nothing changes
    CHECK(get(toml) == with("opencore.img", "raw") && get(d + np("\\opencore.img")) == "27");

    put(d + np("\\") + kRecoveryOpenCore, "26");
    CHECK(!macos26_active(d) && switch_opencore(d, true, err) && macos26_active(d));
    CHECK(get(toml) == with("opencore-26.qcow2", "qcow2") && get(d + np("\\opencore-26.qcow2")) == "26");
    CHECK(get(d + np("\\opencore-27.img")) == "27" && !fs::exists(d + np("\\opencore.img")));   // reims-ctl refuses a stray one
    CHECK(get(d + np("\\") + kRecoveryOpenCore) == "26" && switch_opencore(d, true, err));     // already there

    // reims-ctl merges drivers into a raw image of its own while 26 runs.
    put(d + np("\\opencore.img"), "26+gpu"); put(toml, with("opencore.img", "raw"));
    CHECK(macos26_active(d) && switch_opencore(d, false, err) && !macos26_active(d));
    CHECK(get(toml) == with("opencore-27.img", "raw") && get(d + np("\\opencore-26.img")) == "26+gpu" && !fs::exists(d + np("\\opencore.img")));
    CHECK(switch_opencore(d, true, err) && get(toml) == with("opencore-26.img", "raw"));   // the newer one

    // 27 renewed whole, as qcow2: the older raw copy must not win.
    CHECK(switch_opencore(d, false, err));
    put(d + np("\\opencore.qcow2"), "27new"); put(toml, with("opencore.qcow2", "qcow2"));
    CHECK(!macos26_active(d) && switch_opencore(d, true, err) && switch_opencore(d, false, err));
    CHECK(get(toml) == with("opencore-27.qcow2", "qcow2") && get(d + np("\\opencore-27.qcow2")) == "27new");

    put(toml, "[q35]\nopencore = \"opencore-27.qcow2\"\n");          // no format line: refuse, change nothing
    CHECK(!switch_opencore(d, true, err) && toml_opencore(get(toml)) == "opencore-27.qcow2");
    CHECK(toml_with_opencore("[q35]\r\nopencore = \"a.qcow2\"\r\nopencore_format = \"qcow2\"\r\n", "b.img") ==
          "[q35]\r\nopencore = \"b.img\"\r\nopencore_format = \"raw\"\r\n");
    fs::remove_all(base);

    auto a = parse_apps_output("WSM27-APPS: RUNNING Discord (2 of 9)\r\n");
    CHECK(a.kind == AppsReport::Running && a.detail == "Discord (2 of 9)");
    a = parse_apps_output("x\nWSM27-APPS: DONE 12|Xcode, Big App|\n");
    CHECK(a.kind == AppsReport::Done && a.brought == 12 && a.no_room == "Xcode, Big App" && a.failed.empty());
    a = parse_apps_output("WSM27-APPS: FAIL macOS 26's disk wasn't found\n");
    CHECK(a.kind == AppsReport::Fail && a.detail == "macOS 26's disk wasn't found");
    CHECK(parse_apps_output("bash: no such file\n").kind == AppsReport::None);
    return 0;
}

int main() {
    if (const int rc = switch_tests()) return rc;
    // Real output from the test VM (2026-12-08), dry run then --apply.
    auto dry = parse_remove26_output(
        "WSM27-REMOVE26: VOLUME Data disk3s1 \"MacintoshHD - Data\" 94C4432F-A37B-4F2C-B169-604B81868D0A 48444 MB\n"
        "WSM27-REMOVE26: VOLUME System disk3s4 \"MacintoshHD\" 59BA0DCD-6963-45ED-94B6-9081951EBADC 12637 MB\n"
        "WSM27-REMOVE26: GROUP 94C4432F-A37B-4F2C-B169-604B81868D0A frees 61081 MB\n"
        "WSM27-REMOVE26: DRYRUN pass --apply to delete\n");
    CHECK(dry.ok && dry.dry_run && !dry.nothing && dry.frees_mb == 61081 && dry.volumes.size() == 2);

    auto done = parse_remove26_output(
        "WSM27-REMOVE26: VOLUME Data disk3s1 \"MacintoshHD - Data\" 94C4 48444 MB\r\n"
        "WSM27-REMOVE26: GROUP 94C4 frees 61081 MB\r\n"
        "WSM27-REMOVE26: RECOVERY kept 1409 MB\r\n"
        "WSM27-REMOVE26: RECOVERY restored\r\n"
        "WSM27-REMOVE26: DONE freed 61081 MB\r\n");
    CHECK(done.ok && !done.dry_run && done.recovery_kept && done.frees_mb == 61081 && done.error.empty());

    auto gone = parse_remove26_output("WSM27-REMOVE26: NOTHING macOS 26 is already gone\n");
    CHECK(gone.ok && gone.nothing);

    auto fail = parse_remove26_output("WSM27-REMOVE26: FAIL not running macOS 27 (found 26.7.3)\n");
    CHECK(!fail.ok && fail.error == "not running macOS 27 (found 26.7.3)");

    auto cut = parse_remove26_output("WSM27-REMOVE26: GROUP X frees 10 MB\n");   // the connection dropped mid-way
    CHECK(!cut.ok && !cut.error.empty());
    CHECK(!parse_remove26_output("zsh: command not found\n").ok);

    const std::string toml =
        "name = \"wsm-default\"\nopencore = \"top-level.qcow2\"\n\n[q35]\nopencore = \"opencore.qcow2\"\n"
        "opencore_format = \"qcow2\"\nfirmware_code = \"OVMF_CODE.fd\"\n\n[extra_env]\nX = \"1\"\n";
    CHECK(toml_opencore(toml) == "opencore.qcow2");
    const auto rec = set_toml_opencore(toml, kRecoveryOpenCore);
    CHECK(toml_opencore(rec) == "opencore-recovery.qcow2");
    CHECK(rec.find("opencore = \"top-level.qcow2\"") != std::string::npos);   // other tables untouched
    CHECK(rec.find("opencore_format = \"qcow2\"") != std::string::npos);
    CHECK(set_toml_opencore(rec, "opencore.qcow2") == toml);                   // and back, byte for byte
    CHECK(set_toml_opencore("[q35]\r\nopencore = \"a\"\r\n", "b") == "[q35]\r\nopencore = \"b\"\r\n");
    CHECK(set_toml_opencore("[gpu]\n", "b") == "[gpu]\n");                     // nothing to switch

    CHECK(is_macos27_or_later("27.2\n") && is_macos27_or_later("28.0") && !is_macos27_or_later("26.7.3") &&
          !is_macos27_or_later("") && !is_macos27_or_later("x27"));
    // Building 27 from 26: the steps' order and the script's lines.
    CHECK(build_step_index("preflight") == 0 && build_step_index("finish") == static_cast<int>(build_steps().size()) - 1);
    CHECK(build_step_index("laydown") > build_step_index("collections") && build_step_index("activate") < build_step_index("firstboot"));
    CHECK(build_step_index("nope") == -1);
    auto b = parse_build_output("x\nWSM27-BUILD: STARTED fetch\n", "fetch");
    CHECK(b.kind == BuildLine::Started);
    b = parse_build_output("WSM27-BUILD: OK sip REBOOT\r\n", "sip");
    CHECK(b.kind == BuildLine::Ok && b.reboot);
    b = parse_build_output("WSM27-BUILD: OK sip\n", "sip");
    CHECK(b.kind == BuildLine::Ok && !b.reboot);
    b = parse_build_output("WSM27-BUILD: RUNNING laydown copying system\nWSM27-BUILD: FAIL laydown exit 3: no space\n", "laydown");
    CHECK(b.kind == BuildLine::Fail && b.detail == "exit 3: no space");
    CHECK(parse_build_output("WSM27-BUILD: OK fetch\n", "stage").kind == BuildLine::None);   // another step's line
    CHECK(parse_build_output("WSM27-BUILD: MAYBE stage\n", "stage").kind == BuildLine::None);
#ifdef _WIN32
    CHECK(work_disk_extra_args("D:\\WSM,x\\work.qcow2") ==
          "-drive 'file=D:/WSM,,x/work.qcow2,if=none,id=wsmwork,format=qcow2,cache=writeback' -device virtio-blk-pci,drive=wsmwork");
#else
    CHECK(work_disk_extra_args("/data/WSM,x/work.qcow2") ==
          "-drive 'file=/data/WSM,,x/work.qcow2,if=none,id=wsmwork,format=qcow2,cache=writeback' -device virtio-blk-pci,drive=wsmwork");
    CHECK(work_disk_extra_args("/a\\b's/w").find("-drive 'file=/a\\b'\\''s/w,if=none") == 0);   // a backslash is part of the name
    if (int rc = sparse_copy_tests()) return rc;
#endif
    const auto st = build_state_json("laydown", "failed", "SHA \"x\"\nline2");
    CHECK(build_state_field(st, "step") == "laydown" && build_state_field(st, "state") == "failed");
    CHECK(build_state_field(st, "error") == "SHA \"x\"\nline2" && build_state_field(st, "detail").empty());
    std::cout << "ok\n";
    return 0;
}
