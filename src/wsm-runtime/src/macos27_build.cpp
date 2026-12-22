#include "wsm/macos27_build_runner.hpp"
#include "wsm/event_log.hpp"
#include "wsm/macos27.hpp"
#include "wsm/opencore_switch.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/window_streamer.hpp"

#include "wsm/paths.hpp"
#include "wsm/platform/system.hpp"

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#else
#include "wsm/platform/dirs.hpp"
#endif

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace wsm::runtime {

using wsm::core::np;
using wsm::platform::sleep_ms;

namespace {

std::string read_text(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

int64_t now_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The guest scripts the build copies into macOS (one folder: wsm27-build.sh calls the others).
const char* const kGuestFiles[][2] = {
    {"macos27", "wsm27-build.sh"},
    {"macos27", "first-login-watchdog.sh"},
    {"macos27", "wsm27-tune.sh"},
    {"macos27", "wsm27-remove-26.sh"},
    {"macos27", "wsm27-apps.sh"},
    {"macos27", "com.wsm.firstlogin.plist"},
    {"provision", "wsm-offline-setup.sh"},
};
constexpr const char* kGuestDir = "Library/Caches/WSM/macos27";

} // namespace

Macos27Builder::Macos27Builder(std::string wsm_root, RuntimeHost& runtime, WindowStreamer& streamer)
    : root_(std::move(wsm_root)), runtime_(runtime), streamer_(streamer) {
    const std::string saved = read_text(config(kBuildState));
    step_ = build_state_field(saved, "step");
    state_ = build_state_field(saved, "state");
    error_ = build_state_field(saved, "error");
    detail_ = build_state_field(saved, "detail");
}

Macos27Builder::~Macos27Builder() {
    if (worker_.joinable()) worker_.detach();
}

std::string Macos27Builder::config(const std::string& name) const {
    return root_ + np("\\runtime\\config\\") + name;
}

void Macos27Builder::save(const std::string& step, const std::string& state, const std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    step_ = step; state_ = state; error_ = err;
    if (state != "running") detail_.clear();
    std::ofstream(config(kBuildState), std::ios::trunc) << build_state_json(step_, state_, error_, detail_) << "\n";
    wsm::core::LogTo(root_, "runtime.log", state == "failed" ? wsm::core::LogLevel::Error : wsm::core::LogLevel::Info, "macos27")
        << "macOS 27 build: " << step << " " << state << (err.empty() ? "" : ": " + err) << "\n";
}

void Macos27Builder::set_detail(const std::string& d) {
    std::lock_guard<std::mutex> l(mu_);
    detail_ = d.substr(0, 200);
}

std::string Macos27Builder::status_json() const {
    std::lock_guard<std::mutex> l(mu_);
    const int i = build_step_index(step_);
    const std::string label = i >= 0 ? build_steps()[static_cast<size_t>(i)].label : "";
    const bool on26 = macos26_active(runtime_.vm_dir());
    const std::string apps = trim(read_text(config(kAppsState)));
    return "{\"busy\":" + std::string(busy_.load() ? "true" : "false") + ",\"job\":\"" + build_json_escape(busy_.load() ? job_ : "") +
           "\",\"job_error\":\"" + build_json_escape(job_error_) + "\",\"on26\":" + (on26 ? "true" : "false") +
           ",\"can_go_26\":" + (has_macos26() ? "true" : "false") + ",\"apps\":" + (apps.empty() ? "null" : apps) + ",\"step\":\"" + build_json_escape(step_) +
           "\",\"index\":" + std::to_string(i) + ",\"count\":" + std::to_string(build_steps().size()) +
           ",\"label\":\"" + build_json_escape(label) + "\",\"state\":\"" + build_json_escape(state_) +
           "\",\"error\":\"" + build_json_escape(error_) + "\",\"detail\":\"" + build_json_escape(detail_) + "\"}";
}

bool Macos27Builder::start(std::string& err) {
    if (busy_.exchange(true)) { err = "WSM is already working on macOS 27."; return false; }
    int from = 0;
    {
        std::lock_guard<std::mutex> l(mu_);
        if (state_ == "done") { busy_ = false; err = "macOS 27 is already built."; return false; }
        if (state_ == "failed" || state_ == "running") from = std::max(0, build_step_index(step_));
    }
    { std::lock_guard<std::mutex> l(mu_); job_ = "build"; job_error_.clear(); }
    if (worker_.joinable()) worker_.join();
    std::ofstream(config(kBuildMarker)) << "building\n";
    worker_ = std::thread([this, from] { run(from); });
    return true;
}

void Macos27Builder::resume_if_interrupted() {
    bool running;
    { std::lock_guard<std::mutex> l(mu_); running = state_ == "running"; }
    std::string err;
    if (running) start(err);
}

void Macos27Builder::run(int from) {
    const auto& steps = build_steps();
    // Back on 26 after a first start of 27 that failed: the steps from there on need 27's files.
    if (macos26_active(runtime_.vm_dir())) {
        std::string err;
        set_detail("Shutting down macOS");
        if (!stop_macos(err) || !runtime_.switch_macos(false, err)) {
            save(steps[static_cast<size_t>(from)].id, "failed", err);
            std::error_code ec;
            fs::remove(config(kBuildMarker), ec);
            busy_ = false;
            return;
        }
    }
    for (size_t i = static_cast<size_t>(from); i < steps.size(); ++i) {
        const auto& s = steps[i];
        save(s.id, "running", "");
        set_detail("");
        std::string err;
        const bool ok = s.guest ? guest_step(static_cast<int>(i), err) : host_step(s.id, err);
        if (!ok) {
            // The step's whole output from macOS, in logs\macos27\<step>.log: the error shown is
            // only its last lines.
            if (s.guest) {
                std::string out;
                streamer_.guest_exec(std::string("sudo -n bash ~/") + kGuestDir + "/" + kBuildScript + " log " + s.id, &out, 60000);
                if (!out.empty()) {
                    std::error_code dec;
                    fs::create_directories(root_ + np("\\logs\\macos27"), dec);
                    const std::string tail = out.size() > (2u << 20) ? out.substr(out.size() - (2u << 20)) : out;
                    std::ofstream(root_ + np("\\logs\\macos27\\") + s.id + ".log", std::ios::binary | std::ios::trunc)
                        << "Saved " << wsm::core::log_timestamp() << " after the step failed: " << err << "\n\n" << tail;
                }
            }
            save(s.id, "failed", err.empty() ? "The step stopped without a reason." : err);
            std::error_code ec;
            fs::remove(config(kBuildMarker), ec);
            busy_ = false;
            return;
        }
    }
    save("finish", "done", "");
    std::error_code ec;
    fs::remove(config(kBuildMarker), ec);
    busy_ = false;
}

bool Macos27Builder::wait_ssh(int minutes, std::string* version) {
    const int64_t until = now_s() + minutes * 60;
    while (now_s() < until) {
        std::string v;
        if (streamer_.guest_exec("sw_vers -productVersion", &v, 20000) == 0 && !trim(v).empty()) {
            if (version) *version = trim(v);
            return true;
        }
        sleep_ms(10000);
    }
    return false;
}

bool Macos27Builder::reboot(std::string& err) {
    set_detail("Restarting macOS");
    streamer_.guest_exec("sudo -n shutdown -h now", nullptr, 15000);
    if (!runtime_.shutdown(err)) return false;
    if (!runtime_.ensure_running(err)) return false;
    return true;
}

bool Macos27Builder::copy_scripts(std::string& err) {
    if (streamer_.guest_exec(std::string("mkdir -p ~/") + kGuestDir, nullptr, 30000) != 0) {
        err = "WSM couldn't reach macOS over SSH.";
        return false;
    }
    for (const auto& f : kGuestFiles) {
        const std::string local = wsm::core::wsm_asset(root_, std::string("src/wsm-guest/") + f[0] + "/" + f[1]);
        if (!fs::exists(local)) { err = std::string("WSM's file ") + f[1] + " is missing; reinstall WSM."; return false; }
        if (!streamer_.copy_to_guest(local, std::string(kGuestDir) + "/" + f[1])) {
            err = std::string("WSM couldn't copy ") + f[1] + " into macOS.";
            return false;
        }
    }
    return true;
}

bool Macos27Builder::guest_step(int index, std::string& err) {
    const BuildStep& s = build_steps()[static_cast<size_t>(index)];
    const std::string script = std::string("sudo -n bash ~/") + kGuestDir + "/" + kBuildScript + " ";
    const int64_t until = now_s() + s.minutes * 60;
    // macOS may still be starting (SSH up, sudo slow) or busy: a few tries before giving up.
    std::string version;
    if (!wait_ssh(15, &version)) { err = "macOS didn't answer over SSH."; return false; }
    if (!is_macos27_or_later(version) && version.rfind("26.", 0) != 0) {
        err = "macOS 27 is built from macOS 26; this runtime runs macOS " + version + ".";
        return false;
    }
    if (!copy_scripts(err)) return false;
    if (std::string(s.id) == "laydown") offer_windows_ipsw();
    bool restarted = false;
    for (int attempt = 0;; ++attempt) {
        std::string out;
        streamer_.guest_exec(script + s.id, &out, s.background ? 120000 : static_cast<uint32_t>(s.minutes) * 60000);
        BuildLine line = parse_build_output(out, s.id);
        if (line.kind == BuildLine::None) {
            if (attempt >= 3 || now_s() > until) {
                err = "macOS didn't run WSM's build script (" + trim(out).substr(0, 160) + ").";
                return false;
            }
            sleep_ms(30000);
            wait_ssh(15, nullptr);
            continue;
        }
        if (line.kind == BuildLine::Fail) { err = line.detail; return false; }
        if (line.kind == BuildLine::Ok) {
            if (line.reboot) {
                // sip: the relaxed setting applies from the next start; run the step again then,
                // and it reports a plain OK.
                if (attempt >= 2) { err = "macOS kept the old start-up setting after a restart."; return false; }
                if (!reboot(err)) return false;
                if (!wait_ssh(30, nullptr)) { err = "macOS didn't come back after the restart."; return false; }
                continue;
            }
            return true;
        }
        // Started or already running in the background: poll its status.
        for (;;) {
            if (now_s() > until) { err = "The step took far longer than expected."; return false; }
            sleep_ms(30000);
            std::string st;
            if (streamer_.guest_exec(script + "status " + s.id, &st, 60000) != 0 && st.empty()) {
                set_detail("Waiting for macOS to answer");
                continue;
            }
            BuildLine p = parse_build_output(st, s.id);
            if (p.kind == BuildLine::Running) { set_detail(p.detail); continue; }
            if (p.kind == BuildLine::Ok) return true;
            if (p.kind == BuildLine::Fail) {
                // "stopped without a result": macOS restarted under it (Windows slept, WSM was
                // closed); run it once more, it carries on from its own files.
                if (!restarted && p.detail.find("without a result") != std::string::npos) { restarted = true; break; }
                err = p.detail;
                return false;
            }
        }
    }
}

// ---- Which macOS starts, and 26's apps in 27.

bool Macos27Builder::begin_job(const char* job, std::string& err) {
    if (busy_.exchange(true)) { err = "WSM is already working on macOS 27. Wait until it has finished."; return false; }
    { std::lock_guard<std::mutex> l(mu_); job_ = job; job_error_.clear(); detail_.clear(); }
    if (worker_.joinable()) worker_.join();
    return true;
}

void Macos27Builder::end_job(const std::string& err) {
    std::string job;
    { std::lock_guard<std::mutex> l(mu_); job = job_; job_error_ = err; detail_.clear(); }
    wsm::core::LogTo(root_, "runtime.log", err.empty() ? wsm::core::LogLevel::Info : wsm::core::LogLevel::Error, "macos27")
        << "macOS 27 " << job << ": " << (err.empty() ? "done" : err) << "\n";
    busy_ = false;
}

bool Macos27Builder::has_macos26() const {
    return macos26_on_disk() && !kept_opencore(runtime_.vm_dir(), "26").empty();
}

bool Macos27Builder::macos26_on_disk() const {
    if (!runtime_.is_macos27()) return false;
    const std::string j = read_text(config("macos27.json"));
    // Checked from inside 27, or removed there. The answer from before 27 first ran says nothing.
    if (j.find("\"removed\":true") != std::string::npos) return false;
    return !(j.find("\"macos27\":true") != std::string::npos && j.find("\"has26\":false") != std::string::npos &&
             j.find("\"error\":\"\"") != std::string::npos);
}

void Macos27Builder::write_switch_state(bool is26, const std::string& version) {
    std::ofstream(config("macos27.json"), std::ios::trunc)
        << "{\"checked\":true,\"macos27\":" << (is26 ? "false" : "true") << ",\"version\":\"" << build_json_escape(version)
        << "\",\"has26\":true,\"frees_mb\":0,\"removed\":false,\"recovery_kept\":false,\"recovery_file\":"
        << (fs::exists(runtime_.vm_dir() + np("\\") + kRecoveryOpenCore) ? "true" : "false") << ",\"error\":\"\"}\n";
}

// Asked over SSH first (the power button alone can wait on a dialog nobody sees). Never by force.
bool Macos27Builder::stop_macos(std::string& err) {
    for (int i = 0; i < 3; ++i) {
        if (!runtime_.status().pid) return true;
        std::string e;
        if (runtime_.status().state == RtState::Paused) runtime_.resume(e);
        streamer_.guest_exec("sudo -n shutdown -h now", nullptr, 15000);
        if (runtime_.shutdown(e) && !runtime_.status().pid) return true;
        err = e;
    }
    if (err.empty()) err = "macOS didn't shut down.";
    return false;
}

bool Macos27Builder::start_switch(bool to26, std::string& err) {
    if (to26 && !has_macos26()) { err = "macOS 26 isn't on this runtime's disk any more."; return false; }
    if (!to26 && !macos26_active(runtime_.vm_dir())) { err = "This runtime already starts macOS 27."; return false; }
    if (!to26 && runtime_.graphics() != "reims-vgpu") {
        err = "macOS 27 needs GPU acceleration. Switch Settings > Graphics to GPU first."; return false;
    }
    if (!begin_job(to26 ? "to26" : "to27", err)) return false;
    worker_ = std::thread([this, to26] { run_switch(to26); });
    return true;
}

void Macos27Builder::run_switch(bool to26) {
    std::string err, version;
    const std::string before = read_text(config("macos27.json"));
    const std::string name = to26 ? "macOS 26" : "macOS 27";
    set_detail("Shutting down macOS");
    if (!stop_macos(err) || !runtime_.switch_macos(to26, err)) {
        std::string e;
        runtime_.ensure_running(e);
        end_job(err);
        return;
    }
    write_switch_state(to26, "");
    set_detail("Starting " + name);
    bool ok = runtime_.ensure_running(err);
    if (ok && !wait_ssh(to26 ? 30 : 60, &version)) { ok = false; err = name + " didn't finish starting."; }
    if (ok && is_macos27_or_later(version) == to26) { ok = false; err = "macOS " + version + " started instead of " + name + "."; }
    if (ok) {
        write_switch_state(to26, version);
        end_job("");
        return;
    }
    // Back to the one that worked.
    set_detail(std::string("Starting ") + (to26 ? "macOS 27" : "macOS 26") + " again");
    std::string e;
    if (stop_macos(e) && runtime_.switch_macos(!to26, e)) {
        std::ofstream(config("macos27.json"), std::ios::trunc) << before;
        if (before.empty()) write_switch_state(!to26, "");
        runtime_.ensure_running(e);
        err += std::string(" WSM went back to ") + (to26 ? "macOS 27." : "macOS 26.");
    } else {
        err += " WSM couldn't go back: " + e;
    }
    end_job(err);
}

bool Macos27Builder::start_apps(std::string& err) {
    if (!runtime_.is_macos27()) { err = "Start macOS 27 first."; return false; }
    if (!macos26_on_disk()) { err = "macOS 26 isn't on this runtime's disk any more."; return false; }
    if (!streamer_.watching()) { err = "Start macOS first."; return false; }
    if (!begin_job("apps", err)) return false;
    worker_ = std::thread([this] { run_apps(); });
    return true;
}

void Macos27Builder::bring_apps_if_due() {
    if (busy_.load() || !streamer_.watching() || fs::exists(config(kAppsState)) || !runtime_.is_macos27()) return;
    const std::string j = read_text(config("macos27.json"));
    if (j.find("\"macos27\":true") == std::string::npos || j.find("\"has26\":true") == std::string::npos) return;
    std::string err;
    start_apps(err);
}

void Macos27Builder::run_apps() {
    auto finish = [this](const AppsReport& r) {
        std::ofstream(config(kAppsState), std::ios::trunc)
            << "{\"ok\":" << (r.kind == AppsReport::Done ? "true" : "false") << ",\"brought\":" << r.brought
            << ",\"no_room\":\"" << build_json_escape(r.no_room) << "\",\"failed\":\"" << build_json_escape(r.failed)
            << "\",\"error\":\"" << build_json_escape(r.kind == AppsReport::Done ? "" : r.detail) << "\"}\n";
        wsm::core::LogTo(root_, "runtime.log", r.kind == AppsReport::Done ? wsm::core::LogLevel::Info : wsm::core::LogLevel::Warn, "macos27")
            << "macOS 27 apps: " << r.brought << " brought; no room: " << r.no_room << "; failed: " << r.failed << "; " << r.detail << "\n";
        std::lock_guard<std::mutex> l(mu_);
        detail_.clear();
        busy_ = false;
    };
    AppsReport r;
    r.kind = AppsReport::Fail;
    std::string err;
    if (!copy_scripts(err)) { r.detail = err; finish(r); return; }
    // What is copied grows the runtime's file on Windows: 30 GB stay free on its drive.
    std::error_code ec;
    const auto space = fs::space(runtime_.vm_dir(), ec);
    const uint64_t free_gb = ec ? 0 : space.available >> 30, most = free_gb > 30 ? free_gb - 30 : 0;
    const std::string script = std::string("sudo -n bash ~/") + kGuestDir + "/" + kAppsScript + " ";
    std::string out;
    streamer_.guest_exec(script + "start " + std::to_string(most), &out, 120000);
    AppsReport started = parse_apps_output(out);
    if (started.kind != AppsReport::Running) {
        r.detail = started.detail.empty() ? "macOS didn't run WSM's script (" + trim(out).substr(0, 160) + ")." : started.detail;
        finish(r);
        return;
    }
    const int64_t until = now_s() + 6 * 3600;
    int silent = 0;
    while (now_s() < until) {
        sleep_ms(10000);
        out.clear();
        streamer_.guest_exec(script + "status", &out, 60000);
        const AppsReport p = parse_apps_output(out);
        if (p.kind == AppsReport::None) {
            // macOS was shut down or restarted meanwhile: no result is written, so WSM tries again
            // by itself the next time macOS 27 runs. What was copied stays.
            if (!runtime_.status().pid || ++silent > 60) { end_job("macOS stopped before its apps were copied."); return; }
            continue;
        }
        silent = 0;
        if (p.kind == AppsReport::Running) { set_detail(p.detail); continue; }
        finish(p);
        return;
    }
    r.detail = "Copying took far longer than expected.";
    finish(r);
}

void Macos27Builder::offer_windows_ipsw() {
#ifdef _WIN32
    PWSTR p = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p)) && p) dir = p;
    CoTaskMemFree(p);
    if (dir.empty()) return;
