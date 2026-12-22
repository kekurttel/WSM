#pragma once
// Sound output as a PipeWire stream (PulseAudio programs' mixer shows it as any other).
#include <cstdint>
#include <memory>
#include <string>

namespace wsm::platform {

class AudioOutput {
public:
    AudioOutput();
    ~AudioOutput();
    AudioOutput(const AudioOutput&) = delete;
    AudioOutput& operator=(const AudioOutput&) = delete;
    bool open(uint32_t sample_rate, uint16_t channels, std::string* error = nullptr);
    void close();
    // Interleaved float samples; returns the frames taken (less than given when the buffer is full).
    uint32_t write(const float* samples, uint32_t frames);
    std::string device_name() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::platform
