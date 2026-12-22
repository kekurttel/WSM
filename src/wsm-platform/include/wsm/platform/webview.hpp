#pragma once
// WSM Manager's window: WebKitGTK showing the pages wsmd serves.
#include <functional>
#include <memory>
#include <string>

namespace wsm::platform {

struct WebViewOptions {
    std::string app_id = "io.github.mxhm11cr.WSM";
    std::string title = "WSM";
    std::string url;
    std::string allowed_origin;   // other addresses open in the default browser
    std::string profile_dir;
    int width = 1240, height = 820;
};
// Runs the window until it is closed; the program's exit code. on_ready gets a function that runs
// JavaScript in the page and may be called from any thread.
int run_webview(const WebViewOptions& options,
                std::function<void(std::function<void(std::string)>)> on_ready = {},
                std::function<void(std::string)> on_message = {});

} // namespace wsm::platform
