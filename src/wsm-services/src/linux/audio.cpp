// Sound output through PipeWire: a playback stream on PipeWire's own thread, fed from a ring that
// write() fills and the realtime callback empties without a lock.
#include "wsm/platform/audio.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/json.h>
#include <spa/utils/result.h>

namespace wsm::platform {

namespace {

// One writer, one reader, both counting frames that never wrap in practice (64 bits).
class Ring {
public:
    void reset(uint32_t frames, uint16_t channels) {
        frames_ = frames;
        channels_ = channels;
        samples_.assign(static_cast<size_t>(frames) * channels, 0.0f);
        read_.store(0);
        write_.store(0);
    }
    uint32_t put(const float* in, uint32_t frames) {
        const uint64_t w = write_.load(std::memory_order_relaxed);
        const uint32_t n = std::min(frames, frames_ - static_cast<uint32_t>(w - read_.load(std::memory_order_acquire)));
        copy(w, n, [&](size_t at, size_t done, size_t count) { std::memcpy(&samples_[at], in + done, count * sizeof(float)); });
        write_.store(w + n, std::memory_order_release);
        return n;
    }
    uint32_t take(float* out, uint32_t frames) {
        const uint64_t r = read_.load(std::memory_order_relaxed);
        const uint32_t n = std::min(frames, static_cast<uint32_t>(write_.load(std::memory_order_acquire) - r));
        copy(r, n, [&](size_t at, size_t done, size_t count) { std::memcpy(out + done, &samples_[at], count * sizeof(float)); });
        read_.store(r + n, std::memory_order_release);
        return n;
    }
    // The reader's side only: old sound isn't played after a pause.
    void skip_all() { read_.store(write_.load(std::memory_order_acquire), std::memory_order_release); }

private:
    template <class F> void copy(uint64_t from, uint32_t n, F&& piece) {
        const size_t start = static_cast<size_t>(from % frames_);
        const size_t first = std::min<size_t>(n, frames_ - start);
        if (first) piece(start * channels_, 0, first * channels_);
        if (n > first) piece(0, first * channels_, (n - first) * channels_);
    }
    uint32_t frames_ = 0;
    uint16_t channels_ = 0;
    std::vector<float> samples_;
    std::atomic<uint64_t> read_{0}, write_{0};
};

// The order of a WAVE file, which is also what the guest's mixer and Windows use.
void set_channel_map(spa_audio_info_raw& info) {
    static const std::vector<uint32_t> maps[] = {
        {SPA_AUDIO_CHANNEL_MONO},
        {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR},
        {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC},
        {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR},
        {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC, SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR},
        {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC, SPA_AUDIO_CHANNEL_LFE, SPA_AUDIO_CHANNEL_SL,
         SPA_AUDIO_CHANNEL_SR},
        {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC, SPA_AUDIO_CHANNEL_LFE, SPA_AUDIO_CHANNEL_RC,
         SPA_AUDIO_CHANNEL_SL, SPA_AUDIO_CHANNEL_SR},
        {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC, SPA_AUDIO_CHANNEL_LFE, SPA_AUDIO_CHANNEL_RL,
         SPA_AUDIO_CHANNEL_RR, SPA_AUDIO_CHANNEL_SL, SPA_AUDIO_CHANNEL_SR}};
    if (info.channels >= 1 && info.channels <= std::size(maps)) {
        const auto& m = maps[info.channels - 1];
        std::copy(m.begin(), m.end(), info.position);
        return;
    }
    for (uint32_t i = 0; i < info.channels; ++i) info.position[i] = SPA_AUDIO_CHANNEL_AUX0 + i;
}

} // namespace

struct AudioOutput::Impl {
    std::mutex mu;   // open, close and write; the realtime callback never takes it
    bool opened = false;
    uint32_t rate = 48000;
    uint16_t channels = 2;
    Ring ring;

    // Below: used with the thread loop's lock, on its thread or while it's stopped.
    pw_thread_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_registry* registry = nullptr;
    pw_metadata* metadata = nullptr;
    pw_stream* stream = nullptr;
    spa_source* retry = nullptr;
    spa_hook core_hook{}, registry_hook{}, metadata_hook{}, stream_hook{};
    int sync_seq = 0;
    bool synced = false, lost = false;

    mutable std::mutex name_mu;
    std::map<uint32_t, std::pair<std::string, std::string>> sinks;   // id -> node.name, description
    std::string default_sink;                                        // node.name

    static Impl& self(void* p) { return *static_cast<Impl*>(p); }

    // ---- the connection

