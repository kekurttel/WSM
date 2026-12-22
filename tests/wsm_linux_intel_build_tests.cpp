// Finding the Intel build of an app in an entry of Homebrew's catalogue. No network.
#include "wsm/intel_build.hpp"

#include <iostream>

using namespace wsm::runtime;
#define CHECK(c) do { if (!(c)) { std::cerr << "line " << __LINE__ << ": " #c "\n"; return 1; } } while (0)

int main() {
    CHECK(cask_token("Visual Studio Code") == "visual-studio-code" && cask_token("ChatGPT") == "chatgpt");
    CHECK(cask_token("Notepad++") == "notepad-plus-plus" && cask_token("../x") == "x" && cask_token("世界").empty());
    const std::string sha(64, 'a');
    const std::string two = R"({"token":"chatgpt","url":"https://a.example/arm64.zip","sha256":"b","artifacts":[{"app":["ChatGPT.app"]},{"zap":[{"trash":["~/x"]}]}],
        "variations":{"golden_gate":{"url":"https://a.example/27.zip"},"tahoe":{"url":"https:\/\/a.example\/x64.zip","sha256":")" + sha + R"("}}})";
    auto b = intel_build_of_cask(two, "ChatGPT");
    CHECK(b.url == "https://a.example/x64.zip" && b.sha256 == sha && b.error.empty());
    CHECK(intel_build_of_cask(two, "Other").url.empty());   // the same short name, another app
    b = intel_build_of_cask(R"({"url":"https://a.example/universal.dmg","sha256":"no_check","artifacts":[{"app":["Chrome.app"]}]})", "Chrome");
    CHECK(b.url == "https://a.example/universal.dmg" && b.sha256.empty());
    CHECK(intel_build_of_cask(R"({"url":"https://a.example/x-arm64.dmg","artifacts":[{"app":["X.app"]}]})", "X").url.empty());
    CHECK(intel_build_of_cask(R"({"url":"http://a.example/x.dmg","artifacts":[{"app":["X.app"]}]})", "X").url.empty());   // https only
    // A key inside another value is not the entry's own.
    CHECK(intel_build_of_cask(R"({"caveats":"\"url\":\"https://evil.example/x.dmg\"","artifacts":[{"app":["X.app"]}]})", "X").url.empty());
    for (const char* bad : {"", "{", "[]", "{\"artifacts\":", "{\"artifacts\":[{\"app\":[\"X.app\"]}],\"variations\":{\"tahoe\":"})
        CHECK(intel_build_of_cask(bad, "X").url.empty());
    std::cout << "ok\n";
}
