#include "wsm/host_probe.hpp"

#include <sstream>

#ifdef _WIN32   // the Linux host's is linux/host_probe.cpp
#include <windows.h>
#include <WinHvPlatform.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstring>
#include <sstream>
#include <vector>

#pragma comment(lib, "dxgi.lib")

namespace wsm::core {

namespace {

// Minimal Vulkan types for dynamic loading (no Vulkan SDK required at compile time)
using VkResult = int32_t;
using VkFlags = uint32_t;
using VkInstance = void*;
using VkPhysicalDevice = void*;

struct VkApplicationInfo {
    uint32_t sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};

struct VkInstanceCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    const VkApplicationInfo* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

struct VkPhysicalDeviceProperties {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t limits_and_sparse[1024]; // oversized padding for ABI safety
};

struct VkExtensionProperties {
    char extensionName[256];
    uint32_t specVersion;
};

using PFN_vkCreateInstance = VkResult(__stdcall*)(const VkInstanceCreateInfo*, const void*, VkInstance*);
using PFN_vkDestroyInstance = void(__stdcall*)(VkInstance, const void*);
using PFN_vkEnumeratePhysicalDevices = VkResult(__stdcall*)(VkInstance, uint32_t*, VkPhysicalDevice*);
using PFN_vkGetPhysicalDeviceProperties = void(__stdcall*)(VkPhysicalDevice, VkPhysicalDeviceProperties*);
using PFN_vkEnumerateDeviceExtensionProperties = VkResult(__stdcall*)(VkPhysicalDevice, const char*, uint32_t*, VkExtensionProperties*);

std::string wide_to_utf8(const wchar_t* wstr) {
    if (!wstr || !*wstr) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::string read_cpu_brand_string() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                      0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return "Unknown x86_64 CPU";
    }
    char buf[256] = {};
    DWORD size = sizeof(buf) - 1;
    DWORD type = 0;
    std::string result = "Unknown x86_64 CPU";
    if (RegQueryValueExA(hKey, "ProcessorNameString", nullptr, &type,
                         reinterpret_cast<LPBYTE>(buf), &size) == ERROR_SUCCESS) {
        result = buf;
    }
    RegCloseKey(hKey);
    return result;
}

std::string read_os_version() {
    HKEY hKey = nullptr;
    std::string product = "Windows 11";
    std::string build = "unknown";
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                      0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        char buf[128] = {};
        DWORD size = sizeof(buf) - 1;
        if (RegQueryValueExA(hKey, "ProductName", nullptr, nullptr,
                             reinterpret_cast<LPBYTE>(buf), &size) == ERROR_SUCCESS) {
            product = buf;
        }
        size = sizeof(buf) - 1;
        if (RegQueryValueExA(hKey, "CurrentBuildNumber", nullptr, nullptr,
                             reinterpret_cast<LPBYTE>(buf), &size) == ERROR_SUCCESS) {
            build = buf;
        }
        RegCloseKey(hKey);
    }
    return product + " (Build " + build + ")";
}

} // namespace

