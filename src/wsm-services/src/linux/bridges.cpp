// ClipboardBridge and WasapiAudioBridge on Linux: the platform layer's clipboard and audio output
// behind the classes the runtime already uses.
#include "wsm/services.hpp"

#include "wsm/platform/audio.hpp"
#include "wsm/platform/clipboard.hpp"

#include <atomic>
#include <mutex>

namespace wsm::services {

namespace {
constexpr const char* kText = "text/plain;charset=utf-8";
}

struct ClipboardBridge::Impl {
    std::mutex mu;                 // start and stop
    std::mutex state_mu;           // below; never held while calling the clipboard or the callback
    TextCallback on_change;
    bool sent = false;             // last_sent is the newest text on the clipboard
    std::string last_sent;
    platform::Clipboard clipboard;

    void changed(const platform::ClipboardData& data) {
        const auto it = data.find(kText);
        TextCallback cb;
        {
            std::lock_guard<std::mutex> lk(state_mu);
            // A clipboard manager that takes a copy over offers WSM's text as its own. The Mac has
            // that text already, and sending it back would go round in circles.
            const bool same = sent && it != data.end() && it->second == last_sent;
            if (!same) sent = false;
            if (same || it == data.end()) return;
            cb = on_change;
        }
        if (cb) cb(it->second);
    }
    // Also for set_host_text and get_host_text without start(), as on Windows.
    bool ensure() {
        std::lock_guard<std::mutex> lk(mu);
        return clipboard.start([this](const platform::ClipboardData& d) { changed(d); });
    }
};

ClipboardBridge::ClipboardBridge() : impl_(std::make_unique<Impl>()) {}
ClipboardBridge::~ClipboardBridge() { stop(); }

bool ClipboardBridge::start(TextCallback on_host_clipboard_change) {
    {
        std::lock_guard<std::mutex> lk(impl_->state_mu);
        if (!impl_->on_change) impl_->on_change = std::move(on_host_clipboard_change);
    }
    if (impl_->ensure()) return true;
    std::lock_guard<std::mutex> lk(impl_->state_mu);
    impl_->on_change = nullptr;
    return false;
}

void ClipboardBridge::stop() {
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->clipboard.stop();
    }
    std::lock_guard<std::mutex> lk(impl_->state_mu);
    impl_->on_change = nullptr;
    impl_->sent = false;
}

bool ClipboardBridge::set_host_text(const std::string& utf8_text) {
    if (!impl_->ensure()) return false;
    {
        std::lock_guard<std::mutex> lk(impl_->state_mu);
        impl_->sent = true;
        impl_->last_sent = utf8_text;
    }
    return impl_->clipboard.set({{kText, utf8_text}});
}

std::string ClipboardBridge::get_host_text() const {
    if (!impl_->ensure()) return {};
    const auto data = impl_->clipboard.get();
    const auto it = data.find(kText);
    return it == data.end() ? std::string() : it->second;
}

struct WasapiAudioBridge::Impl {
    std::mutex mutex;
    platform::AudioOutput output;
    std::atomic<bool> initialized{false};
};

WasapiAudioBridge::WasapiAudioBridge() : impl_(std::make_unique<Impl>()) {}
WasapiAudioBridge::~WasapiAudioBridge() { shutdown(); }

bool WasapiAudioBridge::initialize(uint32_t sample_rate, uint16_t channels) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized.load()) impl_->initialized.store(impl_->output.open(sample_rate, channels));
    return impl_->initialized.load();
}

void WasapiAudioBridge::shutdown() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->output.close();
    impl_->initialized.store(false);
}

bool WasapiAudioBridge::write_float_pcm(const float* interleaved_samples, uint32_t frame_count) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized.load() || !interleaved_samples || frame_count == 0) return false;
    return impl_->output.write(interleaved_samples, frame_count) > 0;
}

std::string WasapiAudioBridge::device_name() const { return impl_->output.device_name(); }
bool WasapiAudioBridge::is_initialized() const noexcept { return impl_->initialized.load(); }

} // namespace wsm::services