    bool connect() {
        lost = synced = false;
        core = pw_context_connect(context, nullptr, 0);
        if (!core) return false;
        static const pw_core_events events = [] {
            pw_core_events e{};
            e.version = PW_VERSION_CORE_EVENTS;
            e.done = [](void* p, uint32_t id, int seq) {
                if (id == PW_ID_CORE && seq == self(p).sync_seq) { self(p).synced = true; pw_thread_loop_signal(self(p).loop, false); }
            };
            e.error = [](void* p, uint32_t id, int, int res, const char*) {
                if (id == PW_ID_CORE && res == -EPIPE) self(p).disconnected();
            };
            return e;
        }();
        spa_zero(core_hook);
        pw_core_add_listener(core, &core_hook, &events, this);

        static const pw_registry_events found = [] {
            pw_registry_events e{};
            e.version = PW_VERSION_REGISTRY_EVENTS;
            e.global = [](void* p, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) { self(p).global(id, type, props); };
            e.global_remove = [](void* p, uint32_t id) {
                std::lock_guard<std::mutex> lk(self(p).name_mu);
                self(p).sinks.erase(id);
            };
            return e;
        }();
        registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
        spa_zero(registry_hook);
        if (registry) pw_registry_add_listener(registry, &registry_hook, &found, this);
        if (!make_stream()) { disconnect(); return false; }
        sync_seq = pw_core_sync(core, PW_ID_CORE, 0);
        return true;
    }

    void disconnect() {
        if (stream) pw_stream_destroy(stream);
        if (metadata) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(metadata));
        if (registry) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
        if (core) pw_core_disconnect(core);
        stream = nullptr;
        metadata = nullptr;
        registry = nullptr;
        core = nullptr;
        std::lock_guard<std::mutex> lk(name_mu);
        sinks.clear();
        default_sink.clear();
    }

    // PipeWire restarted (or went away): connect again from a timer, not from inside its callback.
    void disconnected() {
        lost = true;
        pw_thread_loop_signal(loop, false);
        if (retry) retry_in(300);
    }

    void retry_in(int ms) {
        timespec t{ms / 1000, (ms % 1000) * 1000000L};
        pw_loop_update_timer(pw_thread_loop_get_loop(loop), retry, &t, nullptr, false);
    }

    void on_retry() {
        disconnect();
        ring.skip_all();   // no stream runs now, so this thread may act as the ring's reader
        if (!connect()) retry_in(1000);
    }

    // ---- the stream

    bool make_stream() {
        const std::string latency = std::to_string(rate / 50) + "/" + std::to_string(rate);   // 20 ms, as on Windows
        pw_properties* props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_MEDIA_ROLE,
                                                 "Movie", PW_KEY_APP_NAME, "WSM", PW_KEY_APP_ID, "wsm", PW_KEY_APP_ICON_NAME, "wsm",
                                                 PW_KEY_NODE_NAME, "wsm", PW_KEY_NODE_DESCRIPTION, "WSM (Mac apps)", PW_KEY_MEDIA_NAME,
                                                 "Mac apps", PW_KEY_NODE_LATENCY, latency.c_str(), nullptr);
        stream = pw_stream_new(core, "WSM", props);
        if (!stream) return false;
        static const pw_stream_events events = [] {
            pw_stream_events e{};
            e.version = PW_VERSION_STREAM_EVENTS;
            e.process = [](void* p) { self(p).process(); };
            e.state_changed = [](void* p, pw_stream_state, pw_stream_state now, const char*) {
                if (now == PW_STREAM_STATE_ERROR && self(p).retry) self(p).retry_in(1000);
            };
            return e;
        }();
        spa_zero(stream_hook);
        pw_stream_add_listener(stream, &stream_hook, &events, this);

        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_F32;
        info.rate = rate;
        info.channels = channels;
        set_channel_map(info);
        uint8_t buffer[2048];
        spa_pod_builder b;
        spa_pod_builder_init(&b, buffer, sizeof(buffer));
        const spa_pod* params[] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};
        return pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                                 static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                                              PW_STREAM_FLAG_RT_PROCESS),
                                 params, 1) >= 0;
    }

    // PipeWire's realtime thread.
    void process() {
        pw_buffer* b = pw_stream_dequeue_buffer(stream);
        if (!b) return;
        spa_data& d = b->buffer->datas[0];
        const uint32_t stride = channels * static_cast<uint32_t>(sizeof(float));
        uint32_t frames = 0;
        if (d.data) {
            frames = d.maxsize / stride;
            if (b->requested) frames = std::min(frames, static_cast<uint32_t>(b->requested));
            float* out = static_cast<float*>(d.data);
            const uint32_t got = ring.take(out, frames);
            std::memset(out + static_cast<size_t>(got) * channels, 0, static_cast<size_t>(frames - got) * stride);   // silence
        }
        d.chunk->offset = 0;
        d.chunk->stride = static_cast<int32_t>(stride);
        d.chunk->size = frames * stride;
        pw_stream_queue_buffer(stream, b);
    }

    // ---- the default output's name

    void global(uint32_t id, const char* type, const spa_dict* props) {
        if (!props) return;
        auto prop = [&](const char* k) { const char* v = spa_dict_lookup(props, k); return std::string(v ? v : ""); };
        if (!std::strcmp(type, PW_TYPE_INTERFACE_Node) && prop(PW_KEY_MEDIA_CLASS) == "Audio/Sink") {
            std::string text = prop(PW_KEY_NODE_DESCRIPTION);
            if (text.empty()) text = prop(PW_KEY_NODE_NAME);
            std::lock_guard<std::mutex> lk(name_mu);
            sinks[id] = {prop(PW_KEY_NODE_NAME), text};
        } else if (!std::strcmp(type, PW_TYPE_INTERFACE_Metadata) && prop("metadata.name") == "default" && !metadata) {
            metadata = static_cast<pw_metadata*>(pw_registry_bind(registry, id, type, PW_VERSION_METADATA, 0));
            if (!metadata) return;
            static const pw_metadata_events events = [] {
                pw_metadata_events e{};
                e.version = PW_VERSION_METADATA_EVENTS;
                e.property = [](void* p, uint32_t, const char* key, const char*, const char* value) {
                    if (key && std::strcmp(key, "default.audio.sink") != 0) return 0;
                    char name[512] = "";   // {"name":"alsa_output..."}
                    if (value) spa_json_str_object_find(value, std::strlen(value), "name", name, sizeof(name));
                    std::lock_guard<std::mutex> lk(self(p).name_mu);
                    self(p).default_sink = name;
                    return 0;
                };
                return e;
            }();
            spa_zero(metadata_hook);
            pw_metadata_add_listener(metadata, &metadata_hook, &events, this);
        }
    }

    // Waits until the server answered everything asked so far. The loop is locked.
    bool sync() {
        synced = false;
        sync_seq = pw_core_sync(core, PW_ID_CORE, 0);
        timespec end;
        pw_thread_loop_get_time(loop, &end, 2 * SPA_NSEC_PER_SEC);
        while (!synced && !lost)
            if (pw_thread_loop_timed_wait_full(loop, &end) < 0) return false;
        return !lost;
    }

    void close_locked() {
        if (!loop) return;
        pw_thread_loop_lock(loop);
        if (retry) pw_loop_destroy_source(pw_thread_loop_get_loop(loop), retry);
        retry = nullptr;
        disconnect();
        pw_thread_loop_unlock(loop);
        pw_thread_loop_stop(loop);
        if (context) pw_context_destroy(context);
        pw_thread_loop_destroy(loop);
        context = nullptr;
        loop = nullptr;
        opened = false;
    }
};

