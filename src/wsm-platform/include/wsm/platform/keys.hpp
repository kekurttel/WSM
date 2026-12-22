#pragma once
// Key and hit-test numbers of WSM's host<->guest protocol. InputKeyEvent.vk_code carries Windows
// virtual-key codes on the wire (protocol 1), so a Linux host translates its own keys to them.
#include <cstdint>

namespace wsm::vk {
inline constexpr uint32_t LButton = 0x01, RButton = 0x02, MButton = 0x04, XButton1 = 0x05, XButton2 = 0x06;
inline constexpr uint32_t Back = 0x08, Tab = 0x09, Clear = 0x0C, Return = 0x0D;
inline constexpr uint32_t Shift = 0x10, Control = 0x11, Menu = 0x12, Pause = 0x13, Capital = 0x14;
inline constexpr uint32_t Kana = 0x15, Hangul = 0x15, Junja = 0x17, Hanja = 0x19, Kanji = 0x19;
inline constexpr uint32_t Escape = 0x1B, Convert = 0x1C, NonConvert = 0x1D;
inline constexpr uint32_t Space = 0x20, Prior = 0x21, Next = 0x22, End = 0x23, Home = 0x24;
inline constexpr uint32_t Left = 0x25, Up = 0x26, Right = 0x27, Down = 0x28;
inline constexpr uint32_t Snapshot = 0x2C, Insert = 0x2D, Delete = 0x2E;
// '0'..'9' and 'A'..'Z' are their own codes.
inline constexpr uint32_t LWin = 0x5B, RWin = 0x5C, Apps = 0x5D;
inline constexpr uint32_t Numpad0 = 0x60, Numpad9 = 0x69, Multiply = 0x6A, Add = 0x6B, Separator = 0x6C;
inline constexpr uint32_t Subtract = 0x6D, Decimal = 0x6E, Divide = 0x6F;
inline constexpr uint32_t F1 = 0x70, F4 = 0x73, F11 = 0x7A, F12 = 0x7B, F24 = 0x87;
inline constexpr uint32_t NumLock = 0x90, Scroll = 0x91;
inline constexpr uint32_t LShift = 0xA0, RShift = 0xA1, LControl = 0xA2, RControl = 0xA3, LMenu = 0xA4, RMenu = 0xA5;
inline constexpr uint32_t VolumeMute = 0xAD, VolumeDown = 0xAE, VolumeUp = 0xAF;
inline constexpr uint32_t MediaNext = 0xB0, MediaPrev = 0xB1, MediaStop = 0xB2, MediaPlayPause = 0xB3;
inline constexpr uint32_t Oem1 = 0xBA, OemPlus = 0xBB, OemComma = 0xBC, OemMinus = 0xBD, OemPeriod = 0xBE;
inline constexpr uint32_t Oem2 = 0xBF, Oem3 = 0xC0, Oem4 = 0xDB, Oem5 = 0xDC, Oem6 = 0xDD, Oem7 = 0xDE;
inline constexpr uint32_t Oem102 = 0xE2, ProcessKey = 0xE5, Packet = 0xE7;
} // namespace wsm::vk

// InputCallbacks::hit_caption's answers (Win32's HT* values).
namespace wsm::hit {
inline constexpr int None = 0, Client = 1, Caption = 2, MinButton = 8, MaxButton = 9;
inline constexpr int Left = 10, Right = 11, Top = 12, TopLeft = 13, TopRight = 14;
inline constexpr int Bottom = 15, BottomLeft = 16, BottomRight = 17, Close = 20;
} // namespace wsm::hit

// InputCallbacks::on_resize's edges (Win32's WMSZ_* values).
namespace wsm::edge {
inline constexpr int Left = 1, Right = 2, Top = 3, TopLeft = 4, TopRight = 5;
inline constexpr int Bottom = 6, BottomLeft = 7, BottomRight = 8;
} // namespace wsm::edge
