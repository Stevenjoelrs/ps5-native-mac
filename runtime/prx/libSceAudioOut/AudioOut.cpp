// libSceAudioOut: ports that play guest PCM on the host output (rt::platform::AudioStream).
//
// Semantics follow AnyPS5 core/libs/prx/libSceAudioOut/src/AudioOut.cpp and Kyty src/libs/audio.cpp:
//   * Open validates the port type, grain (len), rate and format, and returns a 1-based handle (32 ports).
//   * Output converts one grain (len frames of the port's format) to stereo float with the port's volume
//     and blocks until the host queue has room for it. The queue holds ~40 ms (AnyPS5 TARGET_LATENCY_US,
//     at least 2 grains), so in steady state Output returns once per grain period: the title's audio
//     thread is paced by the output clock exactly like the PS5 hardware queue. Output(handle, nullptr)
//     waits until everything queued has played. Returns the grain size, as AnyPS5 does.
//   * SetVolume takes per-channel volumes (0..SCE_AUDIO_VOLUME_0DB = 32768) selected by a channel bitmask;
//     the STD 8-channel layout remaps channels 4..7 as AnyPS5 does.
//   * Vibration ports have no host destination (no DualSense haptics on the Mac): they are paced by a
//     silent clock stream so the title's haptics thread still runs at the right rate.
// Error codes are Kyty's src/libs/errno.h AUDIO_OUT_ERROR_* (0x8026000x), the values AnyPS5 returns.
#include "prx/libc/include/General.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <array>
#include <iterator>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <vector>

#include "platform/audio.hpp"
#include "prx/libSceAudioOut/PcmMix.hpp"
#include "prx/libScePad/Pad.hpp"

namespace {

constexpr int SCE_AUDIO_OUT_ERROR_INVALID_PORT = static_cast<int>(0x80260003);
constexpr int SCE_AUDIO_OUT_ERROR_INVALID_POINTER = static_cast<int>(0x80260004);
constexpr int SCE_AUDIO_OUT_ERROR_PORT_FULL = static_cast<int>(0x80260005);
constexpr int SCE_AUDIO_OUT_ERROR_INVALID_SIZE = static_cast<int>(0x80260006);
constexpr int SCE_AUDIO_OUT_ERROR_INVALID_FORMAT = static_cast<int>(0x80260007);
constexpr int SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ = static_cast<int>(0x80260008);
constexpr int SCE_AUDIO_OUT_ERROR_INVALID_VOLUME = static_cast<int>(0x80260009);
constexpr int SCE_AUDIO_OUT_ERROR_INVALID_PORT_TYPE = static_cast<int>(0x8026000A);
constexpr int SCE_AUDIO_OUT_ERROR_NOT_INIT = static_cast<int>(0x8026000F);
constexpr int SCE_AUDIO_OUT_ERROR_SYSTEM_RESOURCE = static_cast<int>(0x80260011);

constexpr int PORT_TYPE_MAIN = 0;
constexpr int PORT_TYPE_PADSPK = 4;
constexpr int PORT_TYPE_VIBRATION = 10;
constexpr int PORT_TYPE_AUDIO3D = 126;
constexpr int PORT_TYPE_AUX = 127;

constexpr int kPortsMax = 32;
constexpr int kVolume0Db = 32768;
constexpr int kPadSpeakerMixLevel = 11626;  // AnyPS5 DEFAULT_PADSPK_MIX_LEVEL
constexpr std::uint32_t kFormatMask = 0xFFu;
constexpr std::uint32_t kSampleRate = 48000;
// Grain sizes the PS4/PS5 AudioOut accepts: 256..2048 samples in steps of 256.
constexpr std::uint32_t kGrainStep = 256;
constexpr std::uint32_t kGrainMax = 2048;
constexpr std::uint32_t kTargetLatencyFrames = kSampleRate * 40 / 1000;  // 40 ms

struct FormatInfo {
    std::uint32_t channels;
    bool int16;
    bool std_layout;
};

constexpr FormatInfo kFormats[] = {
    {1, true, false},  {2, true, false},  {8, true, false},  {1, false, false},
    {2, false, false}, {8, false, false}, {8, true, true},   {8, false, true},
};

struct Port {
    // Serializes Output and Close on this port; Output may block in it for up to a grain period.
    std::mutex output_lock;
    bool open = true;  // guarded by output_lock
    int type = 0;
    std::uint32_t len = 0;
    FormatInfo format{};
    const rt::audio::StereoFold* fold = nullptr;
    rt::platform::AudioStream* stream = nullptr;
    std::vector<float> mix;  // len stereo frames, used under output_lock
    float vib_l = 0, vib_r = 0;  // smoothed haptic levels (type 10 only), used under output_lock
    std::uint32_t vib_calls = 0;
    // Volume state, guarded by state_lock (SetVolume may run while Output blocks).
    std::mutex state_lock;
    int volume[8] = {kVolume0Db, kVolume0Db, kVolume0Db, kVolume0Db, kVolume0Db, kVolume0Db, kVolume0Db, kVolume0Db};
    int mix_level = kVolume0Db;
};

std::mutex g_mutex;
bool g_initialized = false;
std::array<std::shared_ptr<Port>, kPortsMax> g_ports;

bool PortTypeValid(int type) {
    return (type >= PORT_TYPE_MAIN && type <= PORT_TYPE_PADSPK) || type == PORT_TYPE_VIBRATION ||
           type == PORT_TYPE_AUDIO3D || type == PORT_TYPE_AUX;
}

std::shared_ptr<Port> Find(int handle) {
    std::lock_guard lock(g_mutex);
    if (handle < 1 || handle > kPortsMax) return nullptr;
    return g_ports[static_cast<std::size_t>(handle - 1)];
}

rt::platform::AudioStream* OpenStream(int type, std::uint32_t len) {
    rt::platform::AudioStreamConfig config;
    config.sample_rate = kSampleRate;
    config.channels = 2;
    config.period_frames = len;
    const std::uint32_t grains = std::max<std::uint32_t>(2, (kTargetLatencyFrames + len - 1) / len);
    config.capacity_frames = len * grains;
    config.sink = type == PORT_TYPE_VIBRATION ? rt::platform::AudioSink::Timing : rt::platform::AudioSink::Device;
    rt::platform::AudioStream* stream = nullptr;
    rt::platform::Status status = rt::platform::AudioStreamOpen(config, &stream);
    if (!status && config.sink == rt::platform::AudioSink::Device) {
        // No usable host output device (headless Mac, device busy): keep the title's timing, without sound.
        std::fprintf(stderr, "[libSceAudioOut] host audio device unavailable (%s, os %d): port type %d plays silently on the output clock\n",
                     rt::platform::ErrName(status.err), status.os_code, type);
        config.sink = rt::platform::AudioSink::Timing;
        status = rt::platform::AudioStreamOpen(config, &stream);
    }
    return status ? stream : nullptr;
}

}  // namespace

