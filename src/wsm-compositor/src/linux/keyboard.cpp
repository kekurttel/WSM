#include "keyboard.hpp"
#include "wsm/platform/keys.hpp"

#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace wsm::compositor::host {

namespace {

// Keys that type nothing, by what the layout makes of them.
uint32_t vk_of_function_sym(xkb_keysym_t sym) {
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F24) return vk::F1 + (sym - XKB_KEY_F1);
    switch (sym) {
        case XKB_KEY_Return:            return vk::Return;
        case XKB_KEY_Tab:
        case XKB_KEY_ISO_Left_Tab:      return vk::Tab;
        case XKB_KEY_BackSpace:         return vk::Back;
        case XKB_KEY_Escape:            return vk::Escape;
        case XKB_KEY_space:             return vk::Space;
        case XKB_KEY_Delete:            return vk::Delete;
        case XKB_KEY_Insert:            return vk::Insert;
        case XKB_KEY_Home:              return vk::Home;
        case XKB_KEY_End:               return vk::End;
        case XKB_KEY_Prior:             return vk::Prior;
        case XKB_KEY_Next:              return vk::Next;
        case XKB_KEY_Left:              return vk::Left;
        case XKB_KEY_Up:                return vk::Up;
        case XKB_KEY_Right:             return vk::Right;
        case XKB_KEY_Down:              return vk::Down;
        case XKB_KEY_Clear:             return vk::Clear;
        case XKB_KEY_Shift_L:
        case XKB_KEY_Shift_R:           return vk::Shift;
        case XKB_KEY_Control_L:
        case XKB_KEY_Control_R:         return vk::Control;
        case XKB_KEY_Alt_L:
        case XKB_KEY_Alt_R:
        case XKB_KEY_Meta_L:
        case XKB_KEY_Meta_R:
        case XKB_KEY_ISO_Level3_Shift:
        case XKB_KEY_Mode_switch:       return vk::Menu;
        case XKB_KEY_Super_L:
        case XKB_KEY_Hyper_L:           return vk::LWin;
        case XKB_KEY_Super_R:
        case XKB_KEY_Hyper_R:           return vk::RWin;
        case XKB_KEY_Caps_Lock:         return vk::Capital;
        case XKB_KEY_Num_Lock:          return vk::NumLock;
        case XKB_KEY_Scroll_Lock:       return vk::Scroll;
        case XKB_KEY_Pause:
        case XKB_KEY_Break:             return vk::Pause;
        case XKB_KEY_Print:
        case XKB_KEY_Sys_Req:           return vk::Snapshot;
        case XKB_KEY_Menu:              return vk::Apps;
        case XKB_KEY_KP_Enter:          return vk::Return;
        case XKB_KEY_KP_Add:            return vk::Add;
        case XKB_KEY_KP_Subtract:       return vk::Subtract;
        case XKB_KEY_KP_Multiply:       return vk::Multiply;
        case XKB_KEY_KP_Divide:         return vk::Divide;
        case XKB_KEY_Henkan_Mode:       return vk::Convert;
        case XKB_KEY_Muhenkan:          return vk::NonConvert;
        case XKB_KEY_Hiragana_Katakana: return vk::Kana;
        case XKB_KEY_Zenkaku_Hankaku:   return vk::Kanji;
        case XKB_KEY_Hangul:            return vk::Hangul;
        case XKB_KEY_Hangul_Hanja:      return vk::Hanja;
        case XKB_KEY_XF86AudioMute:         return vk::VolumeMute;
        case XKB_KEY_XF86AudioLowerVolume:  return vk::VolumeDown;
        case XKB_KEY_XF86AudioRaiseVolume:  return vk::VolumeUp;
        case XKB_KEY_XF86AudioNext:         return vk::MediaNext;
        case XKB_KEY_XF86AudioPrev:         return vk::MediaPrev;
        case XKB_KEY_XF86AudioStop:         return vk::MediaStop;
        case XKB_KEY_XF86AudioPlay:
        case XKB_KEY_XF86AudioPause:        return vk::MediaPlayPause;
        default:                        return 0;
    }
}

