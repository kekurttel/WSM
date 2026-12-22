#pragma once
#ifdef _WIN32
#include <windows.h>
#else
#include "wsm/platform/system.hpp"

#include <dlfcn.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <system_error>
#endif
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::runtime {
// Apple devices (iPhone, iPad) and USB Bluetooth adapters (device class 0xE0). An adapter given
// to macOS is unavailable to this PC meanwhile; macOS drives only Apple-compatible (Broadcom)
// Bluetooth chips by itself.
struct UsbAppleDevice { unsigned bus, address, product, vendor = 0x05ac; bool bluetooth = false; };

// Enumerate Apple's devices using the same libusb shipped with QEMU. Listing does not open or
// rebind a device. Attaching still requires a suitable Windows driver and an explicit user action.
// On Linux it is the system's libusb; both it and QEMU's take the kernel's bus and address numbers.
inline bool enumerate_apple_usb([[maybe_unused]] const std::string& root, std::vector<UsbAppleDevice>& result) {
#ifdef _WIN32
    const std::string dll = root + "\\runtime\\reims-ctl\\qemu\\current\\bin\\libusb-1.0.dll";
    HMODULE lib = LoadLibraryA(dll.c_str());
    if (!lib) return false;
    const auto find = [lib](const char* name) { return GetProcAddress(lib, name); };
#else
    // Loaded once and kept: libusb's event thread must not lose its code.
    static void* const lib = ::dlopen("libusb-1.0.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return false;
    const auto find = [](const char* name) { return ::dlsym(lib, name); };
#endif
    struct Descriptor { uint8_t len, type; uint16_t usb; uint8_t cls, sub, protocol, packet;
        uint16_t vendor, product, release; uint8_t manufacturer, name, serial, configs; };
    static_assert(sizeof(Descriptor) == 18, "libusb descriptor layout");
    using Init = int (*)(void**); using Exit = void (*)(void*);
    using List = intptr_t (*)(void*, void***); using Free = void (*)(void**, int);
    using Desc = int (*)(void*, Descriptor*); using Number = uint8_t (*)(void*);
    auto init = reinterpret_cast<Init>(find("libusb_init"));
    auto exit = reinterpret_cast<Exit>(find("libusb_exit"));
    auto list = reinterpret_cast<List>(find("libusb_get_device_list"));
    auto free_list = reinterpret_cast<Free>(find("libusb_free_device_list"));
    auto desc = reinterpret_cast<Desc>(find("libusb_get_device_descriptor"));
    auto bus = reinterpret_cast<Number>(find("libusb_get_bus_number"));
    auto address = reinterpret_cast<Number>(find("libusb_get_device_address"));
    // QEMU's usb-host turns on libusb's UsbDk backend on Windows (LIBUSB_OPTION_USE_USBDK = 1)
    // when UsbDk is installed. UsbDk numbers buses and addresses differently from the default
    // WinUSB backend (a Bluetooth adapter: bus 1 addr 7 here, bus 2 addr 15 for QEMU), so the
    // list must use the same backend or device_add looks for the wrong device: iPhones never
    // connected. UsbDk also opens devices that Apple's own Windows driver holds.
#ifdef _WIN32
    using SetOption = int (*)(void*, int, ...);
    auto set_option = reinterpret_cast<SetOption>(find("libusb_set_option"));
#endif
    bool ok = init && exit && list && free_list && desc && bus && address;
    void* context = nullptr; void** devices = nullptr;
    if (ok) ok = init(&context) == 0;
#ifdef _WIN32
    if (ok && set_option) set_option(context, 1 /*LIBUSB_OPTION_USE_USBDK*/);   // fails harmlessly without UsbDk
#endif
    if (ok) {
        intptr_t count = list(context, &devices); ok = count >= 0;
        for (intptr_t i = 0; i < count; ++i) {
            Descriptor d{};
            if (desc(devices[i], &d) != 0 || d.cls == 9) continue;          // never hubs
            const bool apple = d.vendor == 0x05ac;
            const bool bluetooth = d.cls == 0xE0 && d.sub == 0x01 && d.protocol == 0x01;
            if (apple || bluetooth)
                result.push_back({bus(devices[i]), address(devices[i]), d.product, d.vendor, bluetooth && !apple});
        }
        if (devices) free_list(devices, 1);
        exit(context);
    }
#ifdef _WIN32
    FreeLibrary(lib);
#endif
    return ok;
}

// Why QEMU couldn't take this device from the PC now, or "". Asked before device_add, which
// reports success even when QEMU then fails to open the device.
#ifdef _WIN32
inline std::string usb_device_problem(const UsbAppleDevice&) { return {}; }
#else
inline std::string usb_device_problem(const UsbAppleDevice& d) {
    namespace fs = std::filesystem;
    char node[40], vendor[8];
    std::snprintf(node, sizeof(node), "/dev/bus/usb/%03u/%03u", d.bus, d.address);
    std::snprintf(vendor, sizeof(vendor), "%04x", d.vendor);
    if (::access(node, R_OK | W_OK) != 0)
        return errno == ENOENT ? std::string("The device was unplugged.")
            : "Linux doesn't let WSM open this USB device (" + std::string(node) + "). Add the udev rule "
              "SUBSYSTEM==\"usb\", ATTR{idVendor}==\"" + vendor + "\", TAG+=\"uaccess\" as "
              "/etc/udev/rules.d/70-wsm-usb.rules, then plug the device in again.";
    // An interface claimed through usbfs belongs to a program of this PC, which QEMU can't take it
    // from: for iPhones and iPads that is usbmuxd, which starts as soon as one is plugged in.
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/bus/usb/devices", ec)) {
        auto number = [&](const char* file) {
            return static_cast<unsigned>(std::strtoul(wsm::platform::read_text((e.path() / file).string()).c_str(), nullptr, 10));
        };
        if (number("busnum") != d.bus || number("devnum") != d.address) continue;
        std::error_code iec;
        for (const auto& i : fs::directory_iterator(e.path(), iec)) {
            if (i.path().filename().string().find(':') == std::string::npos) continue;
            std::error_code lec;
            if (fs::read_symlink(i.path() / "driver", lec).filename() != "usbfs") continue;
            return "Another program on this PC is using the device. For an iPhone or iPad that is usbmuxd: stop it "
                   "(sudo systemctl mask --now usbmuxd), then plug the device in again.";
        }
    }
    return {};
}
#endif
}
