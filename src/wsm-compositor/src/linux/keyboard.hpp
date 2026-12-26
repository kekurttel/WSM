#pragma once
// Linux keys -> the Windows virtual-key codes WSM's protocol carries, as the Windows host sends them.
#include <cstdint>
#include <string>

struct xkb_context;
struct xkb_keymap;
struct xkb_state;

namespace wsm::compositor::host {

class KeyMapper {
public:
    KeyMapper();
    ~KeyMapper();
    KeyMapper(const KeyMapper&) = delete;
    KeyMapper& operator=(const KeyMapper&) = delete;

    xkb_context* context() const { return context_; }
    bool load(const char* text);                          // an xkb_v1 keymap (wl_keyboard.keymap)
    void adopt(xkb_keymap* keymap, xkb_state* state);     // takes both references (X11)
    void modifiers(uint32_t depressed, uint32_t latched, uint32_t locked,
                   uint32_t group_depressed, uint32_t group_latched, uint32_t group_locked);

    // `evdev` is the kernel's key number (KEY_*), xkb's less 8. 0 = no virtual key for it.
    //  - Keys that type nothing: by meaning, so a swapped Caps Lock or Ctrl counts as what it is.
    //    Shift, Ctrl and Alt without a side, and AltGr as Alt, as WM_KEYDOWN reports them.
    //  - Letters: by layout (the key that types "z" on a German keyboard is Z), and by position
    //    where the layout has no Latin letters. Digits: by position, whatever Shift does to them.
    //  - Everything else that types: by position. The OEM_* codes stand for the US key in that
    //    place; the runtime wants the physical key, for which Windows' own codes, which move with
    //    the layout, go back through MapVirtualKey.
    uint32_t vk(uint32_t evdev) const;
    bool repeats(uint32_t evdev) const;
    std::string layout_name() const;           // of the layout in use, as xkb calls it: "Spanish (Latin American)"

private:
    uint32_t base_sym(uint32_t evdev) const;   // unshifted, in the layout in use
    bool has_dotless_i() const;

    xkb_context* context_ = nullptr;
    xkb_keymap* keymap_ = nullptr;
    xkb_state* state_ = nullptr;
};

} // namespace wsm::compositor::host
