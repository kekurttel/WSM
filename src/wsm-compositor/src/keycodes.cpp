// The key table both hosts share: Windows virtual-key codes (what the protocol carries) to macOS's.
#include "wsm/compositor.hpp"
#include "wsm/platform/keys.hpp"

namespace wsm::compositor {

uint32_t vk_to_mac_keycode(uint32_t code) noexcept {
    switch (code) {
        case 'A': return 0x00; case 'S': return 0x01; case 'D': return 0x02; case 'F': return 0x03;
        case 'H': return 0x04; case 'G': return 0x05; case 'Z': return 0x06; case 'X': return 0x07;
        case 'C': return 0x08; case 'V': return 0x09; case 'B': return 0x0B; case 'Q': return 0x0C;
        case 'W': return 0x0D; case 'E': return 0x0E; case 'R': return 0x0F; case 'Y': return 0x10;
        case 'T': return 0x11; case '1': return 0x12; case '2': return 0x13; case '3': return 0x14;
        case '4': return 0x15; case '6': return 0x16; case '5': return 0x17; case '9': return 0x19;
        case '7': return 0x1A; case '8': return 0x1C; case '0': return 0x1D; case 'O': return 0x1F;
        case 'U': return 0x20; case 'I': return 0x22; case 'P': return 0x23; case 'L': return 0x25;
        case 'J': return 0x26; case 'K': return 0x28; case 'N': return 0x2D; case 'M': return 0x2E;
        case vk::Return: return 0x24;
        case vk::Tab:    return 0x30;
        case vk::Space:  return 0x31;
        case vk::Back:   return 0x33;
        case vk::Escape: return 0x35;
        case vk::LWin:   return 0x37; // Command
        case vk::Shift:
        case vk::LShift: return 0x38;
        case vk::Menu:
        case vk::LMenu:  return 0x3A; // Option
        case vk::Control:
        case vk::LControl: return 0x3B;
        case vk::Left:   return 0x7B;
        case vk::Right:  return 0x7C;
        case vk::Down:   return 0x7D;
        case vk::Up:     return 0x7E;
        case vk::Delete: return 0x75;
        default:        return 0xFF;
    }
}

} // namespace wsm::compositor
