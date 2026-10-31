// Host audio output streams for libSceAudioOut / libSceAudioOut2 (item AF-AUDIO).
//
// A stream carries interleaved 32-bit float PCM at a fixed rate and channel count. One producer (an
// AudioOut port or an AudioOut2 context) writes into a bounded queue of `capacity_frames`; a consumer
// drains it at the stream's sample rate in real time:
//   * AudioSink::Device — the host sound device. macOS: the default output AudioUnit (AUHAL), whose render
//     callback pulls from the queue and converts rate/format to the device itself. Linux (test host): a
//     null sink with real timing (below), so pacing behaves exactly as on the Mac, without sound.
//   * AudioSink::Timing — never makes sound on any host; a clock thread drains `period_frames` every
//     period_frames / sample_rate seconds (absolute deadlines, no drift). Used for ports whose audio has no
//     host destination (controller vibration) and as the Linux device.
// When the queue is empty the consumer plays silence and counts the frames as underrun.
//
// Blocking: Write and WaitQueuedAtMost sleep on a wait-on-address word that the consumer bumps after every
// drain (FutexWait32 / __ulock_wait), never spinning. The consumer side is lock-free (single-producer /
// single-consumer ring), so the CoreAudio render thread never blocks on the producer.
//
// Threading: Write / WaitQueuedAtMost / Queued / Stats may be called from any thread; writers are
// serialized internally. AudioStreamClose must not race with other calls on the same stream (callers keep
// their own lifetime lock); it stops the consumer before freeing.
#pragma once

#include <cstdint>

#include "platform/status.hpp"
#include "platform/sync.hpp"

namespace rt::platform {

enum class AudioSink : std::uint8_t {
    Device,  // host sound device (null sink with real timing on Linux)
    Timing,  // silent, clock-drained on every host
};

struct AudioStreamConfig {
    std::uint32_t sample_rate = 48000;
    std::uint32_t channels = 2;          // 1..8
    std::uint32_t capacity_frames = 0;   // frames the producer may queue ahead of playback (> 0)
    std::uint32_t period_frames = 256;   // drain granularity of the timing consumer (> 0)
    AudioSink sink = AudioSink::Device;
};

struct AudioStreamStats {
    std::uint64_t written_frames = 0;   // frames accepted by Write
    std::uint64_t played_frames = 0;    // queued frames the consumer has taken
    std::uint64_t underrun_frames = 0;  // silent frames the consumer produced because the queue was empty
};

class AudioStream;

// Err::Invalid for a bad config. On macOS a Device stream whose AudioUnit cannot be created returns
// Err::Os (os_code = OSStatus, or -1 when AudioToolbox could not be loaded); the caller decides whether a
// Timing stream may stand in.
Status AudioStreamOpen(const AudioStreamConfig& config, AudioStream** out);
void AudioStreamClose(AudioStream* stream);

// Blocks until `frames` frames fit into the queue, then copies them (frames * channels floats).
// Err::Invalid if frames > capacity_frames or data is null with frames > 0; Err::Timeout if the absolute
// MonotonicNanos deadline passes first (nothing is written).
Status AudioStreamWrite(AudioStream* stream, const float* interleaved, std::uint32_t frames,
                        std::uint64_t deadline_ns = kNoDeadline);

// Frames written and not yet taken by the consumer.
std::uint32_t AudioStreamQueuedFrames(AudioStream* stream);

// Blocks until AudioStreamQueuedFrames() <= frames. Err::Timeout on the deadline.
Status AudioStreamWaitQueuedAtMost(AudioStream* stream, std::uint32_t frames,
                                   std::uint64_t deadline_ns = kNoDeadline);

AudioStreamStats AudioStreamGetStats(AudioStream* stream);
const AudioStreamConfig& AudioStreamGetConfig(AudioStream* stream);

// "coreaudio-auhal", "null-timing" (Linux device), or "timing".
const char* AudioStreamBackendName(AudioStream* stream);

}  // namespace rt::platform
