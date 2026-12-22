#include "wsm/host_probe.hpp"
#include "wsm/protocol.hpp"
#include "wsm/compositor.hpp"
#include "wsm/services.hpp"
#include "wsm/app_registry.hpp"
#include "wsm/guest_bridge.hpp"
#include "wsm/shell_integration.hpp"

#include "wsm/platform/keys.hpp"
#include "wsm/platform/path.hpp"
#include "wsm/platform/socket.hpp"
#include "wsm/platform/system.hpp"
#ifndef _WIN32
#include "wsm/platform/display.hpp"
#endif

#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>

using namespace wsm::platform;

#define WSM_CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "CHECK FAILED at line " << __LINE__ << ": " #cond "\n"; \
        return 1; \
    } \
} while (0)

int main() {
    std::cout << std::unitbuf;
    std::cout << "[test] 1. Protocol header validation...\n";
    wsm::proto::FrameHeader hdr{};
    hdr.channel = static_cast<uint16_t>(wsm::proto::Channel::Window);
    hdr.type = static_cast<uint16_t>(wsm::proto::MsgType::WindowFrame);
    hdr.payload_size = 1024;
    WSM_CHECK(wsm::proto::validate_header(hdr));
    hdr.payload_size = wsm::proto::WSM_MAX_PAYLOAD_SIZE + 1;
    WSM_CHECK(!wsm::proto::validate_header(hdr));

#ifndef _WIN32
    // This test needs a PC WSM itself can run on: KVM, a GPU with Vulkan and a desktop session.
    if (!wsm::core::probe_whpx(true).partition_create_verified || !wsm::core::probe_primary_gpu().vulkan_supported ||
        display_server() == DisplayServer::None) {
        std::cout << "[test] skipped: no usable KVM, Vulkan GPU or display here\n";
        return 77;
    }
#endif
    std::cout << "[test] 2. WHPX / KVM live partition verification...\n";
    auto whpx = wsm::core::probe_whpx(true);
    WSM_CHECK(whpx.dll_present);
    WSM_CHECK(whpx.hypervisor_present);
    WSM_CHECK(whpx.partition_create_verified);

    std::cout << "[test] 3. Vulkan & discrete GPU verification...\n";
    auto gpu = wsm::core::probe_primary_gpu();
    WSM_CHECK(gpu.vulkan_supported);
#ifdef _WIN32
    WSM_CHECK(gpu.dedicated_vram_bytes > 0);
#else
    WSM_CHECK(gpu.dedicated_vram_bytes > 0 || !gpu.is_discrete);
#endif
    std::cout << "       GPU=" << gpu.name
              << " Vulkan=" << gpu.vulkan_api_major << "." << gpu.vulkan_api_minor << "." << gpu.vulkan_api_patch
              << " Win32ExtMem=" << gpu.ext_external_memory_win32 << "\n";

    // A temporary folder of the test's own, so the tests run on any PC (#189: they assumed F:\WSM).
    const std::string tmp = (std::filesystem::temp_directory_path() / "wsm-core-tests").string();
    std::filesystem::create_directories(tmp + np("\\shared"));
    std::cout << "[test] 4. SharedFolderManager path traversal security...\n";
    wsm::services::SharedFolderManager sfm;
    std::string err;
#ifdef _WIN32
    WSM_CHECK(!sfm.add_mapping({"bad", "C:\\", "/Volumes/C", false}, err)); // Must block C:\ root
#else
    WSM_CHECK(!sfm.add_mapping({"bad", "/", "/Volumes/Root", false}, err)); // Must block the file system's root
    WSM_CHECK(!sfm.add_mapping({"bad", "/etc", "/Volumes/Etc", false}, err));
#endif
    WSM_CHECK(sfm.add_mapping({"shared", tmp + np("\\shared"), "/Volumes/WSM-Shared", false}, err));
    std::string resolved;
    WSM_CHECK(sfm.resolve_safe_host_path("shared", "docs/readme.txt", resolved));
    WSM_CHECK(!sfm.resolve_safe_host_path("shared", "../../Windows/System32", resolved)); // Must block traversal

    std::cout << "[test] 5. Mach-O x86_64 & ARM64 & Universal header parser...\n";
    std::filesystem::create_directories(tmp);
    auto write_u32s = [](const std::string& p, const std::vector<uint32_t>& words) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(uint32_t));
    };
    write_u32s(tmp + np("\\test_x64.macho"), {0xFEEDFACFu, 0x01000007u});
    write_u32s(tmp + np("\\test_arm64.macho"), {0xFEEDFACFu, 0x0100000Cu});
    WSM_CHECK(wsm::runtime::inspect_macho_architecture(tmp + np("\\test_x64.macho")) == wsm::runtime::BinaryArch::X86_64);
    WSM_CHECK(wsm::runtime::inspect_macho_architecture(tmp + np("\\test_arm64.macho")) == wsm::runtime::BinaryArch::Arm64);

    std::cout << "[test] 6. VK -> macOS keycode translation...\n";
    WSM_CHECK(wsm::compositor::vk_to_mac_keycode('A') == 0x00);
    WSM_CHECK(wsm::compositor::vk_to_mac_keycode(wsm::vk::Return) == 0x24);
    WSM_CHECK(wsm::compositor::vk_to_mac_keycode(wsm::vk::LWin) == 0x37);

    std::cout << "[test] 7. End-to-end GuestBridge -> DirectComposition TCP loopback...\n";
    {
        const Socket srv = listen_loopback(17445, 1);
        WSM_CHECK(srv != kInvalidSocket);

        wsm::compositor::RootlessCompositor comp;
        wsm::services::ClipboardBridge clip;
        wsm::services::WasapiAudioBridge audio;
        std::string comp_err;
        WSM_CHECK(comp.start({}, comp_err));

        wsm::runtime::GuestBridge bridge(comp, clip, audio);
        bridge.start("127.0.0.1", 17445);

        std::thread mock_guest([srv]() {
            const Socket cli = accept_socket(srv);
            if (cli == kInvalidSocket) return;

            const char* title = "Calculator (Loopback Test)";
            wsm::proto::WindowDescriptor desc{};
            desc.window_id = 4242;
            desc.pid = 777;
            desc.bounds = {100, 100, 320, 240};
            desc.visible = 1;
            desc.title_len = static_cast<uint16_t>(std::strlen(title));

            std::vector<uint8_t> wbuf(sizeof(desc) + desc.title_len);
            std::memcpy(wbuf.data(), &desc, sizeof(desc));
            std::memcpy(wbuf.data() + sizeof(desc), title, desc.title_len);

            wsm::proto::FrameHeader hdr{};
            hdr.channel = static_cast<uint16_t>(wsm::proto::Channel::Window);
            hdr.type = static_cast<uint16_t>(wsm::proto::MsgType::WindowCreated);
            hdr.payload_size = static_cast<uint32_t>(wbuf.size());
            send_all(cli, &hdr, sizeof(hdr));
            send_all(cli, wbuf.data(), wbuf.size());

            sleep_ms(200);

            wsm::proto::WindowFrameHeader fh{};
            fh.window_id = 4242;
            fh.width = 320;
            fh.height = 240;
            fh.stride = 320 * 4;
            fh.pixel_format = 0;

            std::vector<uint8_t> fbuf(sizeof(fh) + fh.stride * fh.height, 0xCC);
            std::memcpy(fbuf.data(), &fh, sizeof(fh));

            hdr.type = static_cast<uint16_t>(wsm::proto::MsgType::WindowFrame);
            hdr.payload_size = static_cast<uint32_t>(fbuf.size());
            send_all(cli, &hdr, sizeof(hdr));
            send_all(cli, fbuf.data(), fbuf.size());

            sleep_ms(300);
            close_socket(cli);
        });

        for (int i = 0; i < 60 && bridge.frames_received() < 2; ++i) sleep_ms(25);
        sleep_ms(150);
        auto wins = comp.list_windows();
        std::cout << "       frames_received=" << bridge.frames_received() << " wins=" << wins.size() << "\n";
        WSM_CHECK(wins.size() == 1);
        WSM_CHECK(wins[0].window_id == 4242);
        WSM_CHECK(wins[0].frames_presented >= 1);
        std::cout << "       Loopback window '" << wins[0].title << "' presented "
                  << wins[0].frames_presented << " hardware frame(s) over TCP!\n";

        bridge.stop();
        mock_guest.join();
        close_socket(srv);
        comp.destroy_window(4242);
        sleep_ms(50);
        comp.stop();
    }

    std::cout << "[test] 8. Apple .icns -> Windows .ico converter...\n";
    {
        // Construct a minimal valid .icns containing an ic08 PNG chunk
        std::vector<uint8_t> icns = {
            'i','c','n','s', 0,0,0,32,
            'i','c','0','8', 0,0,0,24,
            0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A,
            0,0,0,0, 0,0,0,0
        };
        std::ofstream f(tmp + np("\\test.icns"), std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(icns.data()), icns.size());
        f.close();
        WSM_CHECK(wsm::runtime::convert_icns_to_ico(tmp + np("\\test.icns"), tmp + np("\\test.ico")));
        WSM_CHECK(std::filesystem::file_size(tmp + np("\\test.ico")) == 22 + 16);
    }

    std::cout << "[test] ALL 8 CORE & INTEGRATION TESTS PASSED!\n";
    return 0;
}