#else
    const fs::path dir = wsm::platform::user_dir("DOWNLOAD");
#endif
    std::error_code ec;
    const fs::path file = fs::path(dir) / kIpswName;
    if (fs::file_size(file, ec) != kIpswBytes || ec) return;
    std::string local;
    try { local = file.string(); } catch (...) { return; }   // not representable in the ANSI code page
    // Already there, or the download in macOS has finished: nothing to copy.
    const std::string in = "/Volumes/WSMWork/ipsw-from-windows", name = kIpswName;
    if (streamer_.guest_exec("sudo -n test \"$(sudo -n stat -f %z /Volumes/WSMWork/laydown/" + name + ")\" = " + std::to_string(kIpswBytes), nullptr, 30000) == 0) return;
    if (streamer_.guest_exec("test \"$(stat -f %z " + in + "/" + name + ")\" = " + std::to_string(kIpswBytes), nullptr, 30000) == 0) return;
    if (streamer_.guest_exec("sudo -n mkdir -p " + in + " && sudo -n chown wsm " + in, nullptr, 30000) != 0) return;
#ifdef _WIN32
    set_detail("Copying macOS 27 from Windows' Downloads folder");
#else
    set_detail("Copying macOS 27 from this PC's Downloads folder");
#endif
    streamer_.copy_to_guest(local, in + "/" + name);   // checked by size, then by SHA-256, in macOS
}

