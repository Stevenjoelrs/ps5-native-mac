// Shared state of an AudioStream (platform/audio.hpp) and the host hooks each platform implements.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

#include "platform/audio.hpp"
#include "platform/thread.hpp"

namespace rt::platform {

class AudioStream {
public:
    AudioStreamConfig config;
    const char* backend = "timing";

    // Single-producer / single-consumer ring of capacity_frames * channels floats. write_pos and read_pos
    // count frames since open; the producer owns write_pos, the consumer read_pos.
    std::unique_ptr<float[]> ring;
    alignas(64) std::atomic<std::uint64_t> write_pos{0};
    alignas(64) std::atomic<std::uint64_t> read_pos{0};
    std::atomic<std::uint64_t> underrun_frames{0};
    // Bumped (and woken) after every drain; producers wait on it.
    alignas(64) std::uint32_t drained_seq = 0;
    std::mutex writer_lock;

    // Timing consumer (AudioSink::Timing, and AudioSink::Device on Linux).
    Thread timing_thread;
    std::uint32_t stop_word = 0;  // 1 = stop; futex word the timing thread sleeps on
    std::unique_ptr<float[]> scratch;

    // Host device state (macOS AudioUnit), owned by the host hooks.
    void* device = nullptr;
};

// Consumer side: copies up to `frames` queued frames into out (interleaved), fills the rest with silence,
// counts the silence as underrun and wakes producers. Lock-free; safe on a real-time audio thread.
void AudioStreamConsume(AudioStream* stream, float* out, std::uint32_t frames);

// Starts / stops the clock-driven consumer thread.
Status AudioStreamStartTiming(AudioStream* stream);
void AudioStreamStopTiming(AudioStream* stream);

// Host hooks (platform/<host>/audio_<host>.cpp): open/close the host device for AudioSink::Device.
Status AudioHostDeviceStart(AudioStream* stream);
void AudioHostDeviceStop(AudioStream* stream);

}  // namespace rt::platform
