// platform/audio.hpp: bounded queue, real-time pacing by the consumer clock, no busy waiting.
#include "minitest.hpp"

#include <cstdint>
#include <ctime>
#include <cstring>
#include <vector>

#include "platform/audio.hpp"
#include "platform/common/audio_internal.hpp"
#include "platform/time.hpp"

using namespace rt::platform;

namespace {

double ProcessCpuSeconds() {
    timespec ts{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

double NowSeconds() { return static_cast<double>(MonotonicNanos()) * 1e-9; }

}  // namespace

TEST(platform_audio_rejects_bad_config) {
    AudioStream* stream = reinterpret_cast<AudioStream*>(1);
    AudioStreamConfig config;
    config.capacity_frames = 0;
    CHECK(AudioStreamOpen(config, &stream).err == Err::Invalid);
    CHECK(stream == nullptr);
    config.capacity_frames = 512;
    config.channels = 0;
    CHECK(AudioStreamOpen(config, &stream).err == Err::Invalid);
    config.channels = 9;
    CHECK(AudioStreamOpen(config, &stream).err == Err::Invalid);
    config.channels = 2;
    config.sample_rate = 0;
    CHECK(AudioStreamOpen(config, &stream).err == Err::Invalid);
    config.sample_rate = 48000;
    config.period_frames = 0;
    CHECK(AudioStreamOpen(config, &stream).err == Err::Invalid);
    CHECK(AudioStreamOpen(config, nullptr).err == Err::Invalid);
}

TEST(platform_audio_ring_wraps_and_fills_silence) {
    // A clock period of 10 s: the timing thread never drains during the test, so Consume is ours.
    AudioStreamConfig config;
    config.sample_rate = 8000;
    config.channels = 2;
    config.capacity_frames = 5;
    config.period_frames = 80000;
    config.sink = AudioSink::Timing;
    AudioStream* stream = nullptr;
    CHECK(AudioStreamOpen(config, &stream).ok());
    CHECK(std::strcmp(AudioStreamBackendName(stream), "timing") == 0);
    const float a[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK(AudioStreamWrite(stream, a, 4).ok());
    CHECK(AudioStreamQueuedFrames(stream) == 4);
    CHECK(AudioStreamWrite(stream, a, 6).err == Err::Invalid);  // more than the capacity
    float out[6] = {};
    AudioStreamConsume(stream, out, 3);
    CHECK(out[0] == 1 && out[5] == 6);
    const float b[8] = {9, 10, 11, 12, 13, 14, 15, 16};
    CHECK(AudioStreamWrite(stream, b, 4).ok());  // wraps around the end of the ring
    CHECK(AudioStreamQueuedFrames(stream) == 5);
    // Full: a write must time out instead of overwriting unplayed frames.
    CHECK(AudioStreamWrite(stream, b, 1, MonotonicNanos() + 5'000'000).err == Err::Timeout);
    float rest[12] = {};
    AudioStreamConsume(stream, rest, 6);
    const float expect[12] = {7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 0, 0};
    CHECK(std::memcmp(rest, expect, sizeof(expect)) == 0);
    const AudioStreamStats stats = AudioStreamGetStats(stream);
    CHECK(stats.written_frames == 8 && stats.played_frames == 8 && stats.underrun_frames == 1);
    AudioStreamClose(stream);
}

TEST(platform_audio_write_paces_at_the_sample_rate_without_spinning) {
    for (AudioSink sink : {AudioSink::Timing, AudioSink::Device}) {
        AudioStreamConfig config;
        config.sample_rate = 48000;
        config.channels = 2;
        config.capacity_frames = 512;
        config.period_frames = 256;
        config.sink = sink;
        AudioStream* stream = nullptr;
        CHECK(AudioStreamOpen(config, &stream).ok());
        if (sink == AudioSink::Device) CHECK(std::strcmp(AudioStreamBackendName(stream), "null-timing") == 0);
        std::vector<float> grain(256 * 2, 0.25f);
        constexpr int kGrains = 48;  // 12288 frames = 256 ms of audio
        const double cpu0 = ProcessCpuSeconds();
        const double t0 = NowSeconds();
        for (int i = 0; i < kGrains; ++i) CHECK(AudioStreamWrite(stream, grain.data(), 256).ok());
        CHECK(AudioStreamWaitQueuedAtMost(stream, 0).ok());
        const double wall = NowSeconds() - t0;
        const double cpu = ProcessCpuSeconds() - cpu0;
        // All 12288 frames were played by a 48 kHz clock: >= 256 ms minus scheduling slack; the upper bound
        // only guards against a stall (the sandbox is shared by parallel builds).
        CHECK(wall >= 0.245);
        CHECK(wall < 2.0);
        // Producer and clock threads together sleep through the wait: far below one core of CPU.
        CHECK(cpu < 0.25 * wall + 0.02);
        const AudioStreamStats stats = AudioStreamGetStats(stream);
        CHECK(stats.written_frames == 12288 && stats.played_frames == 12288);
        AudioStreamClose(stream);
    }
}

TEST(platform_audio_wait_times_out) {
    AudioStreamConfig config;
    config.sample_rate = 1000;
    config.capacity_frames = 100;
    config.period_frames = 1000;  // drains once per second
    config.sink = AudioSink::Timing;
    AudioStream* stream = nullptr;
    CHECK(AudioStreamOpen(config, &stream).ok());
    std::vector<float> data(100 * 2, 0.0f);
    CHECK(AudioStreamWrite(stream, data.data(), 100).ok());
    const double t0 = NowSeconds();
    CHECK(AudioStreamWaitQueuedAtMost(stream, 0, MonotonicNanos() + 20'000'000).err == Err::Timeout);
    CHECK(AudioStreamWrite(stream, data.data(), 1, MonotonicNanos() + 20'000'000).err == Err::Timeout);
    CHECK(NowSeconds() - t0 >= 0.039);
    AudioStreamClose(stream);  // stops the clock thread at once, mid-period
}
