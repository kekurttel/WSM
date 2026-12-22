#pragma once
// Gives Apple devices (iPhone, iPad) and USB Bluetooth adapters to macOS through QEMU's usb-host.
//
// An iPhone resets and comes back at a new USB address while it pairs ("Trust This Computer"),
// when usbmuxd switches its configuration and after every unlock prompt. A usb-host device bound
// to the old bus and address then never sees it again, so Finder, Xcode and 3uTools in macOS
// found no device. A device that is alone of its kind is therefore given by vendor and product
// id only: QEMU follows it to any address. Two identical devices still go by bus and address.
//
// iPhones and iPads connect by themselves while macOS runs, as they do on a Mac; Disconnect in
// Settings keeps that one with Windows until it is unplugged. Bluetooth adapters stay manual:
// Windows loses the adapter while macOS has it.
//
// On Linux this PC's own usbmuxd takes an iPhone within a second of it being plugged in, and QEMU
// can't take it back (usb_device_problem in usb_passthrough.hpp): the list then says so, and the
// device connects by itself once it is free.
#include "wsm/usb_passthrough.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"

#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace wsm::runtime {

class UsbBridge {
public:
    explicit UsbBridge(std::string root) : root_(std::move(root)) {}

    static bool is_ios_device(const UsbAppleDevice& d) {
        // Apple's iPhone, iPod touch and iPad product ids are 0x1290-0x12af.
        return !d.bluetooth && d.vendor == 0x05ac && d.product >= 0x1290 && d.product <= 0x12af;
    }

    std::string list_json() {
        std::lock_guard<std::mutex> lk(mu_);
        refresh_pid();
        std::vector<UsbAppleDevice> devices;
        if (!enumerate_apple_usb(root_, devices)) return {};
        std::ostringstream out;
        out << "{\"ok\":true,\"devices\":[";
        bool first = true;
        for (const auto& d : devices) {
            if (!first) out << ',';
            first = false;
            out << "{\"bus\":" << d.bus << ",\"address\":" << d.address << ",\"product\":" << d.product
                << ",\"vendor\":" << d.vendor << ",\"kind\":\"" << (d.bluetooth ? "bluetooth" : "apple") << "\""
                << ",\"auto\":" << (is_ios_device(d) ? "true" : "false")
                << ",\"attached\":" << (attached_.count(key(d, devices)) ? "true" : "false");
#ifndef _WIN32
            // Claimed by QEMU itself once attached.
            const std::string problem = attached_.count(key(d, devices)) ? std::string() : usb_device_problem(d);
            out << ",\"problem\":\"";
            for (char c : problem) { if (c == '"' || c == '\\') out << '\\'; out << c; }
            out << '"';
#endif
            out << '}';
        }
        out << "]}";
        return out.str();
    }

    // false: the device isn't there or QEMU refused it; error says which.
    bool change(bool attach, unsigned bus, unsigned address, unsigned product, unsigned vendor, std::string& error) {
        std::lock_guard<std::mutex> lk(mu_);
        refresh_pid();
        std::vector<UsbAppleDevice> devices;
        if (!enumerate_apple_usb(root_, devices)) { error = "USB support is unavailable in this runtime."; return false; }
        const UsbAppleDevice* found = nullptr;
        for (const auto& d : devices)
            if (d.bus == bus && d.address == address && d.product == product && d.vendor == vendor) found = &d;
        if (!found || pid_.empty() || setup_running()) { error = "Device unavailable. Refresh the list and start macOS."; return false; }
        const std::string k = key(*found, devices);
        if (attach) {
            manual_off_.erase(k);
            if (attached_.count(k)) return true;
            return attach_locked(*found, devices, error);
        }
        if (is_ios_device(*found)) manual_off_.insert(k);
        auto it = attached_.find(k);
        if (it == attached_.end()) return true;
        std::string result;
        wsm::core::QmpUnixClient qmp(qmp_path());
        const bool ok = qmp.execute("{\"execute\":\"device_del\",\"arguments\":{\"id\":\"" + it->second + "\"}}", result, 10000) &&
                        result.find("\"return\"") != std::string::npos;
        if (!ok) { error = "Could not disconnect the device."; return false; }
        attached_.erase(it);
        return true;
    }

