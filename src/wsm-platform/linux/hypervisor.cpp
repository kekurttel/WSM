#include "wsm/platform/hypervisor.hpp"

#include "wsm/platform/system.hpp"

#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <linux/kvm.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace wsm::platform {

HypervisorInfo probe_hypervisor(bool create_vm) {
    HypervisorInfo i;
    const std::string cpu = read_text("/proc/cpuinfo");
    const auto vendor = cpu.find("vendor_id");
    if (vendor != std::string::npos) {
        const auto colon = cpu.find(": ", vendor);
        if (colon != std::string::npos) i.vendor = cpu.substr(colon + 2, cpu.find('\n', colon) - colon - 2);
    }
    i.cpu_support = cpu.find(" vmx") != std::string::npos || cpu.find(" svm") != std::string::npos;
    const std::string msrs = read_text("/sys/module/kvm/parameters/ignore_msrs");
    i.ignore_msrs = !msrs.empty() && (msrs[0] == 'Y' || msrs[0] == '1');

    struct stat st {};
    i.device_present = ::stat("/dev/kvm", &st) == 0;
    if (!i.device_present) {
        i.failed_step = i.cpu_support ? "device" : "cpu";
        i.error = i.cpu_support ? "/dev/kvm does not exist" : "the CPU reports no virtualization support";
        return i;
    }
    const int kvm = ::open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kvm < 0) {
        i.failed_step = "access";
        i.error = std::string("/dev/kvm: ") + std::strerror(errno);
        return i;
    }
    i.device_access = true;
    i.api_version = ::ioctl(kvm, KVM_GET_API_VERSION, 0);
    if (create_vm) {
        const int vm = ::ioctl(kvm, KVM_CREATE_VM, 0);
        const int vcpu = vm >= 0 ? ::ioctl(vm, KVM_CREATE_VCPU, 0) : -1;
        i.vm_created = vcpu >= 0;
        if (!i.vm_created) {
            i.failed_step = "vm";
            i.error = std::string(vm < 0 ? "KVM_CREATE_VM: " : "KVM_CREATE_VCPU: ") + std::strerror(errno);
        }
        if (vcpu >= 0) ::close(vcpu);
        if (vm >= 0) ::close(vm);
    }
    ::close(kvm);
    return i;
}

std::string hypervisor_message(const HypervisorInfo& i) {
    if (i.failed_step.empty()) return "";
    if (i.failed_step == "cpu")
        return "This CPU offers no hardware virtualization. Turn on CPU virtualization in BIOS/UEFI: on AMD PCs it is called "
               "\"SVM Mode\" or \"AMD-V\", on Intel PCs \"Intel Virtualization Technology\" or \"VT-x\". Without it macOS runs "
               "emulated, many times slower.";
    if (i.failed_step == "device")
        return "KVM isn't loaded: /dev/kvm is missing. Turn on CPU virtualization in BIOS/UEFI (\"SVM Mode\" on AMD, \"VT-x\" on "
               "Intel), then load it with \"sudo modprobe kvm_intel\" or \"sudo modprobe kvm_amd\".";
    if (i.failed_step == "access")
        return "Your user may not open /dev/kvm (" + i.error + "). Run \"sudo usermod -aG kvm $USER\", then log out and in again.";
    return "KVM is there, but refused to create a virtual machine (" + i.error + "). Close other virtualization software "
           "(VirtualBox, VMware) and try again.";
}

} // namespace wsm::platform
