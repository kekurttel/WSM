// The app menu and Desktop files WSM writes on Linux, in a throwaway HOME.
#include "wsm/shell_integration.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;
using namespace wsm::runtime;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

static std::string read(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

int main() {
    char dir[] = "/tmp/wsm-shell-XXXXXX";
    if (!mkdtemp(dir)) return 1;
    const fs::path home = dir, data = home / "data", config = home / "config", desktop = home / "Desktop";
    const fs::path programs = data / "applications";
    fs::create_directories(programs);
    fs::create_directories(config);
    fs::create_directories(desktop);
    setenv("HOME", dir, 1);
    setenv("XDG_DATA_HOME", data.c_str(), 1);
    setenv("XDG_DATA_DIRS", data.c_str(), 1);
    setenv("XDG_CONFIG_HOME", config.c_str(), 1);
    setenv("XDG_CACHE_HOME", (home / "cache").c_str(), 1);
    setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent", 1);   // gio must not reach the live session
    unsetenv("APPIMAGE");
    std::ofstream(config / "user-dirs.dirs") << "XDG_DESKTOP_DIR=\"$HOME/Desktop\"\n";

    CHECK(desktop_exec_argument("com.example.app") == "com.example.app");
    CHECK(desktop_exec_argument("two words") == "\"two words\"");
    CHECK(desktop_exec_argument("100%") == "\"100%%\"");
    CHECK(desktop_exec_argument("a$b") == "\"a\\\\$b\"");

    // Files that aren't WSM's, one of them under the name the app would take on the Desktop.
    const std::string theirs = "[Desktop Entry]\nType=Application\nName=Mine\nExec=true\n";
    std::ofstream(programs / "mine.desktop") << theirs;
    std::ofstream(desktop / "Text Edit.desktop") << theirs;

    std::string entry;
    CHECK(create_app_shortcuts_in("Text Edit", "com.example.textedit", "", programs, desktop, entry));
    const std::string text = read(entry);
    CHECK(fs::path(entry).parent_path() == programs);
    CHECK(text.rfind("[Desktop Entry]\n", 0) == 0);
    CHECK(text.find("\nName=Text Edit\n") != std::string::npos);
    CHECK(text.find(" com.example.textedit %F\n") != std::string::npos);
    CHECK(text.find("\nX-WSM-Bundle=com.example.textedit\n") != std::string::npos);
    CHECK(read(desktop / "Text Edit.desktop") == theirs);
    CHECK(fs::exists(desktop / "Text Edit (macOS).desktop"));

    CHECK(remove_all_desktop_integration() == 2);
    CHECK(!fs::exists(entry));
    CHECK(!fs::exists(desktop / "Text Edit (macOS).desktop"));
    CHECK(read(programs / "mine.desktop") == theirs);
    CHECK(read(desktop / "Text Edit.desktop") == theirs);

    std::error_code ec;
    fs::remove_all(home, ec);
    if (!failures) std::puts("wsm_linux_shell_tests passed");
    return failures ? 1 : 0;
}
