// wsmlaunch: Exec= of every Mac app's .desktop file.
//
// It makes sure WSM's service is running, asks it to open the app (the service wakes the macOS
// runtime when it is asleep), and returns. If something goes wrong it says so in a dialog.
//
//   wsmlaunch <bundle-id> [file...]    open an installed Mac app, with these documents
//   wsmlaunch --install <file>         install a .dmg/.pkg/.zip/.app
//   wsmlaunch --background             start WSM's service at sign-in (warms the runtime)
#include "service_client.hpp"

#include "wsm/platform/dialogs.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>

namespace {
namespace fs = std::filesystem;
using namespace wsm;

int fail(const std::string& message, int code = 1) {
    std::cerr << "wsmlaunch: " << message << "\n";
    platform::show_message("WSM", message, true);
    return code;
}

bool refused(const client::Answer& a) { return a.status != 200 || a.body.find("\"ok\":false") != std::string::npos; }
std::string reason(const client::Answer& a, const std::string& otherwise) {
    const std::string e = client::json_text(a.body, "error");
    return e.empty() ? otherwise : e;
}

// zenity's progress window where there is one, else a notification. Closing it changes nothing: the
// service does the work.
class Progress {
public:
    explicit Progress(const std::string& name) {
        platform::SpawnOptions o;
        o.argv = {"zenity", "--progress", "--title=WSM", "--text=Installing", "--percentage=0", "--auto-close", "--width=420"};
        o.in = platform::Stdio::Pipe;
        if (!platform::env("WAYLAND_DISPLAY").empty() || !platform::env("DISPLAY").empty()) window_ = platform::Process::spawn(o);
        if (window_) return;
        platform::notify("WSM", "Installing " + name + ". The app opens when it's ready.");
    }
    ~Progress() {
        if (!window_) return;
        window_.close_stdin();
        window_.terminate();
        window_.wait(2000);
    }
    void show(int percent, std::string stage) {
        if (!window_ || (percent == percent_ && stage == stage_)) return;
        percent_ = percent;
        stage_ = stage;
        // The text is markup there.
        std::string text;
        for (char c : stage) text += c == '&' ? "&amp;" : c == '<' ? "&lt;" : c == '\n' ? " " : std::string(1, c);
        const std::string line = std::to_string(std::min(percent, 99)) + "\n# " + text + "\n";
        window_.write(line.data(), line.size());
    }
private:
    platform::Process window_;
    int percent_ = -1;
    std::string stage_;
};

int install(const std::string& given) {
    std::error_code ec;
    const fs::path file = given.rfind("file://", 0) == 0 ? fs::path(given) : fs::absolute(given, ec);
    const auto a = client::request("POST", "/api/apps/install", file.string(), 60000);
    if (!a) return fail("WSM's service didn't respond.");
    if (refused(a)) return fail(reason(a, "The app couldn't be installed."));
    client::Answer st;
    {
        Progress progress(file.filename().string());
        for (int silent = 0;;) {
            platform::sleep_ms(500);
            st = client::request("GET", "/api/apps/install/status");
            silent = st ? 0 : silent + 1;
            if (silent > 20) return fail("WSM's service stopped while it installed the app.");
            if (!st) continue;
            if (client::json_true(st.body, "done")) break;
            progress.show(static_cast<int>(client::json_number(st.body, "percent")), client::json_text(st.body, "stage"));
        }
    }
    return client::json_true(st.body, "ok") ? 0 : fail(reason(st, "The app couldn't be installed."));
}

int launch(const std::string& id) {
    // The user just clicked: the desktop's token lets the service bring the app's window to the front.
    std::string token = platform::env("XDG_ACTIVATION_TOKEN");
    if (token.empty()) token = platform::env("DESKTOP_STARTUP_ID");
    const bool sane = !token.empty() && token.size() < 512 && std::all_of(token.begin(), token.end(), [](unsigned char c) { return c > 32 && c < 127; });
    const auto a = client::request("POST", "/api/apps/launch", id, 10 * 60 * 1000, sane ? "X-WSM-Activation: " + token + "\r\n" : "");
    if (!a) return fail("The macOS runtime didn't respond. Open WSM to see what's wrong.");
    return refused(a) ? fail(reason(a, "The app couldn't be opened.")) : 0;
}

int open_app(const std::string& id, const std::vector<std::string>& files) {
    if (files.empty()) return launch(id);
    std::string list = id;
    for (const auto& f : files) {
        std::error_code ec;
        const fs::path file = fs::absolute(f, ec);
        if (ec || !fs::exists(file, ec) || file.string().find('\n') != std::string::npos) return fail("This file couldn't be found: " + f);
        list += "\n" + file.string();
    }
    const char* const failed = "WSM couldn't open the file in the app. Open it from Finder instead.";
    const auto started = client::request("POST", "/api/apps/open-files", list, 60000);
    if (refused(started)) return fail(reason(started, failed));
    const std::string job = "/api/apps/open-files?job=" + std::to_string(static_cast<uint64_t>(client::json_number(started.body, "job")));
    for (int silent = 0;;) {   // macOS may be starting, or asking the user whether WSM may use the shared folders
        platform::sleep_ms(300);
        const auto st = client::request("GET", job);
        silent = st ? 0 : silent + 1;
        if (silent > 20) return fail("WSM's service stopped while it opened the file.");
        if (st && !client::json_true(st.body, "running")) return refused(st) ? fail(reason(st, failed)) : 0;
    }
}

} // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty()) return fail("This shortcut doesn't name an app. Remove it and add the app again in WSM.", 2);
    std::string error;
    if (args[0] == "--background") {
        if (client::ensure_service(error)) return 0;
        std::cerr << "wsmlaunch: " << error << "\n";   // at sign-in: no dialog
        return 1;
    }
    const bool installing = args[0] == "--install" || args[0] == "open";
    if (installing && args.size() < 2) { std::cerr << "Usage: wsmlaunch --install <file>\n"; return 2; }
    if (!client::ensure_service(error)) return fail(error);
    return installing ? install(args[1]) : open_app(args[0], {args.begin() + 1, args.end()});
}