// The number pad's double keys, as Num Lock (and Shift) have them now.
uint32_t vk_of_keypad_sym(xkb_keysym_t sym) {
    if (sym >= XKB_KEY_KP_0 && sym <= XKB_KEY_KP_9) return vk::Numpad0 + (sym - XKB_KEY_KP_0);
    switch (sym) {
        case XKB_KEY_KP_Insert:    return vk::Insert;
        case XKB_KEY_KP_End:       return vk::End;
        case XKB_KEY_KP_Down:      return vk::Down;
        case XKB_KEY_KP_Next:      return vk::Next;
        case XKB_KEY_KP_Left:      return vk::Left;
        case XKB_KEY_KP_Begin:     return vk::Clear;
        case XKB_KEY_KP_Right:     return vk::Right;
        case XKB_KEY_KP_Home:      return vk::Home;
        case XKB_KEY_KP_Up:        return vk::Up;
        case XKB_KEY_KP_Prior:     return vk::Prior;
        case XKB_KEY_KP_Delete:    return vk::Delete;
        case XKB_KEY_KP_Decimal:
        case XKB_KEY_KP_Separator: return vk::Decimal;
        default:                   return 0;
    }
}

struct Position { uint32_t evdev, code; };

constexpr Position kOemKeys[] = {
    {KEY_MINUS, vk::OemMinus}, {KEY_EQUAL, vk::OemPlus}, {KEY_LEFTBRACE, vk::Oem4}, {KEY_RIGHTBRACE, vk::Oem6},
    {KEY_SEMICOLON, vk::Oem1}, {KEY_APOSTROPHE, vk::Oem7}, {KEY_GRAVE, vk::Oem3}, {KEY_BACKSLASH, vk::Oem5},
    {KEY_COMMA, vk::OemComma}, {KEY_DOT, vk::OemPeriod}, {KEY_SLASH, vk::Oem2}, {KEY_102ND, vk::Oem102},
};
constexpr Position kDigitKeys[] = {
    {KEY_1, '1'}, {KEY_2, '2'}, {KEY_3, '3'}, {KEY_4, '4'}, {KEY_5, '5'},
    {KEY_6, '6'}, {KEY_7, '7'}, {KEY_8, '8'}, {KEY_9, '9'}, {KEY_0, '0'},
};
constexpr Position kLetterKeys[] = {
    {KEY_Q, 'Q'}, {KEY_W, 'W'}, {KEY_E, 'E'}, {KEY_R, 'R'}, {KEY_T, 'T'}, {KEY_Y, 'Y'}, {KEY_U, 'U'},
    {KEY_I, 'I'}, {KEY_O, 'O'}, {KEY_P, 'P'}, {KEY_A, 'A'}, {KEY_S, 'S'}, {KEY_D, 'D'}, {KEY_F, 'F'},
    {KEY_G, 'G'}, {KEY_H, 'H'}, {KEY_J, 'J'}, {KEY_K, 'K'}, {KEY_L, 'L'}, {KEY_Z, 'Z'}, {KEY_X, 'X'},
    {KEY_C, 'C'}, {KEY_V, 'V'}, {KEY_B, 'B'}, {KEY_N, 'N'}, {KEY_M, 'M'},
};
constexpr Position kKeypadKeys[] = {
    {KEY_KP0, vk::Numpad0}, {KEY_KP1, vk::Numpad0 + 1}, {KEY_KP2, vk::Numpad0 + 2}, {KEY_KP3, vk::Numpad0 + 3},
    {KEY_KP4, vk::Numpad0 + 4}, {KEY_KP5, vk::Numpad0 + 5}, {KEY_KP6, vk::Numpad0 + 6}, {KEY_KP7, vk::Numpad0 + 7},
    {KEY_KP8, vk::Numpad0 + 8}, {KEY_KP9, vk::Numpad9}, {KEY_KPDOT, vk::Decimal}, {KEY_KPCOMMA, vk::Decimal},
};

template<size_t N> uint32_t at(const Position (&table)[N], uint32_t evdev) {
    for (const auto& p : table) if (p.evdev == evdev) return p.code;
    return 0;
}

// Punctuation on a key that types a letter in the US layout (French AZERTY: "," right of N).
uint32_t vk_of_punctuation(xkb_keysym_t sym) {
    switch (sym) {
        case XKB_KEY_semicolon:    return vk::Oem1;
        case XKB_KEY_equal:        return vk::OemPlus;
        case XKB_KEY_comma:        return vk::OemComma;
        case XKB_KEY_minus:        return vk::OemMinus;
        case XKB_KEY_period:       return vk::OemPeriod;
        case XKB_KEY_slash:        return vk::Oem2;
        case XKB_KEY_grave:        return vk::Oem3;
        case XKB_KEY_bracketleft:  return vk::Oem4;
        case XKB_KEY_backslash:    return vk::Oem5;
        case XKB_KEY_bracketright: return vk::Oem6;
        case XKB_KEY_apostrophe:   return vk::Oem7;
        default:                   return 0;
    }
}

} // namespace