WhpxCapabilities probe_whpx(bool verify_partition_lifecycle) {
    WhpxCapabilities caps{};

    // WinHvPlatform.dll is resolved at run time, never imported: on Windows on ARM the system copy is ARM64
    // only, and an x64 wsmd.exe that imported it would fail to start with 0xc000007b before any of this
    // ran (#201). ARM64 hosts never use WHPX; the runtime runs on QEMU TCG there.
    if (host_is_arm64()) {
        caps.error_detail = "Windows on ARM: the runtime is emulated (QEMU TCG), WHPX is not used.";
        caps.failed_step = "arm64";
        return caps;
    }
    HMODULE hWhp = LoadLibraryExW(L"WinHvPlatform.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hWhp) {
        caps.error_detail = "WinHvPlatform.dll not found. Enable Windows Hypervisor Platform.";
        caps.failed_step = "dll";
        return caps;
    }
    struct Unload { HMODULE h; ~Unload() { FreeLibrary(h); } } unload{hWhp};
    auto WHvGetCapability = reinterpret_cast<decltype(&::WHvGetCapability)>(GetProcAddress(hWhp, "WHvGetCapability"));
    auto WHvCreatePartition = reinterpret_cast<decltype(&::WHvCreatePartition)>(GetProcAddress(hWhp, "WHvCreatePartition"));
    auto WHvSetPartitionProperty =
        reinterpret_cast<decltype(&::WHvSetPartitionProperty)>(GetProcAddress(hWhp, "WHvSetPartitionProperty"));
    auto WHvSetupPartition = reinterpret_cast<decltype(&::WHvSetupPartition)>(GetProcAddress(hWhp, "WHvSetupPartition"));
    auto WHvCreateVirtualProcessor =
        reinterpret_cast<decltype(&::WHvCreateVirtualProcessor)>(GetProcAddress(hWhp, "WHvCreateVirtualProcessor"));
    auto WHvDeleteVirtualProcessor =
        reinterpret_cast<decltype(&::WHvDeleteVirtualProcessor)>(GetProcAddress(hWhp, "WHvDeleteVirtualProcessor"));
    auto WHvDeletePartition = reinterpret_cast<decltype(&::WHvDeletePartition)>(GetProcAddress(hWhp, "WHvDeletePartition"));
    if (!WHvGetCapability || !WHvCreatePartition || !WHvSetPartitionProperty || !WHvSetupPartition ||
        !WHvCreateVirtualProcessor || !WHvDeleteVirtualProcessor || !WHvDeletePartition) {
        caps.error_detail = "WinHvPlatform.dll is missing WHPX functions. Install the latest Windows updates.";
        caps.failed_step = "dll";
        return caps;
    }
    caps.dll_present = true;

    WHV_CAPABILITY cap{};
    UINT32 written = 0;
    HRESULT hr = WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &cap, sizeof(cap), &written);
    if (FAILED(hr) || !cap.HypervisorPresent) {
        std::ostringstream oss;
        oss << "WHvGetCapability(HypervisorPresent) failed or false (hr=0x"
            << std::hex << static_cast<uint32_t>(hr) << ")";
        caps.error_detail = oss.str();
        caps.failed_step = "hypervisor";
        return caps;
    }
    caps.hypervisor_present = true;

    std::memset(&cap, 0, sizeof(cap));
    if (SUCCEEDED(WHvGetCapability(WHvCapabilityCodeFeatures, &cap, sizeof(cap), &written))) {
        caps.features_mask = cap.Features.AsUINT64;
    }

    std::memset(&cap, 0, sizeof(cap));
    if (SUCCEEDED(WHvGetCapability(WHvCapabilityCodeExtendedVmExits, &cap, sizeof(cap), &written))) {
        caps.extended_vm_exits_mask = cap.ExtendedVmExits.AsUINT64;
    }

    std::memset(&cap, 0, sizeof(cap));
    if (SUCCEEDED(WHvGetCapability(WHvCapabilityCodeProcessorVendor, &cap, sizeof(cap), &written))) {
        caps.processor_vendor = static_cast<uint32_t>(cap.ProcessorVendor);
    }

    if (verify_partition_lifecycle) {
        auto failed = [&](const char* step, HRESULT code) {
            std::ostringstream oss;
            oss << step << " failed (hr=0x" << std::hex << static_cast<uint32_t>(code) << ")";
            caps.error_detail = oss.str();
            caps.failed_step = "partition";
        };
        WHV_PARTITION_HANDLE partition = nullptr;
        hr = WHvCreatePartition(&partition);
        if (SUCCEEDED(hr) && partition != nullptr) {
            WHV_PARTITION_PROPERTY prop{};
            prop.ProcessorCount = 1;
            hr = WHvSetPartitionProperty(partition, WHvPartitionPropertyCodeProcessorCount, &prop, sizeof(prop));
            if (SUCCEEDED(hr)) {
                hr = WHvSetupPartition(partition);
                if (SUCCEEDED(hr)) {
                    hr = WHvCreateVirtualProcessor(partition, 0, 0);
                    if (SUCCEEDED(hr)) {
                        caps.partition_create_verified = true;
                        WHvDeleteVirtualProcessor(partition, 0);
                    } else {
                        failed("WHvCreateVirtualProcessor", hr);
                    }
                } else {
                    failed("WHvSetupPartition", hr);
                }
            } else {
                failed("WHvSetPartitionProperty(ProcessorCount)", hr);
            }
            WHvDeletePartition(partition);
        } else {
            failed("WHvCreatePartition", hr);
        }
    }

    return caps;
}

bool host_is_arm64() {
    USHORT process = 0, native = 0;
    return IsWow64Process2(GetCurrentProcess(), &process, &native) && native == IMAGE_FILE_MACHINE_ARM64;
}

bool runtime_emulated() {
    if (host_is_arm64()) return true;
    char v[16]{};
    const DWORD n = GetEnvironmentVariableA("REIMS_ACCEL", v, sizeof(v));
    return n > 0 && n < sizeof(v) && _stricmp(v, "tcg") == 0;
}

