// libSceAudioOut: SCE error codes, grain pacing on the host output clock, volume/format conversion.
#include "minitest.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

#include "platform/audio.hpp"
#include "platform/common/audio_internal.hpp"
#include "platform/time.hpp"
#include "prx/libSceAudioOut/PcmMix.hpp"

extern "C" int AudioOutInit_nid_postfix();
extern "C" int AudioOutOpen_nid_postfix(int, int, int, std::uint32_t, std::uint32_t, std::uint32_t);
extern "C" int AudioOutSetVolume_nid_postfix(int, std::uint32_t, int*);
extern "C" int AudioOutOutput_nid_postfix(int, const void*);
extern "C" int AudioOutClose_nid_postfix(int);
extern "C" rt::platform::AudioStream* AudioOutHostStream_nid_no_patch(int);

namespace {

constexpr int kInvalidPort = static_cast<int>(0x80260003);
constexpr int kInvalidPointer = static_cast<int>(0x80260004);
constexpr int kPortFull = static_cast<int>(0x80260005);
constexpr int kInvalidSize = static_cast<int>(0x80260006);
constexpr int kInvalidFormat = static_cast<int>(0x80260007);
constexpr int kInvalidFreq = static_cast<int>(0x80260008);
constexpr int kInvalidVolume = static_cast<int>(0x80260009);
constexpr int kInvalidPortType = static_cast<int>(0x8026000A);
constexpr int kNotInit = static_cast<int>(0x8026000F);

constexpr std::uint32_t kS16Stereo = 1;
constexpr std::uint32_t kF32Mono = 3;
constexpr std::uint32_t kF32_8ChStd = 7;

double Seconds() { return static_cast<double>(rt::platform::MonotonicNanos()) * 1e-9; }

double CpuSeconds() {
    timespec ts{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

// The last grain the port wrote, read back from its host ring (only the producer writes the ring).
std::vector<float> LastGrain(int handle, std::uint32_t frames) {
    rt::platform::AudioStream* s = AudioOutHostStream_nid_no_patch(handle);
    const std::uint64_t end = s->write_pos.load();
    std::vector<float> out(frames * 2);
    for (std::uint32_t i = 0; i < frames; ++i) {
        const auto slot = static_cast<std::size_t>((end - frames + i) % s->config.capacity_frames);
        out[2 * i] = s->ring[2 * slot];
        out[2 * i + 1] = s->ring[2 * slot + 1];
    }
    return out;
}

bool Near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

}  // namespace

TEST(audioout_open_before_init_is_not_init) {
    // Fresh process image: the library starts uninitialized.
    const int sig = minitest::ChildSignal([] {
        if (AudioOutOpen_nid_postfix(0, 0, 0, 256, 48000, kS16Stereo) != kNotInit) std::abort();
    });
    CHECK(sig == 0);
}

TEST(audioout_validation_codes) {
    CHECK(AudioOutInit_nid_postfix() == 0);
    CHECK(AudioOutOpen_nid_postfix(0, 5, 0, 256, 48000, kS16Stereo) == kInvalidPortType);
    CHECK(AudioOutOpen_nid_postfix(0, 0, 0, 0, 48000, kS16Stereo) == kInvalidSize);
    CHECK(AudioOutOpen_nid_postfix(0, 0, 0, 100, 48000, kS16Stereo) == kInvalidSize);
    CHECK(AudioOutOpen_nid_postfix(0, 0, 0, 2304, 48000, kS16Stereo) == kInvalidSize);
    CHECK(AudioOutOpen_nid_postfix(0, 0, 0, 256, 44100, kS16Stereo) == kInvalidFreq);
    CHECK(AudioOutOpen_nid_postfix(0, 0, 0, 256, 48000, 8) == kInvalidFormat);
    CHECK(AudioOutClose_nid_postfix(0) == kInvalidPort);
    CHECK(AudioOutClose_nid_postfix(33) == kInvalidPort);
    std::int16_t pcm[512]{};
    CHECK(AudioOutOutput_nid_postfix(7, pcm) == kInvalidPort);
    const int h = AudioOutOpen_nid_postfix(0, 0, 0, 256, 48000, kS16Stereo);
    CHECK(h >= 1 && h <= 32);
    CHECK(AudioOutSetVolume_nid_postfix(h, 3, nullptr) == kInvalidPointer);
    int bad[2] = {40000, 0};
    CHECK(AudioOutSetVolume_nid_postfix(h, 1, bad) == kInvalidVolume);
    int neg[2] = {0, -1};
    CHECK(AudioOutSetVolume_nid_postfix(h, 2, neg) == kInvalidVolume);
    CHECK(AudioOutSetVolume_nid_postfix(h, 1, neg) == 0);  // only selected channels are checked
    CHECK(AudioOutSetVolume_nid_postfix(h + 1, 1, neg) == kInvalidPort);
    CHECK(AudioOutClose_nid_postfix(h) == 0);
    CHECK(AudioOutClose_nid_postfix(h) == kInvalidPort);
    CHECK(AudioOutOutput_nid_postfix(h, pcm) == kInvalidPort);
}

TEST(audioout_output_blocks_at_the_grain_rate) {
    CHECK(AudioOutInit_nid_postfix() == 0);
    const int h = AudioOutOpen_nid_postfix(0, 0, 0, 256, 48000, kS16Stereo);
    CHECK(h > 0);
    std::vector<std::int16_t> pcm(512, 1000);
    constexpr int kGrains = 60;  // 15360 frames = 320 ms at 48 kHz
    const double cpu0 = CpuSeconds();
    const double t0 = Seconds();
    for (int i = 0; i < kGrains; ++i) CHECK(AudioOutOutput_nid_postfix(h, pcm.data()) == 256);
    const double queued_phase = Seconds() - t0;
    CHECK(AudioOutOutput_nid_postfix(h, nullptr) == 256);  // drains the queue
    const double wall = Seconds() - t0;
    const double cpu = CpuSeconds() - cpu0;
    // The host queue holds 8 grains (40 ms); the other 52 grains can only be accepted as the clock plays.
    CHECK(queued_phase >= 52 * 256 / 48000.0 - 0.005);
    CHECK(wall >= 0.315);
    CHECK(wall < 2.5);
    CHECK(cpu < 0.25 * wall + 0.02);  // the audio thread sleeps, it does not spin
    const auto stats = rt::platform::AudioStreamGetStats(AudioOutHostStream_nid_no_patch(h));
    CHECK(stats.written_frames == 15360 && stats.played_frames == 15360);
    CHECK(AudioOutClose_nid_postfix(h) == 0);
}

TEST(audioout_volume_and_format_conversion) {
    CHECK(AudioOutInit_nid_postfix() == 0);
    // S16 stereo at half volume on the right channel.
    const int h = AudioOutOpen_nid_postfix(0, 0, 0, 256, 48000, kS16Stereo);
    std::vector<std::int16_t> pcm(512);
    for (int i = 0; i < 256; ++i) {
        pcm[2 * i] = 16384;
        pcm[2 * i + 1] = -16384;
    }
    int vol[2] = {32768, 16384};
    CHECK(AudioOutSetVolume_nid_postfix(h, 2, vol) == 0);
    CHECK(AudioOutOutput_nid_postfix(h, pcm.data()) == 256);
    auto grain = LastGrain(h, 256);
    CHECK(Near(grain[0], 0.5f) && Near(grain[1], -0.25f) && Near(grain[510], 0.5f) && Near(grain[511], -0.25f));
    CHECK(AudioOutClose_nid_postfix(h) == 0);

    // F32 mono goes to both sides; samples past full scale are clamped.
    const int m = AudioOutOpen_nid_postfix(0, 1, 0, 512, 48000, kF32Mono);
    std::vector<float> mono(512, 1.5f);
    mono[1] = -0.125f;
    CHECK(AudioOutOutput_nid_postfix(m, mono.data()) == 512);
    grain = LastGrain(m, 512);
    CHECK(Near(grain[0], 1.0f) && Near(grain[1], 1.0f) && Near(grain[2], -0.125f) && Near(grain[3], -0.125f));
    CHECK(AudioOutClose_nid_postfix(m) == 0);

    // F32 8ch STD: source channels 4/5 are the back pair (canonical 6/7), 6/7 the side pair; both fold at -3 dB.
    const int s = AudioOutOpen_nid_postfix(0, 0, 0, 256, 48000, kF32_8ChStd);
    std::vector<float> eight(256 * 8, 0.0f);
    for (int i = 0; i < 256; ++i) {
        eight[8 * i + 2] = 0.2f;  // centre
        eight[8 * i + 3] = 0.9f;  // LFE: not folded into stereo
        eight[8 * i + 6] = 0.4f;  // STD side left
    }
    int mute_side[8] = {32768, 32768, 32768, 32768, 32768, 32768, 0, 32768};  // the array is in source (STD) order
    CHECK(AudioOutOutput_nid_postfix(s, eight.data()) == 256);
    grain = LastGrain(s, 256);
    CHECK(Near(grain[0], 0.2f * 0.70710678f + 0.4f * 0.70710678f) && Near(grain[1], 0.2f * 0.70710678f));
    // Volume slot 4 addresses canonical side-left (source 6) in the STD layout: muting it removes it.
    CHECK(AudioOutSetVolume_nid_postfix(s, 1u << 4, mute_side) == 0);
    CHECK(AudioOutOutput_nid_postfix(s, eight.data()) == 256);
    grain = LastGrain(s, 256);
    CHECK(Near(grain[0], 0.2f * 0.70710678f) && Near(grain[1], 0.2f * 0.70710678f));
    CHECK(AudioOutClose_nid_postfix(s) == 0);
}

TEST(audioout_vibration_port_is_paced_silently) {
    CHECK(AudioOutInit_nid_postfix() == 0);
    const int h = AudioOutOpen_nid_postfix(0, 10, 0, 256, 48000, kS16Stereo);
    CHECK(h > 0);
    CHECK(std::string(rt::platform::AudioStreamBackendName(AudioOutHostStream_nid_no_patch(h))) == "timing");
    std::vector<std::int16_t> pcm(512, 0);
    const double t0 = Seconds();
    for (int i = 0; i < 20; ++i) CHECK(AudioOutOutput_nid_postfix(h, pcm.data()) == 256);
    CHECK(AudioOutOutput_nid_postfix(h, nullptr) == 256);
    CHECK(Seconds() - t0 >= 20 * 256 / 48000.0 - 0.003);
    CHECK(AudioOutClose_nid_postfix(h) == 0);
}

TEST(audioout_close_while_output_blocks_and_port_full) {
    CHECK(AudioOutInit_nid_postfix() == 0);
    const int h = AudioOutOpen_nid_postfix(0, 0, 0, 1024, 48000, kS16Stereo);
    std::atomic<int> last{0};
    std::thread producer([&] {
        std::vector<std::int16_t> pcm(2048, 0);
        int r = 0;
        while ((r = AudioOutOutput_nid_postfix(h, pcm.data())) == 1024) {
        }
        last = r;
    });
    rt::platform::SleepNanos(60'000'000);
    CHECK(AudioOutClose_nid_postfix(h) == 0);
    producer.join();
    CHECK(last.load() == kInvalidPort);

    std::vector<int> handles;
    for (int i = 0; i < 32; ++i) {
        const int p = AudioOutOpen_nid_postfix(0, 0, 0, 256, 48000, kS16Stereo);
        CHECK(p > 0);
        handles.push_back(p);
    }
    CHECK(AudioOutOpen_nid_postfix(0, 0, 0, 256, 48000, kS16Stereo) == kPortFull);
    for (int p : handles) CHECK(AudioOutClose_nid_postfix(p) == 0);
}

TEST(audioout_pcm_mix_folds) {
    using namespace rt::audio;
    CHECK(StereoFoldFor(3) == nullptr && StereoFoldFor(6) != nullptr && StereoFoldFor(12) != nullptr);
    float out[2] = {0.25f, 0.0f};
    const std::int16_t s16[2] = {-32768, 32767};
    MixToStereo(s16, true, *StereoFoldFor(2), nullptr, nullptr, 1, out);
    CHECK(Near(out[0], -0.75f) && Near(out[1], 32767.0f / 32768.0f));  // adds onto the buffer
    float twelve[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1.0f, 1.0f};
    float o12[2] = {};
    const float gains[12] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0.5f, 1};
    MixToStereo(twelve, false, *StereoFoldFor(12), nullptr, gains, 1, o12);
    CHECK(Near(o12[0], 0.25f) && Near(o12[1], 0.5f));  // rear-top pair at -6 dB, with gain
    float c[4] = {NAN, 2.0f, -3.0f, 0.5f};
    ClampStereo(c, 4);
    CHECK(c[0] == 0.0f && c[1] == 1.0f && c[2] == -1.0f && c[3] == 0.5f);
}
