// SPDX-License-Identifier: GPL-3.0-or-later
//
// Lock-free Single-Producer Single-Consumer (SPSC) Ring Buffer
// Used for Core 0 (USB MIDI / MiniLab 3 UI) -> Core 1 (Hard-RT Audio DSP) communication.
// No mutexes, no allocations, wait-free on both ends.

#ifndef ZEPHYR_M1_LOCKFREE_RINGBUF_HPP
#define ZEPHYR_M1_LOCKFREE_RINGBUF_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace zm1 {

enum class EventType : uint8_t {
    NoteOn = 0,
    NoteOff,
    ControlChange,
    PitchBend,
    Aftertouch,
    ProgramChange,
    Damper,
    AllNotesOff,
    // High-level M1 parameter edit from MiniLab 3 Performance / Edit layers
    ParamDelta,
    ParamSet,
    ProgByteSet, // data1 = byte offset (0..142), data2 = byte value (0..255)
    FxRefresh,
    SaveUserPatch,
};

// Fixed-size POD event passed from Core 0 to Core 1
struct SynthEvent {
    EventType type;
    uint8_t   channel;   // MIDI channel 0..15
    uint8_t   data1;     // note / CC / param ID / program index
    uint8_t   data2;     // velocity / CC value / page ID
    int16_t   value;     // signed delta, pitch bend (-8192..8191), or absolute param value
    uint16_t  reserved;
};

template <typename T, size_t Capacity>
class LockFreeSpscRingBuf {
    static_assert((Capacity >= 2) && ((Capacity & (Capacity - 1)) == 0),
                  "Capacity must be a power of two >= 2");

public:
    LockFreeSpscRingBuf() = default;

    // Producer (Core 0) only
    bool push(const T &item) noexcept
    {
        const uint32_t head = head_.load(std::memory_order_relaxed);
        const uint32_t next = (head + 1u) & kMask;
        if (next == tail_.load(std::memory_order_acquire)) {
            return false; // Full
        }
        buf_[head] = item;
        head_.store(next, std::memory_order_release);
        return true;
    }

    // Consumer (Core 1) only
    bool pop(T &out) noexcept
    {
        const uint32_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) {
            return false; // Empty
        }
        out = buf_[tail];
        tail_.store((tail + 1u) & kMask, std::memory_order_release);
        return true;
    }

    bool empty() const noexcept
    {
        return tail_.load(std::memory_order_acquire) ==
               head_.load(std::memory_order_acquire);
    }

    uint32_t size() const noexcept
    {
        const uint32_t h = head_.load(std::memory_order_acquire);
        const uint32_t t = tail_.load(std::memory_order_acquire);
        return (h - t) & kMask;
    }

    void reset() noexcept
    {
        head_.store(0, std::memory_order_relaxed);
        tail_.store(0, std::memory_order_relaxed);
    }

private:
    static constexpr uint32_t kMask = static_cast<uint32_t>(Capacity - 1u);

    alignas(64) std::atomic<uint32_t> head_{0};
    alignas(64) std::atomic<uint32_t> tail_{0};
    T buf_[Capacity]{};
};

} // namespace zm1

#endif // ZEPHYR_M1_LOCKFREE_RINGBUF_HPP