KeyMapper::KeyMapper() : context_(xkb_context_new(XKB_CONTEXT_NO_FLAGS)) {}

KeyMapper::~KeyMapper() {
    if (state_) xkb_state_unref(state_);
    if (keymap_) xkb_keymap_unref(keymap_);
    if (context_) xkb_context_unref(context_);
}

bool KeyMapper::load(const char* text) {
    if (!context_) return false;
    xkb_keymap* keymap = xkb_keymap_new_from_string(context_, text, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap) return false;
    xkb_state* state = xkb_state_new(keymap);
    if (!state) { xkb_keymap_unref(keymap); return false; }
    adopt(keymap, state);
    return true;
}

void KeyMapper::adopt(xkb_keymap* keymap, xkb_state* state) {
    if (state_) xkb_state_unref(state_);
    if (keymap_) xkb_keymap_unref(keymap_);
    keymap_ = keymap;
    state_ = state;
}

void KeyMapper::modifiers(uint32_t depressed, uint32_t latched, uint32_t locked,
                          uint32_t group_depressed, uint32_t group_latched, uint32_t group_locked) {
    if (state_) xkb_state_update_mask(state_, depressed, latched, locked, group_depressed, group_latched, group_locked);
}

uint32_t KeyMapper::base_sym(uint32_t evdev) const {
    const xkb_keycode_t key = evdev + 8;
    const xkb_layout_index_t layout = xkb_state_key_get_layout(state_, key);
    if (layout == XKB_LAYOUT_INVALID) return XKB_KEY_NoSymbol;
    const xkb_keysym_t* syms = nullptr;
    const int n = xkb_keymap_key_get_syms_by_level(keymap_, key, layout, 0, &syms);
    return n > 0 ? syms[0] : static_cast<uint32_t>(XKB_KEY_NoSymbol);
}

// The Turkish layouts: Windows gives the dotless i the code of I and the dotted one an OEM code.
bool KeyMapper::has_dotless_i() const {
    for (const auto& p : kLetterKeys) if (base_sym(p.evdev) == XKB_KEY_idotless) return true;
    return false;
}

uint32_t KeyMapper::vk(uint32_t evdev) const {
    const uint32_t digit = at(kDigitKeys, evdev), letter = at(kLetterKeys, evdev), oem = at(kOemKeys, evdev);
    if (!state_) {   // no keymap: a US keyboard
        if (digit) return digit;
        if (letter) return letter;
        return oem ? oem : at(kKeypadKeys, evdev);
    }
    const xkb_keysym_t sym = base_sym(evdev);
    if (const uint32_t code = vk_of_function_sym(sym)) return code;
    if (const uint32_t code = vk_of_keypad_sym(xkb_state_key_get_one_sym(state_, evdev + 8))) return code;
    if (const uint32_t code = at(kKeypadKeys, evdev)) return code;
    if (sym == XKB_KEY_idotless) return 'I';
    if (sym == XKB_KEY_i && has_dotless_i()) return oem ? oem : vk::Oem7;
    if (sym >= XKB_KEY_a && sym <= XKB_KEY_z) return 'A' + (sym - XKB_KEY_a);
    if (sym >= XKB_KEY_A && sym <= XKB_KEY_Z) return 'A' + (sym - XKB_KEY_A);
    if (sym >= XKB_KEY_0 && sym <= XKB_KEY_9) return '0' + (sym - XKB_KEY_0);
    if (digit) return digit;
    if (oem) return oem;
    if (const uint32_t code = vk_of_punctuation(sym)) return code;
    return letter;
}

std::string KeyMapper::layout_name() const {
    if (!state_) return {};
    const char* name = xkb_keymap_layout_get_name(keymap_, xkb_state_serialize_layout(state_, XKB_STATE_LAYOUT_EFFECTIVE));
    return name ? name : "";
}

bool KeyMapper::repeats(uint32_t evdev) const {
    return !keymap_ || xkb_keymap_key_repeats(keymap_, evdev + 8) != 0;
}

} // namespace wsm::compositor::host
