#pragma once
// A window's frames on their way to the desktop: shared-memory buffers the display server reads
// straight from. Any thread pushes frames; only the event-loop thread takes, releases and frees.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace wsm::compositor::host {

struct Rect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool empty() const { return x1 <= x0 || y1 <= y0; }
    int width() const { return x1 - x0; }
    int height() const { return y1 - y0; }
};
Rect united(const Rect& a, const Rect& b);

// The display server's own handle on a buffer's memory (wl_buffer, an X shm segment).
struct NativeBuffer {
    virtual ~NativeBuffer() = default;
};

struct FrameBuffer {
    // Transparent pixels right of and below every frame. Under a fractional scale the surface is
    // a whole number of logical pixels, up to `scale` device pixels more than the frame; the
    // buffer has to cover those or the desktop would stretch the frame over them (a blur).
    static constexpr int kPad = 8;

    FrameBuffer() = default;
    ~FrameBuffer();
    FrameBuffer(const FrameBuffer&) = delete;
    FrameBuffer& operator=(const FrameBuffer&) = delete;
    bool allocate(int frame_w, int frame_h);

    enum class State { Free, Filled, Shown };   // Shown: the display server may still read it
    int fd = -1;
    uint8_t* data = nullptr;
    size_t bytes = 0;
    int width = 0, height = 0;                  // the frame
    int buffer_w = 0, buffer_h = 0, stride = 0; // with the padding
    State state = State::Free;
    Rect stale;                                 // where it is older than the newest frame
    std::unique_ptr<NativeBuffer> native;       // made and dropped on the event-loop thread
};

class FrameQueue {
public:
    // Any thread. The newest frame replaces one that was not shown yet, like Present(0). With
    // `dirty` only that part changed since the last frame (the pixels are the whole frame anyway).
    bool push(int width, int height, size_t stride, const uint8_t* bgra, const Rect* dirty);
    uint64_t pushed() const { return pushed_.load(); }
    // True for the first caller since the last taken(): one wake-up is enough for many frames.
    bool needs_wake() { return !wake_sent_.exchange(true); }

    // Event-loop thread. The newest frame not shown yet, and what changed since the one before.
    FrameBuffer* take(Rect& damage);
    // The display server let go of a buffer. True: a frame that had waited for it can be taken.
    bool released(FrameBuffer* buffer);
    // The window left the desktop (hidden, or about to be made anew): its buffers are ours again
    // and the last frame is there to take once more.
    void recall();
    void close();   // drops every buffer; later frames are refused

private:
    void fill(FrameBuffer& target, const uint8_t* bgra, size_t stride);
    void retire_other_sizes();

    std::mutex mu_;
    bool closed_ = false;
    int width_ = 0, height_ = 0;
    std::vector<std::unique_ptr<FrameBuffer>> buffers_;
    std::vector<std::unique_ptr<FrameBuffer>> retired_;   // wait for the event loop to free them
    std::vector<uint8_t> waiting_;   // a frame that found every buffer in use
    bool has_waiting_ = false;
    FrameBuffer* shown_ = nullptr;   // the last one taken
    Rect damage_;                    // since the last take()
    std::atomic<uint64_t> pushed_{0};
    std::atomic<bool> wake_sent_{false};
};

} // namespace wsm::compositor::host