AudioOutput::AudioOutput() : impl_(std::make_unique<Impl>()) {}
AudioOutput::~AudioOutput() { close(); }

bool AudioOutput::open(uint32_t sample_rate, uint16_t channels, std::string* error) {
    auto& d = *impl_;
    std::lock_guard<std::mutex> lk(d.mu);
    if (d.opened) return true;
    if (sample_rate < 8000 || sample_rate > 384000 || channels == 0 || channels > 32) {
        if (error) *error = "Unsupported sound format.";
        return false;
    }
    static std::once_flag once;
    std::call_once(once, [] { pw_init(nullptr, nullptr); });
    d.rate = sample_rate;
    d.channels = channels;
    // Three periods of 20 ms: one being played, one waiting, and room for a guest packet that comes
    // early. When it's full write() takes less, so the sound never falls further behind.
    d.ring.reset(sample_rate / 50 * 3, channels);
    d.loop = pw_thread_loop_new("wsm-audio", nullptr);
    d.context = d.loop ? pw_context_new(pw_thread_loop_get_loop(d.loop), nullptr, 0) : nullptr;
    bool ok = d.context && pw_thread_loop_start(d.loop) >= 0;
    if (ok) {
        pw_thread_loop_lock(d.loop);
        // Twice: the first answer brings the list of outputs, the second which one is the default.
        ok = d.connect() && d.sync() && d.sync();
        if (ok)
            d.retry = pw_loop_add_timer(pw_thread_loop_get_loop(d.loop), [](void* p, uint64_t) { Impl::self(p).on_retry(); }, &d);
        pw_thread_loop_unlock(d.loop);
    }
    if (!ok) {
        d.close_locked();
        if (error) *error = "PipeWire isn't running.";
        return false;
    }
    d.opened = true;
    return true;
}

void AudioOutput::close() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->close_locked();
}

uint32_t AudioOutput::write(const float* samples, uint32_t frames) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->opened && samples ? impl_->ring.put(samples, frames) : 0;
}

std::string AudioOutput::device_name() const {
    std::lock_guard<std::mutex> lk(impl_->name_mu);
    for (const auto& [id, sink] : impl_->sinks)
        if (sink.first == impl_->default_sink) return sink.second;
    return impl_->default_sink;
}

} // namespace wsm::platform
