#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace wsm::services {

// Bidirectional bridge to the desktop's clipboard. On Linux it's platform/clipboard.hpp's Wayland
// or X11 clipboard; the text WSM itself put there is never reported back.
class ClipboardBridge {
public:
    ClipboardBridge();
    ~ClipboardBridge();

    using TextCallback = std::function<void(const std::string& utf8_text)>;

    bool start(TextCallback on_host_clipboard_change);
    void stop();
    bool set_host_text(const std::string& utf8_text);
    std::string get_host_text() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Low-Latency WASAPI Audio Output Bridge (CoreAudio PCM -> Windows WASAPI). On Linux the same class
// plays through PipeWire (platform/audio.hpp).
class WasapiAudioBridge {
public:
    WasapiAudioBridge();
    ~WasapiAudioBridge();

    bool initialize(uint32_t sample_rate = 48000, uint16_t channels = 2);
    void shutdown();
    bool write_float_pcm(const float* interleaved_samples, uint32_t frame_count);
    std::string device_name() const;
    bool is_initialized() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

using AudioBridge = WasapiAudioBridge;

// Shared Folder Security & Mapping Manager
struct SharedFolderMapping {
    std::string id;
    std::string host_path;
    std::string guest_mount; // e.g., /Volumes/WSM-Shared/<id>
    bool read_only = false;
};

class SharedFolderManager {
public:
    bool add_mapping(const SharedFolderMapping& mapping, std::string& err);
    bool remove_mapping(const std::string& id);
    std::vector<SharedFolderMapping> list() const;
    // Validates that a relative guest path stays strictly inside the mapped host folder
    bool resolve_safe_host_path(const std::string& mapping_id, const std::string& rel_path, std::string& out_path) const;

private:
    std::vector<SharedFolderMapping> mappings_;
};

} // namespace wsm::services
