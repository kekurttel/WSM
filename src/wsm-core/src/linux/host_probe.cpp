// The Linux host's answers for host_probe.hpp: KVM in WHPX's place, Vulkan for the GPU.
#include "wsm/host_probe.hpp"

#include "wsm/platform/hypervisor.hpp"
#include "wsm/platform/system.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

#include <dlfcn.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

namespace wsm::core {

// The report's fields keep their names, which the manager's pages read: "dll" is /dev/kvm being
// there, "hypervisor" this user being allowed to open it, "partition" a VM made with it.
WhpxCapabilities probe_whpx(bool verify_partition_lifecycle) {
    WhpxCapabilities caps{};
    if (host_is_arm64()) {
        caps.error_detail = "Linux on ARM: the runtime is emulated (QEMU TCG), KVM is not used.";
        caps.failed_step = "arm64";
        return caps;
    }
    const auto kvm = platform::probe_hypervisor(verify_partition_lifecycle);
    caps.dll_present = kvm.device_present;
    caps.hypervisor_present = kvm.device_access;
    caps.partition_create_verified = kvm.vm_created;
    caps.features_mask = static_cast<uint64_t>(std::max(kvm.api_version, 0));
    caps.processor_vendor = kvm.vendor == "GenuineIntel" ? 1 : 0;   // WHvProcessorVendorIntel / Amd
    caps.error_detail = kvm.error;
    caps.failed_step = kvm.failed_step;
    return caps;
}

bool host_is_arm64() {
#ifdef __aarch64__
    return true;
#else
    return false;
#endif
}

bool runtime_emulated() {
    if (host_is_arm64()) return true;
    std::string accel = platform::env("REIMS_ACCEL");
    std::transform(accel.begin(), accel.end(), accel.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (accel == "tcg") return true;
    // Asked often; the answer only changes with a new login or a module being loaded.
    static const bool ready = platform::probe_hypervisor(true).ready();
    return !ready && !platform::probe_hypervisor(true).ready();
}

std::string whpx_unavailable_message(const WhpxCapabilities& caps) {
    if (caps.hypervisor_present && caps.partition_create_verified) return "";
    platform::HypervisorInfo kvm;
    kvm.failed_step = caps.failed_step.empty() ? "vm" : caps.failed_step;
    kvm.error = caps.error_detail;
    return platform::hypervisor_message(kvm);
}

GpuAdapterInfo probe_primary_gpu() {
    GpuAdapterInfo info{};
    void* lib = ::dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return info;
    // Never dlclose()d: some drivers leave threads and thread-local destructors behind.
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(::dlsym(lib, "vkGetInstanceProcAddr"));
    if (!get) return info;
    auto create = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
    if (!create) return info;

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "WSM";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (create(&ci, nullptr, &instance) != VK_SUCCESS || !instance) return info;
    auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(get(instance, "vkDestroyInstance"));
    auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get(instance, "vkEnumeratePhysicalDevices"));
    auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(get(instance, "vkGetPhysicalDeviceProperties"));
    auto memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(get(instance, "vkGetPhysicalDeviceMemoryProperties"));
    auto extensions = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(get(instance, "vkEnumerateDeviceExtensionProperties"));

    // Hybrid laptops can answer VK_INCOMPLETE and still have listed devices (#205, #161).
    auto listed = [](VkResult r) { return r == VK_SUCCESS || r == VK_INCOMPLETE; };
    uint32_t count = 0;
    std::vector<VkPhysicalDevice> devices;
    if (enumerate && listed(enumerate(instance, &count, nullptr)) && count) {
        devices.resize(count);
        if (!listed(enumerate(instance, &count, devices.data()))) count = 0;
        devices.resize(count);
    }
    // A discrete GPU first, then an integrated one; llvmpipe (a CPU) is no Vulkan GPU for macOS.
    auto rank = [](VkPhysicalDeviceType t) {
        return t == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : t == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
             : t == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
    };
    VkPhysicalDevice chosen = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties best{};
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceProperties p{};
        properties(d, &p);
        if (!chosen || rank(p.deviceType) > rank(best.deviceType)) { chosen = d; best = p; }
    }
    if (chosen) {
        info.name = best.deviceName;
        info.vendor_id = best.vendorID;
        info.device_id = best.deviceID;
        info.vulkan_supported = best.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU;
        info.vulkan_integrated = best.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        info.is_discrete = best.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        info.vulkan_api_major = VK_API_VERSION_MAJOR(best.apiVersion);
        info.vulkan_api_minor = VK_API_VERSION_MINOR(best.apiVersion);
        info.vulkan_api_patch = VK_API_VERSION_PATCH(best.apiVersion);
        if (memory && info.is_discrete) {
            VkPhysicalDeviceMemoryProperties m{};
            memory(chosen, &m);
            for (uint32_t i = 0; i < m.memoryHeapCount; ++i)
                if (m.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                    info.dedicated_vram_bytes = std::max<uint64_t>(info.dedicated_vram_bytes, m.memoryHeaps[i].size);
        }
        uint32_t n = 0;
        if (extensions && extensions(chosen, nullptr, &n, nullptr) == VK_SUCCESS && n) {
            std::vector<VkExtensionProperties> list(n);
            if (listed(extensions(chosen, nullptr, &n, list.data())))
                for (const auto& e : list) {
                    // The descriptor-based extensions, in the Win32 ones' fields.
                    if (!std::strcmp(e.extensionName, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) info.ext_external_memory_win32 = true;
                    if (!std::strcmp(e.extensionName, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) info.ext_external_semaphore_win32 = true;
                }
        }
    }
    if (destroy) destroy(instance, nullptr);
    return info;
}

HostSystemReport probe_host_system(const std::string& wsm_root) {
    HostSystemReport r{};
    r.os_version = platform::os_name();
    r.cpu_name = platform::cpu_name();
    r.wsm_root = wsm_root;
    r.logical_cpus = platform::logical_cpus();
    const auto m = platform::memory();
    r.total_ram_bytes = m.total_bytes;
    r.avail_ram_bytes = m.available_bytes;
    r.storage_free_bytes = platform::disk_free_bytes(wsm_root);
    r.whpx = probe_whpx(true);
    r.primary_gpu = probe_primary_gpu();
    return r;
}

} // namespace wsm::core