bool Macos27Builder::host_step(const std::string& id, std::string& err) {
    const std::string vm_dir = runtime_.vm_dir();
    if (id == "preflight") {
        if (runtime_.status().state == RtState::NotInstalled || !fs::exists(config("runtime-ready.json"))) {
            err = "Set up macOS first."; return false;
        }
        if (runtime_.graphics() != "reims-vgpu") {
            err = "macOS 27 needs GPU acceleration. Switch Settings > Graphics to GPU first."; return false;
        }
        std::error_code ec;
        const auto space = fs::space(vm_dir, ec);
        uint64_t have = ec ? 0 : space.available;
        if (runtime_.has_work_disk()) have += fs::file_size(vm_dir + np("\\") + kWorkDisk, ec);
        if (have < kBuildFreeGiB << 30) {
            err = "macOS 27 needs about " + std::to_string(kBuildFreeGiB) + " GB free on the runtime's drive (" +
                  std::to_string(have >> 30) + " GB free).";
            return false;
        }
        if (!runtime_.ensure_running(err)) return false;
        std::string version;
        if (!wait_ssh(20, &version)) { err = "macOS didn't answer over SSH."; return false; }
        if (is_macos27_or_later(version)) { err = "This runtime already runs macOS " + version + "."; return false; }
        if (version.rfind("26.", 0) != 0) { err = "macOS 27 is built from macOS 26; this runtime runs macOS " + version + "."; return false; }
        return true;
    }
    if (id == "workdisk") {
        if (runtime_.has_work_disk()) return true;
        set_detail("Shutting down macOS");
        streamer_.guest_exec("sudo -n shutdown -h now", nullptr, 15000);
        if (!runtime_.shutdown(err)) return false;
        // 26's OpenCore configuration, kept for Recovery: activation makes 27's the active one.
        std::error_code ec;
        const std::string rec = vm_dir + np("\\") + kRecoveryOpenCore;
        // After a GPU driver update the one in use is reims-ctl's raw opencore.img, and the qcow2 is
        // older: keep the one in use as well. It is the one 26 starts with again.
        const std::string active = toml_opencore(read_vm_toml(vm_dir));
        if (opencore_is_raw(active) && fs::exists(vm_dir + np("\\") + active) && active != "opencore-26.img" &&
            !copy_whole(vm_dir + np("\\") + active, vm_dir + np("\\opencore-26.img"))) {
            err = "WSM couldn't keep a copy of macOS 26's start-up files."; return false;
        }
        if (!fs::exists(rec)) {
            const std::string from = active.empty() || opencore_is_raw(active) ? "opencore.qcow2" : active;
            fs::copy_file(vm_dir + np("\\") + from, rec, ec);
            if (ec) { err = "WSM couldn't keep a copy of macOS 26's start-up files."; return false; }
        }
        if (!runtime_.set_work_disk(true, err)) return false;
        if (!runtime_.ensure_running(err)) return false;
        if (!wait_ssh(30, nullptr)) { err = "macOS didn't come back with the work disk."; return false; }
        return true;
    }
    if (id == "firstboot") {
        std::string version;
        if (wait_ssh(1, &version) && is_macos27_or_later(version)) return true;   // resumed after it booted
        if (!reboot(err)) return false;
        set_detail("macOS 27 starts slowly the first time (up to an hour on a hard disk)");
        if (!wait_ssh(90, &version)) { err = "macOS 27 didn't finish starting."; return false; }
        if (!is_macos27_or_later(version)) {
            err = "macOS " + version + " started instead of macOS 27. macOS 26 still works; send WSM's diagnostics.";
            return false;
        }
        return true;
    }
    if (id == "finish") {
        std::string version;
        if (!wait_ssh(30, &version) || !is_macos27_or_later(version)) {
            if (!runtime_.has_work_disk()) return true;   // finished already, macOS just not up
            err = "macOS 27 isn't running."; return false;
        }
        // The performance profile (services a VM doesn't need) and the mounts 27 skips.
        set_detail("Tuning macOS 27");
        std::string out;
        streamer_.guest_exec("sudo -n bash /Library/WSM/wsm27-tune.sh", &out, 30 * 60000);
        std::ofstream(root_ + np("\\logs\\macos27-tune.log"), std::ios::trunc) << out;
        set_detail("Removing the work disk");
        streamer_.guest_exec("sudo -n shutdown -h now", nullptr, 15000);
        if (!runtime_.shutdown(err)) return false;
        if (!runtime_.set_work_disk(false, err)) return false;
        std::ofstream(config("macos27.json"), std::ios::trunc)
            << "{\"checked\":true,\"macos27\":true,\"version\":\"" << build_json_escape(version)
            << "\",\"has26\":true,\"frees_mb\":0,\"removed\":false,\"recovery_kept\":false,\"recovery_file\":"
            << (fs::exists(vm_dir + np("\\") + kRecoveryOpenCore) ? "true" : "false") << ",\"error\":\"\"}\n";
        std::string e2;
        runtime_.ensure_running(e2);
        return true;
    }
    err = "Unknown step " + id + ".";
    return false;
}

} // namespace wsm::runtime