std::string whpx_unavailable_message(const WhpxCapabilities& caps) {
    if (caps.hypervisor_present && caps.partition_create_verified) return "";
    if (caps.failed_step == "dll")
        return "Windows Hypervisor Platform is turned off. Turn on \"Windows Hypervisor Platform\" and \"Virtual Machine Platform\" "
               "in Windows Features (Turn Windows features on or off), then restart Windows.";
    if (caps.failed_step == "hypervisor")
        return "Windows Hypervisor Platform is installed, but the Windows hypervisor isn't running. Turn on CPU virtualization in "
               "BIOS/UEFI: on AMD PCs it is called \"SVM Mode\" or \"AMD-V\" and is often off by default; on Intel PCs \"Intel "
               "Virtualization Technology\" or \"VT-x\". If it is already on, open Command Prompt as administrator, run "
               "\"bcdedit /set hypervisorlaunchtype auto\" and restart Windows.";
    return "Windows Hypervisor Platform is on, but Windows refused to create a virtual machine (" + caps.error_detail +
           "). Restart Windows and try again; if it keeps failing, install the latest Windows updates and update "
           "or close other virtualization software (older VirtualBox or VMware, Android emulators).";
}

GpuAdapterInfo probe_primary_gpu() {
    GpuAdapterInfo info{};

    // 1. DXGI probe for discrete GPU + VRAM
    Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        for (UINT idx = 0;
             factory->EnumAdapterByGpuPreference(idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                 IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND;
             ++idx) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
                    adapter.Reset();
                    continue;
                }
                info.name = wide_to_utf8(desc.Description);
                info.vendor_id = desc.VendorId;
                info.device_id = desc.DeviceId;
                info.dedicated_vram_bytes = static_cast<uint64_t>(desc.DedicatedVideoMemory);
                info.is_discrete = (desc.DedicatedVideoMemory >= 1024ULL * 1024ULL * 1024ULL);
                break;
            }
            adapter.Reset();
        }
    }

    // 2. Vulkan dynamic probe (vulkan-1.dll) for API version and Win32 external memory extensions
    HMODULE hVk = LoadLibraryW(L"vulkan-1.dll");
    if (hVk) {
        auto fnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(GetProcAddress(hVk, "vkCreateInstance"));
        auto fnDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(GetProcAddress(hVk, "vkDestroyInstance"));
        auto fnEnumPhys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(GetProcAddress(hVk, "vkEnumeratePhysicalDevices"));
        auto fnGetProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(GetProcAddress(hVk, "vkGetPhysicalDeviceProperties"));
        auto fnEnumExt = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(GetProcAddress(hVk, "vkEnumerateDeviceExtensionProperties"));

        if (fnCreateInstance && fnDestroyInstance && fnEnumPhys && fnGetProps && fnEnumExt) {
            VkApplicationInfo appInfo{};
            appInfo.sType = 0; // VK_STRUCTURE_TYPE_APPLICATION_INFO
            appInfo.pApplicationName = "WSM";
            appInfo.applicationVersion = 1;
            appInfo.pEngineName = "WSM";
            appInfo.engineVersion = 1;
            appInfo.apiVersion = (1u << 22) | (3u << 12); // Vulkan 1.3

            VkInstanceCreateInfo ci{};
            ci.sType = 1; // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
            ci.pApplicationInfo = &appInfo;

            VkInstance inst = nullptr;
            if (fnCreateInstance(&ci, nullptr, &inst) == 0 && inst != nullptr) {
                // Hybrid AMD + NVIDIA laptops answer even the count query with VK_INCOMPLETE (5): it still
                // carries the count, and taking it as "no Vulkan" stopped setup at 1 % (#205, #161).
                auto listed = [](VkResult r) { return r == 0 || r == 5; };
                uint32_t devCount = 0;
                if (listed(fnEnumPhys(inst, &devCount, nullptr)) && devCount > 0) {
                    std::vector<VkPhysicalDevice> devs(devCount);
                    if (listed(fnEnumPhys(inst, &devCount, devs.data())) && devCount > 0) {
                        devs.resize(devCount);
                        VkPhysicalDevice chosen = devs[0];
                        VkPhysicalDeviceProperties chosenProps{};
                        for (auto d : devs) {
                            VkPhysicalDeviceProperties p{};
                            fnGetProps(d, &p);
                            if (p.deviceType == 2) { // VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
                                chosen = d;
                                chosenProps = p;
                                break;
                            }
                            if (chosen == d) chosenProps = p;
                        }
                        info.vulkan_supported = true;
                        info.vulkan_integrated = chosenProps.deviceType == 1;   // VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
                        info.vulkan_api_major = (chosenProps.apiVersion >> 22) & 0x7Fu;
                        info.vulkan_api_minor = (chosenProps.apiVersion >> 12) & 0x3FFu;
                        info.vulkan_api_patch = chosenProps.apiVersion & 0xFFFu;
                        if (info.name.empty()) {
                            info.name = chosenProps.deviceName;
                            info.vendor_id = chosenProps.vendorID;
                            info.device_id = chosenProps.deviceID;
                        }

                        uint32_t extCount = 0;
                        if (fnEnumExt(chosen, nullptr, &extCount, nullptr) == 0 && extCount > 0) {
                            std::vector<VkExtensionProperties> exts(extCount);
                            if (fnEnumExt(chosen, nullptr, &extCount, exts.data()) == 0) {
                                for (const auto& e : exts) {
                                    if (std::strcmp(e.extensionName, "VK_KHR_external_memory_win32") == 0) {
                                        info.ext_external_memory_win32 = true;
                                    } else if (std::strcmp(e.extensionName, "VK_KHR_external_semaphore_win32") == 0) {
                                        info.ext_external_semaphore_win32 = true;
                                    }
                                }
                            }
                        }
                    }
                }
                fnDestroyInstance(inst, nullptr);
            }
        }
        FreeLibrary(hVk);
    }

    return info;
}