extern "C" {

int APS5_VABI AudioOutInit_nid_postfix() {
    std::lock_guard lock(g_mutex);
    g_initialized = true;
    return 0;
}

int APS5_VABI AudioOutOpen_nid_postfix(int user_id, int type, int index, std::uint32_t len, std::uint32_t freq, std::uint32_t param) {
    (void)user_id;
    {
        std::lock_guard lock(g_mutex);
        if (!g_initialized) return SCE_AUDIO_OUT_ERROR_NOT_INIT;
    }
    if (!PortTypeValid(type)) return SCE_AUDIO_OUT_ERROR_INVALID_PORT_TYPE;
    if (len == 0 || len > kGrainMax || len % kGrainStep != 0) return SCE_AUDIO_OUT_ERROR_INVALID_SIZE;
    if (freq != kSampleRate) return SCE_AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ;
    const std::uint32_t format_id = param & kFormatMask;
    if (format_id >= std::size(kFormats)) return SCE_AUDIO_OUT_ERROR_INVALID_FORMAT;
    // Device index selects one of several controllers / personal outputs; only the first is modelled
    // (AnyPS5 and Kyty refuse the same way).
    if (index != 0) NotImplemented_nid_no_patch("sceAudioOutOpen: device index != 0");

    auto port = std::make_shared<Port>();
    port->type = type;
    port->len = len;
    port->format = kFormats[format_id];
    port->fold = rt::audio::StereoFoldFor(port->format.channels);
    port->mix.assign(static_cast<std::size_t>(len) * 2, 0.0f);
    if (type == PORT_TYPE_PADSPK) port->mix_level = kPadSpeakerMixLevel;

    // The host stream (an AudioUnit on the Mac) is opened outside the table lock.
    port->stream = OpenStream(type, len);
    if (port->stream == nullptr) return SCE_AUDIO_OUT_ERROR_SYSTEM_RESOURCE;
    {
        std::lock_guard lock(g_mutex);
        for (int i = 0; i < kPortsMax; ++i) {
            if (g_ports[static_cast<std::size_t>(i)]) continue;
            g_ports[static_cast<std::size_t>(i)] = std::move(port);
            return i + 1;
        }
    }
    rt::platform::AudioStreamClose(port->stream);
    return SCE_AUDIO_OUT_ERROR_PORT_FULL;
}

int APS5_VABI AudioOutSetVolume_nid_postfix(int handle, std::uint32_t flag, int* volume) {
    if (volume == nullptr) return SCE_AUDIO_OUT_ERROR_INVALID_POINTER;
    auto port = Find(handle);
    if (!port) return SCE_AUDIO_OUT_ERROR_INVALID_PORT;
    const auto channels = port->format.channels;
    for (std::uint32_t c = 0; c < channels; ++c) {
        if ((flag >> c) & 1u) {
            const int v = volume[port->format.std_layout ? rt::audio::kStd8ChOrder[c] : c];
            if (v < 0 || v > kVolume0Db) return SCE_AUDIO_OUT_ERROR_INVALID_VOLUME;
        }
    }
    std::lock_guard lock(port->state_lock);
    for (std::uint32_t c = 0; c < channels; ++c) {
        if (((flag >> c) & 1u) == 0) continue;
        // AnyPS5 sceAudioOutSetVolume: for the STD layout, volume slots 4..7 address canonical 6,7,4,5.
        const std::uint32_t source = port->format.std_layout ? rt::audio::kStd8ChOrder[c] : c;
        port->volume[c] = volume[source];
    }
    return 0;
}

int APS5_VABI AudioOutOutput_nid_postfix(int handle, const void* samples) {
    auto port = Find(handle);
    if (!port) return SCE_AUDIO_OUT_ERROR_INVALID_PORT;
    std::lock_guard output(port->output_lock);
    if (!port->open) return SCE_AUDIO_OUT_ERROR_INVALID_PORT;
    if (samples == nullptr) {
        (void)rt::platform::AudioStreamWaitQueuedAtMost(port->stream, 0);
        return static_cast<int>(port->len);
    }
    float gains[8];
    {
        std::lock_guard lock(port->state_lock);
        for (std::uint32_t c = 0; c < port->format.channels; ++c) {
            gains[c] = static_cast<float>(port->volume[c]) / kVolume0Db * (static_cast<float>(port->mix_level) / kVolume0Db);
        }
    }
    std::fill(port->mix.begin(), port->mix.end(), 0.0f);
    rt::audio::MixToStereo(samples, port->format.int16, *port->fold,
                           port->format.std_layout ? rt::audio::kStd8ChOrder : nullptr, gains, port->len, port->mix.data());
    rt::audio::ClampStereo(port->mix.data(), port->len * 2);
    if (port->type == PORT_TYPE_VIBRATION) {
        // GX-HAPTIC-RUMBLE: on a PS5 the DualSense haptics are an audio stream (port type 10, stereo). Titles that drive them
        // through audio (Unity PS5 'Gamepad DSP Feeder' + FMOD ControllerVibration banks) never call scePadSetVibration.
        // Peak level per channel (fast attack, ~60 ms release) -> the two motors: left = large, right = small.
        // APS5_HAPTIC_GAIN (default 2.0) scales it, APS5_HAPTIC_RUMBLE=0 disables.
        static const bool on = [] { const char* e = std::getenv("APS5_HAPTIC_RUMBLE"); return !(e && e[0] == '0'); }();
        static const float gain = [] { const char* e = std::getenv("APS5_HAPTIC_GAIN"); return e ? static_cast<float>(std::atof(e)) : 2.0f; }();
        if (on) {
            float pl = 0, pr = 0;
            const float* m = port->mix.data();
            for (std::uint32_t i = 0; i < port->len; ++i) { pl = std::max(pl, std::fabs(m[2 * i])); pr = std::max(pr, std::fabs(m[2 * i + 1])); }
            const float release = std::exp(-static_cast<float>(port->len) / (kSampleRate * 0.06f));
            port->vib_l = std::max(pl, port->vib_l * release);
            port->vib_r = std::max(pr, port->vib_r * release);
            const auto level = [&](float v) { return static_cast<std::uint8_t>(std::clamp(v * gain, 0.0f, 1.0f) * 255.0f + 0.5f); };
            const std::uint8_t large = level(port->vib_l), small = level(port->vib_r);
            if (port->vib_calls++ % 400 == 0 || ((large || small) && port->vib_calls < 64))
                std::fprintf(stderr, "[audio-haptic] GX-HAPTIC-RUMBLE port %d grain %u: peak L %.3f R %.3f -> large %u small %u (call %u)\n", handle, port->len, pl, pr, large, small, port->vib_calls);
            rt::pad::ApplyVibration(large, small);
        }
    }
    const rt::platform::Status status = rt::platform::AudioStreamWrite(port->stream, port->mix.data(), port->len);
    if (!status) NotImplemented_nid_no_patch("sceAudioOutOutput: host audio stream rejected a grain");
    return static_cast<int>(port->len);
}

int APS5_VABI AudioOutClose_nid_postfix(int handle) {
    std::shared_ptr<Port> port;
    {
        std::lock_guard lock(g_mutex);
        if (handle < 1 || handle > kPortsMax) return SCE_AUDIO_OUT_ERROR_INVALID_PORT;
        port = std::move(g_ports[static_cast<std::size_t>(handle - 1)]);
    }
    if (!port) return SCE_AUDIO_OUT_ERROR_INVALID_PORT;
    std::lock_guard output(port->output_lock);  // waits for an Output in flight
    port->open = false;
    rt::platform::AudioStreamClose(port->stream);
    port->stream = nullptr;
    return 0;
}

// Test hook (not a guest export): host stream of a port, nullptr for a closed handle.
rt::platform::AudioStream* AudioOutHostStream_nid_no_patch(int handle) {
    auto port = Find(handle);
    return port ? port->stream : nullptr;
}

}  // extern "C"

APS5_EXPORT("JfEPXVxhFqA", AudioOutInit_nid_postfix);
APS5_EXPORT("ekNvsT22rsY", AudioOutOpen_nid_postfix);
APS5_EXPORT("b+uAV89IlxE", AudioOutSetVolume_nid_postfix);
APS5_EXPORT("QOQtbeDqsT4", AudioOutOutput_nid_postfix);
APS5_EXPORT("s1--uE9mBFw", AudioOutClose_nid_postfix);
