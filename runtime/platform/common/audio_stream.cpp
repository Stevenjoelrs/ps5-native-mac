// Host-independent part of platform/audio.hpp: the SPSC ring, blocking producer waits, and the
// clock-driven timing consumer.
#include <algorithm>
#include <cstring>
#include <new>

#include "audio_internal.hpp"
#include "platform/time.hpp"

namespace rt::platform {

namespace {

constexpr std::uint32_t kMaxChannels = 8;
constexpr std::uint32_t kMaxRate = 384000;
// The timing consumer catches up at most this long after being descheduled, then re-anchors its clock
// (a stalled host must not make it swallow seconds of queued audio at once).
constexpr std::uint64_t kMaxCatchUpNs = 250'000'000ull;

std::uint64_t FramesToNanos(std::uint64_t frames, std::uint32_t rate) {
    return frames * 1'000'000'000ull / rate;
}

void TimingMain(void* arg) {
    auto* stream = static_cast<AudioStream*>(arg);
    const std::uint32_t period = stream->config.period_frames;
    const std::uint32_t rate = stream->config.sample_rate;
    std::uint64_t anchor = MonotonicNanos();
    std::uint64_t periods = 0;
    for (;;) {
        const std::uint64_t deadline = anchor + FramesToNanos((periods + 1) * period, rate);
        // Sleep until the next period ends; Close sets stop_word and wakes us at once.
        while (__atomic_load_n(&stream->stop_word, __ATOMIC_ACQUIRE) == 0 && MonotonicNanos() < deadline) {
            FutexWait32(&stream->stop_word, 0, deadline);
        }
        if (__atomic_load_n(&stream->stop_word, __ATOMIC_ACQUIRE) != 0) return;
        const std::uint64_t now = MonotonicNanos();
        if (now - deadline > kMaxCatchUpNs) {
            AudioStreamConsume(stream, stream->scratch.get(), period);
            anchor = now;
            periods = 0;
            continue;
        }
        // Play every period whose end has passed (normally exactly one).
        while (anchor + FramesToNanos((periods + 1) * period, rate) <= now) {
            AudioStreamConsume(stream, stream->scratch.get(), period);
            ++periods;
        }
    }
}

}  // namespace

void AudioStreamConsume(AudioStream* stream, float* out, std::uint32_t frames) {
    const std::uint32_t channels = stream->config.channels;
    const std::uint32_t capacity = stream->config.capacity_frames;
    const std::uint64_t read = stream->read_pos.load(std::memory_order_relaxed);
    const std::uint64_t write = stream->write_pos.load(std::memory_order_acquire);
    const auto available = static_cast<std::uint32_t>(std::min<std::uint64_t>(write - read, frames));
    std::uint32_t done = 0;
    while (done < available) {
        const auto offset = static_cast<std::uint32_t>((read + done) % capacity);
        const std::uint32_t chunk = std::min(available - done, capacity - offset);
        std::memcpy(out + static_cast<std::size_t>(done) * channels,
                    stream->ring.get() + static_cast<std::size_t>(offset) * channels,
                    static_cast<std::size_t>(chunk) * channels * sizeof(float));
        done += chunk;
    }
    if (available < frames) {
        std::memset(out + static_cast<std::size_t>(available) * channels, 0,
                    static_cast<std::size_t>(frames - available) * channels * sizeof(float));
        stream->underrun_frames.fetch_add(frames - available, std::memory_order_relaxed);
    }
    stream->read_pos.store(read + available, std::memory_order_release);
    __atomic_fetch_add(&stream->drained_seq, 1u, __ATOMIC_RELEASE);
    FutexWake32(&stream->drained_seq, kWakeAll);
}

Status AudioStreamStartTiming(AudioStream* stream) {
    stream->scratch.reset(new (std::nothrow) float[static_cast<std::size_t>(stream->config.period_frames) *
                                                   stream->config.channels]);
    if (!stream->scratch) return Status::Fail(Err::NoMemory);
    ThreadOptions options;
    options.name = "rt-audio-clock";
    options.qos = ThreadQos::UserInitiated;
    return Thread::Create(options, TimingMain, stream, &stream->timing_thread);
}

void AudioStreamStopTiming(AudioStream* stream) {
    if (!stream->timing_thread.joinable()) return;
    __atomic_store_n(&stream->stop_word, 1u, __ATOMIC_RELEASE);
    FutexWake32(&stream->stop_word, kWakeAll);
    (void)stream->timing_thread.Join();
}

Status AudioStreamOpen(const AudioStreamConfig& config, AudioStream** out) {
    if (out == nullptr) return Status::Fail(Err::Invalid);
    *out = nullptr;
    if (config.sample_rate == 0 || config.sample_rate > kMaxRate || config.channels == 0 ||
        config.channels > kMaxChannels || config.capacity_frames == 0 || config.period_frames == 0 ||
        config.capacity_frames > (1u << 24)) {
        return Status::Fail(Err::Invalid);
    }
    auto stream = std::make_unique<AudioStream>();
    stream->config = config;
    stream->ring.reset(new (std::nothrow) float[static_cast<std::size_t>(config.capacity_frames) * config.channels]);
    if (!stream->ring) return Status::Fail(Err::NoMemory);
    Status status;
    if (config.sink == AudioSink::Timing) {
        stream->backend = "timing";
        status = AudioStreamStartTiming(stream.get());
    } else {
        status = AudioHostDeviceStart(stream.get());
    }
    if (!status) return status;
    *out = stream.release();
    return Status::Ok();
}

void AudioStreamClose(AudioStream* stream) {
    if (stream == nullptr) return;
    if (stream->config.sink == AudioSink::Device) AudioHostDeviceStop(stream);
    AudioStreamStopTiming(stream);
    delete stream;
}

Status AudioStreamWrite(AudioStream* stream, const float* interleaved, std::uint32_t frames, std::uint64_t deadline_ns) {
    if (stream == nullptr || (interleaved == nullptr && frames != 0) || frames > stream->config.capacity_frames) {
        return Status::Fail(Err::Invalid);
    }
    if (frames == 0) return Status::Ok();
    std::lock_guard lock(stream->writer_lock);
    const std::uint32_t channels = stream->config.channels;
    const std::uint32_t capacity = stream->config.capacity_frames;
    const std::uint64_t write = stream->write_pos.load(std::memory_order_relaxed);
    for (;;) {
        const std::uint32_t seq = __atomic_load_n(&stream->drained_seq, __ATOMIC_ACQUIRE);
        const std::uint64_t read = stream->read_pos.load(std::memory_order_acquire);
        if (capacity - (write - read) >= frames) break;
        if (FutexWait32(&stream->drained_seq, seq, deadline_ns) == WaitResult::TimedOut) {
            return Status::Fail(Err::Timeout);
        }
    }
    std::uint32_t done = 0;
    while (done < frames) {
        const auto offset = static_cast<std::uint32_t>((write + done) % capacity);
        const std::uint32_t chunk = std::min(frames - done, capacity - offset);
        std::memcpy(stream->ring.get() + static_cast<std::size_t>(offset) * channels,
                    interleaved + static_cast<std::size_t>(done) * channels,
                    static_cast<std::size_t>(chunk) * channels * sizeof(float));
        done += chunk;
    }
    stream->write_pos.store(write + frames, std::memory_order_release);
    return Status::Ok();
}

std::uint32_t AudioStreamQueuedFrames(AudioStream* stream) {
    const std::uint64_t read = stream->read_pos.load(std::memory_order_acquire);
    const std::uint64_t write = stream->write_pos.load(std::memory_order_acquire);
    return static_cast<std::uint32_t>(write - read);
}

Status AudioStreamWaitQueuedAtMost(AudioStream* stream, std::uint32_t frames, std::uint64_t deadline_ns) {
    if (stream == nullptr) return Status::Fail(Err::Invalid);
    for (;;) {
        const std::uint32_t seq = __atomic_load_n(&stream->drained_seq, __ATOMIC_ACQUIRE);
        if (AudioStreamQueuedFrames(stream) <= frames) return Status::Ok();
        if (FutexWait32(&stream->drained_seq, seq, deadline_ns) == WaitResult::TimedOut) {
            return AudioStreamQueuedFrames(stream) <= frames ? Status::Ok() : Status::Fail(Err::Timeout);
        }
    }
}

AudioStreamStats AudioStreamGetStats(AudioStream* stream) {
    AudioStreamStats stats;
    stats.written_frames = stream->write_pos.load(std::memory_order_acquire);
    stats.played_frames = stream->read_pos.load(std::memory_order_acquire);
    stats.underrun_frames = stream->underrun_frames.load(std::memory_order_relaxed);
    return stats;
}

const AudioStreamConfig& AudioStreamGetConfig(AudioStream* stream) { return stream->config; }

const char* AudioStreamBackendName(AudioStream* stream) { return stream->backend; }

}  // namespace rt::platform
