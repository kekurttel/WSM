// The PC's keyboard layout handed to macOS: xkb's names to macOS's.
#include "wsm/host_keyboard.hpp"

#include <cstdio>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "Host keyboard test failed at %d: %s\n", __LINE__, #x); return 1; } } while (0)

using namespace wsm::runtime;

int main() {
    CHECK(mac_keyboard("Spanish (Latin American)").layout == "LatinAmerican" && mac_keyboard("Spanish (Latin American)").iso);
    CHECK(mac_keyboard("Spanish").layout == "Spanish-ISO");
    CHECK(mac_keyboard("English (US)").layout == "ABC" && !mac_keyboard("English (US)").iso);
    CHECK(mac_keyboard("English (US, intl., with dead keys)").layout == "USInternational-PC");
    CHECK(mac_keyboard("Turkish").layout == "Turkish-QWERTY-PC");
    // Other accents, the same keys.
    CHECK(mac_keyboard("Spanish (Latin American, dead tilde)").layout == "LatinAmerican");
    CHECK(mac_keyboard("Spanish (Latin American, no dead keys)").layout == "LatinAmerican");
    CHECK(mac_keyboard("Spanish (no dead keys)").layout == "Spanish-ISO");
    // Other keys, or letters in other places: macOS keeps its own.
    CHECK(mac_keyboard("Spanish (Latin American, Dvorak)").layout.empty());
    CHECK(mac_keyboard("Spanish (Dvorak)").layout.empty());
    CHECK(mac_keyboard("German").layout.empty());
    CHECK(mac_keyboard("French (no dead keys)").layout.empty());
    CHECK(mac_keyboard("").layout.empty() && mac_keyboard("no dead keys)").layout.empty() && mac_keyboard("Windows)").layout.empty());

    const std::string latam = guest_keyboard_command("Spanish (Latin American)");
    CHECK(latam.find("k=LatinAmerican;") != std::string::npos && latam.find("com.apple.keylayout.LatinAmerican\"") != std::string::npos);
    CHECK(latam.find("-int 41") != std::string::npos);
    CHECK(guest_keyboard_command("English (US)").find("keyboardtype") == std::string::npos);
    CHECK(guest_keyboard_command("German").empty() && guest_keyboard_command("x'; reboot; '").empty());
    std::puts("PASS: the PC's keyboard layout in macOS");
}
