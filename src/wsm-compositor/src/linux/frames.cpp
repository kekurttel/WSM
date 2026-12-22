#include "frames.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

namespace wsm::compositor::host {

namespace {
// Compositors give a buffer back once they copied it or when the next one replaces it, so three
// are enough; the fourth covers one that holds on for a frame longer.
constexpr size_t kMaxBuffers = 4;
constexpr int kMaxFrameSide = 32767 - FrameBuffer::kPad;
} // namespace

Rect united(const Rect& a, const Rect& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    return {std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1)};
}

FrameBuffer::~FrameBuffer() {
    native.reset();
    if (data) munmap(data, bytes);
    if (fd >= 0) close(fd);
}

bool FrameBuffer::allocate(int frame_w, int frame_h) {
    width = frame_w; height = frame_h;
    buffer_w = frame_w + kPad; buffer_h = frame_h + kPad;
    stride = buffer_w * 4;
    bytes = static_cast<size_t>(stride) * static_cast<size_t>(buffer_h);
    if (bytes > INT32_MAX) return false;   // wl_shm sizes are int32
    fd = memfd_create("wsm-frame", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return false;
    if (ftruncate(fd, static_cast<off_t>(bytes)) != 0) return false;
    // It never shrinks: the display server needs no guard against a vanishing mapping.
    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_SEAL);
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) return false;
    data = static_cast<uint8_t*>(p);
    stale = {0, 0, frame_w, frame_h};
    return true;
}

// Brings the target up to date with the newest frame. Caller holds mu_.
void FrameQueue::fill(FrameBuffer& target, const uint8_t* bgra, size_t stride) {
    const Rect r = target.stale;
    const size_t row = static_cast<size_t>(r.width()) * 4;
    for (int y = r.y0; y < r.y1; ++y)
        std::memcpy(target.data + static_cast<size_t>(y) * target.stride + static_cast<size_t>(r.x0) * 4,
                    bgra + static_cast<size_t>(y) * stride + static_cast<size_t>(r.x0) * 4, row);
    target.stale = {};
    target.state = FrameBuffer::State::Filled;
}

// Caller holds mu_. Buffers still shown stay until the display server releases them.
void FrameQueue::retire_other_sizes() {
    for (auto it = buffers_.begin(); it != buffers_.end();) {
        auto& b = **it;
        if ((b.width != width_ || b.height != height_) && b.state != FrameBuffer::State::Shown) {
            retired_.push_back(std::move(*it));
            it = buffers_.erase(it);
        } else {
            ++it;
        }
    }
}

bool FrameQueue::push(int width, int height, size_t stride, const uint8_t* bgra, const Rect* dirty) {
    if (width <= 0 || height <= 0 || width > kMaxFrameSide || height > kMaxFrameSide) return false;
    if (stride < static_cast<size_t>(width) * 4) return false;
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) return false;
    Rect changed{0, 0, width, height};
    if (width != width_ || height != height_) {
        width_ = width; height_ = height;
        retire_other_sizes();
        waiting_.clear();
        has_waiting_ = false;
        damage_ = {};
    } else if (dirty) {
        changed = *dirty;
    }
    FrameBuffer* target = nullptr;
    size_t same_size = 0;
    for (auto& b : buffers_) {
        if (b->width != width || b->height != height) continue;
        ++same_size;
        b->stale = united(b->stale, changed);
        if (b->state == FrameBuffer::State::Filled) target = b.get();   // not shown yet: replace it
        else if (b->state == FrameBuffer::State::Free && !target) target = b.get();
    }
    if (!target && same_size < kMaxBuffers) {
        auto fresh = std::make_unique<FrameBuffer>();
        if (!fresh->allocate(width, height)) return false;
        target = fresh.get();
        buffers_.push_back(std::move(fresh));
    }
    if (target) {
        fill(*target, bgra, stride);
        has_waiting_ = false;
    } else {
        // Every buffer is in the display server's hands: keep the pixels until one comes back.
        const size_t row = static_cast<size_t>(width) * 4;
        waiting_.resize(row * static_cast<size_t>(height));
        for (int y = 0; y < height; ++y)
            std::memcpy(waiting_.data() + static_cast<size_t>(y) * row, bgra + static_cast<size_t>(y) * stride, row);
        has_waiting_ = true;
    }
    damage_ = united(damage_, changed);
    pushed_.fetch_add(1);
    return true;
}

FrameBuffer* FrameQueue::take(Rect& damage) {
    std::vector<std::unique_ptr<FrameBuffer>> drop;   // freed outside the lock
    wake_sent_.store(false);
    std::lock_guard<std::mutex> lock(mu_);
    drop.swap(retired_);
    for (auto& b : buffers_) {
        if (b->state != FrameBuffer::State::Filled) continue;
        b->state = FrameBuffer::State::Shown;
        damage = damage_;
        damage_ = {};
        shown_ = b.get();
        return shown_;
    }
    return nullptr;
}

bool FrameQueue::released(FrameBuffer* buffer) {
    std::unique_ptr<FrameBuffer> drop;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = std::find_if(buffers_.begin(), buffers_.end(), [&](const auto& b) { return b.get() == buffer; });
    if (it == buffers_.end()) return false;
    if (buffer->width != width_ || buffer->height != height_) {
        if (shown_ == buffer) shown_ = nullptr;
        drop = std::move(*it);
        buffers_.erase(it);
        return false;
    }
    buffer->state = FrameBuffer::State::Free;
    if (!has_waiting_) return false;
    has_waiting_ = false;
    fill(*buffer, waiting_.data(), static_cast<size_t>(width_) * 4);
    waiting_ = {};
    return true;
}

void FrameQueue::recall() {
    std::vector<std::unique_ptr<FrameBuffer>> drop;
    std::lock_guard<std::mutex> lock(mu_);
    FrameBuffer* last = nullptr;
    for (auto it = buffers_.begin(); it != buffers_.end();) {
        auto& b = **it;
        if (b.width != width_ || b.height != height_) {
            drop.push_back(std::move(*it));
            it = buffers_.erase(it);
            continue;
        }
        b.native.reset();
        if (b.state == FrameBuffer::State::Shown) {
            b.state = FrameBuffer::State::Free;
            if (&b == shown_ && b.stale.empty()) last = &b;
        } else if (b.state == FrameBuffer::State::Filled) {
            last = nullptr;
            shown_ = nullptr;
        }
        ++it;
    }
    if (has_waiting_ && !buffers_.empty()) {
        fill(*buffers_.front(), waiting_.data(), static_cast<size_t>(width_) * 4);
        waiting_ = {};
        has_waiting_ = false;
    } else if (last && shown_) {
        last->state = FrameBuffer::State::Filled;
    }
    shown_ = nullptr;
    damage_ = {0, 0, width_, height_};
}

void FrameQueue::close() {
    std::vector<std::unique_ptr<FrameBuffer>> drop, more;
    std::lock_guard<std::mutex> lock(mu_);
    closed_ = true;
    drop.swap(buffers_);
    more.swap(retired_);
    waiting_ = {};
    has_waiting_ = false;
    shown_ = nullptr;
}

} // namespace wsm::compositor::host
