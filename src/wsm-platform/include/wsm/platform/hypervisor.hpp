#pragma once
// Whether this Linux host can run macOS on KVM.
#include <string>

namespace wsm::platform {

struct HypervisorInfo {
    bool cpu_support = false;   // vmx or svm in /proc/cpuinfo
    bool device_present = false;   // /dev/kvm exists
    bool device_access = false;    // and this user may open it
    bool vm_created = false;       // KVM made a VM with one vCPU
    int api_version = 0;
    bool ignore_msrs = false;      // kvm.ignore_msrs, which stops a #GP on Apple-only MSRs
    std::string vendor;            // "GenuineIntel", "AuthenticAMD"
    // Which check failed: "cpu", "device", "access", "vm" or "" (ready).
    std::string failed_step;
    std::string error;
    bool ready() const { return failed_step.empty() && device_access; }
};

HypervisorInfo probe_hypervisor(bool create_vm = true);
// What to tell the user when KVM can't be used ("" when it can).
std::string hypervisor_message(const HypervisorInfo& info);

} // namespace wsm::platform
