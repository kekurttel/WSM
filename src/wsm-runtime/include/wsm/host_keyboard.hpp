#pragma once
// The PC's keyboard layout handed to macOS. WSM sends the place of a key, so what it types is up to
// macOS's own layout: with its ABC, the ñ of a Spanish keyboard typed a semicolon and no accent worked.
#include <string>
#include <string_view>

namespace wsm::runtime {

struct MacKeyboard {
    std::string_view layout;   // com.apple.keylayout.<layout>; empty = leave macOS's as it is
    bool iso = false;          // has the 102nd key, beside the left Shift
};

// `xkb`: the layout's name in the xkb keymap ("Spanish (Latin American)"). Only layouts whose letters
// sit where they do on a US keyboard: letters are sent by what they type (KeyMapper::vk), so
// a German or French macOS layout would swap them a second time.
inline MacKeyboard mac_keyboard(std::string_view xkb) {
    struct Entry { std::string_view xkb; MacKeyboard mac; };
    static constexpr Entry kLayouts[] = {
        {"English (US)", {"ABC", false}},
        {"English (intl., with AltGr dead keys)", {"ABC", false}},
        {"English (US, intl., with dead keys)", {"USInternational-PC", false}},
        {"English (UK)", {"British-PC", true}},
        {"Spanish (Latin American)", {"LatinAmerican", true}},
        {"Spanish", {"Spanish-ISO", true}},
        {"Portuguese", {"Portuguese", true}},
        {"Italian", {"Italian-Pro", true}},
        {"Swedish", {"Swedish-Pro", true}},
        {"Norwegian", {"Norwegian", true}},
        {"Danish", {"Danish", true}},
        {"Finnish", {"Finnish", true}},
        {"Polish", {"PolishPro", false}},
        {"Turkish", {"Turkish-QWERTY-PC", true}},
    };
    for (const auto& e : kLayouts) if (xkb == e.xkb) return e.mac;
    // The same keys with other accents: "Spanish (no dead keys)", "Spanish (Latin American, dead tilde)".
    std::string name(xkb);
    for (std::string_view variant : {"no dead keys", "dead tilde", "Windows"}) {
        const auto at = name.rfind(std::string(variant) + ")");
        if (at == std::string::npos || at < 2 || at + variant.size() + 1 != name.size()) continue;
        name.resize(at - 2);                               // " (" or ", "
        if (xkb[at - 2] == ',') name += ')';
        for (const auto& e : kLayouts) if (name == e.xkb) return e.mac;
        break;
    }
    return {};
}

// Selects it inside macOS, once per layout: one the user picks in macOS stays until the PC's own
// changes. Empty when macOS has none for it.
// On an ANSI keyboard, which setup makes WSM's, macOS types the same with the 102nd key (<> on most) as with the one
// under Esc. It reads the keyboard's type as it starts, so that key is right from the next start on.
inline std::string guest_keyboard_command(std::string_view xkb) {
    const MacKeyboard mac = mac_keyboard(xkb);
    if (mac.layout.empty()) return {};
    return "m=~/Library/WSM/keyboard; k=" + std::string(mac.layout) + "; [ x$(cat $m 2>/dev/null) = x$k ] && exit 0; "
           "osascript -l JavaScript -e 'ObjC.import(\"Carbon\"); var d = $.NSMutableDictionary.alloc.init; "
           "d.setObjectForKey($(\"com.apple.keylayout." + std::string(mac.layout) + "\"), $(\"TISPropertyInputSourceID\")); "
           "var s = ObjC.castRefToObject($.TISCreateInputSourceList(d, true)).objectAtIndex(0); "
           "if ($.TISEnableInputSource(s) || $.TISSelectInputSource(s)) throw \"refused\"' >/dev/null || exit 1; " +
           (mac.iso ? "sudo -n defaults write /Library/Preferences/com.apple.keyboardtype keyboardtype -dict-add 1-1575-0 -int 41; " : "") +
           "mkdir -p ~/Library/WSM && echo $k > $m";
}

} // namespace wsm::runtime