HostSystemReport probe_host_system(const std::string& wsm_root) {
    HostSystemReport r{};
    r.os_version = read_os_version();
    r.cpu_name = read_cpu_brand_string();
    r.wsm_root = wsm_root;

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    r.logical_cpus = si.dwNumberOfProcessors;

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        r.total_ram_bytes = ms.ullTotalPhys;
        r.avail_ram_bytes = ms.ullAvailPhys;
    }

    ULARGE_INTEGER freeBytes{};
    if (GetDiskFreeSpaceExA(wsm_root.c_str(), &freeBytes, nullptr, nullptr)) {
        r.storage_free_bytes = freeBytes.QuadPart;
    }

    r.whpx = probe_whpx(true);
    r.primary_gpu = probe_primary_gpu();
    return r;
}

} // namespace wsm::core
#endif // _WIN32

namespace wsm::core {

namespace {
std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}
} // namespace

std::string host_report_to_json(const HostSystemReport& r) {
    std::ostringstream oss;
    oss << "{\n"
        << "  \"os_version\": \"" << json_escape(r.os_version) << "\",\n"
        << "  \"cpu_name\": \"" << json_escape(r.cpu_name) << "\",\n"
        << "  \"logical_cpus\": " << r.logical_cpus << ",\n"
        << "  \"total_ram_mb\": " << (r.total_ram_bytes / (1024ULL * 1024ULL)) << ",\n"
        << "  \"avail_ram_mb\": " << (r.avail_ram_bytes / (1024ULL * 1024ULL)) << ",\n"
        << "  \"wsm_root\": \"" << json_escape(r.wsm_root) << "\",\n"
        << "  \"storage_free_gb\": " << (r.storage_free_bytes / (1024ULL * 1024ULL * 1024ULL)) << ",\n"
        << "  \"whpx\": {\n"
        << "    \"dll_present\": " << (r.whpx.dll_present ? "true" : "false") << ",\n"
        << "    \"hypervisor_present\": " << (r.whpx.hypervisor_present ? "true" : "false") << ",\n"
        << "    \"partition_create_verified\": " << (r.whpx.partition_create_verified ? "true" : "false") << ",\n"
        << "    \"features_mask\": " << r.whpx.features_mask << ",\n"
        << "    \"extended_vm_exits_mask\": " << r.whpx.extended_vm_exits_mask << ",\n"
        << "    \"error_detail\": \"" << json_escape(r.whpx.error_detail) << "\"\n"
        << "  },\n"
        << "  \"gpu\": {\n"
        << "    \"name\": \"" << json_escape(r.primary_gpu.name) << "\",\n"
        << "    \"vendor_id\": " << r.primary_gpu.vendor_id << ",\n"
        << "    \"device_id\": " << r.primary_gpu.device_id << ",\n"
        << "    \"dedicated_vram_mb\": " << (r.primary_gpu.dedicated_vram_bytes / (1024ULL * 1024ULL)) << ",\n"
        << "    \"is_discrete\": " << (r.primary_gpu.is_discrete ? "true" : "false") << ",\n"
        << "    \"vulkan_supported\": " << (r.primary_gpu.vulkan_supported ? "true" : "false") << ",\n"
        << "    \"vulkan_api\": \"" << r.primary_gpu.vulkan_api_major << "."
                                    << r.primary_gpu.vulkan_api_minor << "."
                                    << r.primary_gpu.vulkan_api_patch << "\",\n"
        << "    \"ext_external_memory_win32\": " << (r.primary_gpu.ext_external_memory_win32 ? "true" : "false") << ",\n"
        << "    \"ext_external_semaphore_win32\": " << (r.primary_gpu.ext_external_semaphore_win32 ? "true" : "false") << "\n"
        << "  }\n"
        << "}";
    return oss.str();
}

} // namespace wsm::core