    // Every few seconds while macOS runs: connect iPhones and iPads that appeared, forget unplugged ones.
    void tick() {
        std::lock_guard<std::mutex> lk(mu_);
        refresh_pid();
        if (pid_.empty() || setup_running()) return;
        std::vector<UsbAppleDevice> devices;
        if (!enumerate_apple_usb(root_, devices)) return;
        std::set<std::string> present;
        for (const auto& d : devices) present.insert(key(d, devices));
        for (auto it = manual_off_.begin(); it != manual_off_.end();) it = present.count(*it) ? std::next(it) : manual_off_.erase(it);
        for (const auto& d : devices) {
            const std::string k = key(d, devices);
            if (!is_ios_device(d) || attached_.count(k) || manual_off_.count(k)) continue;
            if (!usb_device_problem(d).empty()) continue;   // not a refusal: it may be free the next time
            auto& tries = failures_[k];
            if (tries >= 3) continue;   // a device QEMU keeps refusing: Settings says why
            std::string error;
            if (attach_locked(d, devices, error)) tries = 0;
            else ++tries;
        }
    }

private:
    std::string qmp_path() const { return root_ + wsm::core::np("\\runtime\\reims-ctl\\vms\\wsm-default\\qmp.sock"); }
    bool setup_running() const {
        std::ifstream f(root_ + wsm::core::np("\\runtime\\config\\setup-running"));
        return f.good();
    }
    void refresh_pid() {
        std::ifstream f(root_ + wsm::core::np("\\runtime\\reims-ctl\\vms\\wsm-default\\qemu.pid"), std::ios::binary);
        std::string pid((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        // QMP devices last only for one QEMU process.
        if (pid != pid_) { attached_.clear(); failures_.clear(); pid_ = pid; }
    }
    static bool unique(const UsbAppleDevice& d, const std::vector<UsbAppleDevice>& all) {
        unsigned same = 0;
        for (const auto& o : all) if (o.vendor == d.vendor && o.product == d.product) ++same;
        return same == 1;
    }
    static std::string key(const UsbAppleDevice& d, const std::vector<UsbAppleDevice>& all) {
        std::string k = std::to_string(d.vendor) + ":" + std::to_string(d.product);
        if (!unique(d, all)) k += "@" + std::to_string(d.bus) + "-" + std::to_string(d.address);
        return k;
    }
    bool attach_locked(const UsbAppleDevice& d, const std::vector<UsbAppleDevice>& all, std::string& error) {
        error = usb_device_problem(d);
        if (!error.empty()) return false;
        const std::string k = key(d, all);
        const std::string qid = "wsmusb_" + std::to_string(d.vendor) + "_" + std::to_string(d.product) + "_" +
                                std::to_string(d.bus) + "_" + std::to_string(d.address);
        std::string args = "\"driver\":\"usb-host\",\"bus\":\"xhci.0\",\"id\":\"" + qid + "\",\"vendorid\":" +
                           std::to_string(d.vendor) + ",\"productid\":" + std::to_string(d.product);
        if (!unique(d, all)) args += ",\"hostbus\":" + std::to_string(d.bus) + ",\"hostaddr\":" + std::to_string(d.address);
        std::string result;
        wsm::core::QmpUnixClient qmp(qmp_path());
        const bool ok = qmp.execute("{\"execute\":\"device_add\",\"arguments\":{" + args + "}}", result, 10000) &&
                        result.find("\"return\"") != std::string::npos;
        if (!ok) {
#ifdef _WIN32
            error = "Could not connect the device. Windows may be using it (close iTunes, Apple Devices or 3uTools "
                    "on Windows), or UsbDk isn't installed.";
#else
            error = "Could not connect the device. QEMU refused it: it may be in use, or this QEMU was built without USB support.";
#endif
            return false;
        }
        attached_[k] = qid;
        return true;
    }

    std::string root_;
    std::mutex mu_;
    std::string pid_;
    std::map<std::string, std::string> attached_;   // key -> QMP id
    std::set<std::string> manual_off_;
    std::map<std::string, int> failures_;
};

}  // namespace wsm::runtime
