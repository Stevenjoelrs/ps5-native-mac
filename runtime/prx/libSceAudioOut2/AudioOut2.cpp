// libSceAudioOut2: contexts that mix their ports into one host output stream (rt::platform::AudioStream).
//
// Reference: Kyty src/libs/libAudio2.cpp (the AudioOut2 implementation Silent Hill already ran on under
// KytyPS5), with AnyPS5 core/libs/prx/libSceAudioOut/src/AudioOut2*.cpp for the port-format table and the
// stereo folds. Where the two disagree, Kyty's observed behaviour for this title wins (handles, defaults,
// error codes, PCM capture); the divergences are listed in item AF-AUDIO.
//
// A context is the hardware output queue: queue_depth grains of num_grains stereo frames at 48 kHz. Each
// Push mixes every port's current PCM (copied when the title sets the PCM attribute) into one grain and
// queues it on the context's host stream, which plays in real time. The host stream carries a cushion
// of >= 40 ms ahead of the title's queue so the device never runs dry between pushes; the queue level the
// title sees counts only the grains beyond that cushion:
//     level = ceil(max(0, queued_frames - cushion) / grain), capped at queue_depth.
// A push on a full queue blocks until one grain has played (blocking != 0) or fails with
// SCE_AUDIO_OUT2_ERROR_NOT_READY; both wait on the stream's drain clock, never spinning.
#include "prx/libc/include/General.hpp"

#include <algorithm>
#include <cstdlib>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "platform/audio.hpp"
#include "platform/thread.hpp"
#include "prx/libSceAudioOut/PcmMix.hpp"
#include "prx/libScePad/Pad.hpp"

namespace {

// Kyty libAudio2.cpp; 0x8026800E is AnyPS5's hardware-table code for an unsupported bed format.
constexpr int SCE_AUDIO_OUT2_ERROR_INVALID_PARAM = static_cast<int>(0x80268001);
constexpr int SCE_AUDIO_OUT2_ERROR_OUT_OF_RESOURCE = static_cast<int>(0x80268002);
constexpr int SCE_AUDIO_OUT2_ERROR_BUSY = static_cast<int>(0x80268007);
constexpr int SCE_AUDIO_OUT2_ERROR_NOT_READY = static_cast<int>(0x80268008);
constexpr int SCE_AUDIO_OUT2_ERROR_INVALID_PORT = static_cast<int>(0x80268009);
constexpr int SCE_AUDIO_OUT2_ERROR_UNSUPPORTED_FORMAT = static_cast<int>(0x8026800E);
constexpr int SCE_AUDIO_OUT2_ERROR_PORT_FULL = static_cast<int>(0x80268012);
constexpr int SCE_AUDIO_OUT2_ERROR_MASTERING_INVALID_API_PARAM = static_cast<int>(0x80268201);
constexpr int SCE_AUDIO_OUT2_ERROR_MASTERING_INVALID_STATES_ID = static_cast<int>(0x80268204);

using ContextHandle = std::uint64_t;
using PortHandle = std::uint64_t;
using UserHandle = std::uintptr_t;

struct ContextParam {
    std::uint32_t max_ports;
    std::uint32_t max_object_ports;
    std::uint32_t guarantee_object_ports;
    std::uint32_t queue_depth;
    std::uint32_t num_grains;
    std::uint32_t flags;
    std::uint32_t reserved[10];
};
static_assert(sizeof(ContextParam) == 64);

struct PortParam {
    std::uint16_t port_type;
    std::uint16_t pad;
    std::uint32_t data_format;
    std::uint32_t sampling_freq;
    std::uint32_t flags;
    UserHandle user_handle;
    std::uint32_t reserved[10];
};
static_assert(sizeof(PortParam) == 64 && offsetof(PortParam, user_handle) == 16);

struct Attribute {
    std::uint32_t attribute_id;
    std::int32_t reserved;
    const void* value;
    std::size_t value_size;
};
static_assert(sizeof(Attribute) == 24);

struct PortState {
    std::uint16_t output;
    std::uint8_t num_channels;
    std::uint8_t pad1;
    std::int16_t volume;
    std::uint16_t reroute_counter;
    std::uint32_t flags;
    std::uint32_t pad2;
    std::uint64_t reserved[6];
};
static_assert(sizeof(PortState) == 64);

struct SystemState {
    float loudness;
    std::uint32_t pad;
    std::uint64_t reserved[7];
};
static_assert(sizeof(SystemState) == 64);

struct SpeakerAngle {
    std::int16_t azimuth;
    std::int16_t elevation;
};

struct SpeakerInfo {
    std::uint8_t type;
    std::uint8_t pad1;
    std::int16_t pad2;
    std::uint32_t available_bits;
    std::uint32_t flags;
    std::uint32_t pad3;
    SpeakerAngle speaker_angle[16];
};
static_assert(sizeof(SpeakerInfo) == 80);

struct MasteringStatesDescriptor {
    std::uint32_t id;
    std::uint32_t size;
};
constexpr std::uint32_t kMasteringChannels = 8;
template <std::uint32_t Bands>
struct MasteringCompressorStates {
    MasteringStatesDescriptor descriptor;
    std::uint32_t reserved[2];
    float input_rms[Bands][kMasteringChannels];
    float compression_coeff[Bands][kMasteringChannels];
};
struct MasteringLimiterStates {
    MasteringStatesDescriptor descriptor;
    std::uint32_t reserved[2];
    float input_peak[kMasteringChannels];
    float output_peak[kMasteringChannels];
    float gain_peak[kMasteringChannels];
};
template <std::uint32_t Bands>
struct MasteringStates {
    std::uint32_t states_id;
    std::uint32_t reserved[3];
    MasteringCompressorStates<Bands> compressor_states;
    MasteringLimiterStates limiter_states;
};

constexpr std::uint32_t kSampleRate = 48000;
constexpr std::uint32_t kDefaultGrain = 512;
constexpr std::uint32_t kDefaultQueueDepth = 4;

// PX-AUDIO-CUSHION: host-stream slack ahead of the title's queue. The title's mixer thread competes with
// rendering; this slack is what keeps the device fed while a frame hitches, which is audible as crackle.
// 40 ms was the old fixed value; APS5_AUDIO_CUSHION_MS overrides it (0 disables the cushion, max 500).
std::uint32_t CushionFrames() {
    static const std::uint32_t frames = [] {
        const char* e = std::getenv("APS5_AUDIO_CUSHION_MS");
        const long ms = e != nullptr && *e != '\0' ? std::atol(e) : 80;
        const long clamped = std::clamp(ms, 0L, 500L);
        return static_cast<std::uint32_t>(kSampleRate * clamped / 1000);
    }();
    return frames;
}

bool AudioDebug() {
    static const bool on = [] { const char* e = std::getenv("APS5_AUDIO_DEBUG"); return e && e[0] != '0'; }();
    return on;
}
constexpr std::size_t kContextsMax = 16;
constexpr std::size_t kPortsMax = 256;
constexpr std::uint32_t kAttributePcm = 0;
constexpr std::uint32_t kAttributeGain = 1;
constexpr std::uint32_t kAttributeAmbisonics = 8;
constexpr std::uint32_t kFormatChannelsShift = 8;
constexpr std::uint32_t kFormatChannelsMask = 0xFu;
constexpr std::uint32_t kFormatTypeMask = 0x7Fu;
constexpr std::uint32_t kFormatStdFlag = 0x80u;
constexpr std::uint32_t kFormatFieldsMask = 0xFFFu;
constexpr std::uint16_t kPortTypeObject = 0x100;
constexpr std::uint16_t kPortTypeVibration = 6;  // Kyty audioout2_port_type_to_audio_out_type
constexpr std::uint32_t kMasteringOutputRecording = 2;

struct Context {
    ContextHandle handle = 0;
    std::uint32_t grain = kDefaultGrain;
    std::uint32_t depth = kDefaultQueueDepth;
    std::uint32_t cushion = 0;
    rt::platform::AudioStream* stream = nullptr;
    // Serializes Push and Destroy; Push may block in it for a grain period.
    std::mutex push_lock;
    bool alive = true;  // guarded by push_lock
    std::vector<float> mix;  // grain stereo frames, used under push_lock
    rt::audio::StereoLimiter limiter;  // used under push_lock
};

struct Port {
    ContextHandle context = 0;
    UserHandle user = 0;
    std::uint16_t type = 0;
    std::uint32_t data_format = 0;
    std::uint32_t channels = 0;
    bool int16 = false;
    bool std_layout = false;
    bool object = false;
    const rt::audio::StereoFold* fold = nullptr;
    std::array<float, rt::audio::kMaxPcmChannels> gains{};
    std::uint32_t ambisonics = UINT32_MAX;
    bool attributes_locked = false;
    std::vector<std::uint8_t> pcm;  // the grain the title last handed over (empty = silent)
};

std::mutex g_mutex;
std::uint64_t g_next_context = 1;
std::uint64_t g_next_port = 1;
UserHandle g_next_user = 1;
std::map<ContextHandle, std::shared_ptr<Context>> g_contexts;
std::map<PortHandle, Port> g_ports;
std::vector<UserHandle> g_users;

std::shared_ptr<Context> FindContext(ContextHandle handle) {
    std::lock_guard lock(g_mutex);
    const auto it = g_contexts.find(handle);
    return it == g_contexts.end() ? nullptr : it->second;
}

bool KnownUser(UserHandle user) { return std::find(g_users.begin(), g_users.end(), user) != g_users.end(); }

std::uint32_t QueueLevel(const Context& context) {
    const std::uint32_t queued = rt::platform::AudioStreamQueuedFrames(context.stream);
    if (queued <= context.cushion) return 0;
    return std::min(context.depth, (queued - context.cushion + context.grain - 1) / context.grain);
}

std::size_t PcmBytes(const Port& port, std::uint32_t grain) {
    return static_cast<std::size_t>(grain) * port.channels * (port.int16 ? 2 : 4);
}

// Kyty audioout2_mix_object: a mono object centred at -3 dB, or a first-order ambisonics channel as a pair
// of left/right-facing cardioids (FuMa W at unity).
void MixObject(const Port& port, std::uint32_t grain, float* out) {
    constexpr float half_power = 0.70710678f;
    float left = half_power;
    float right = half_power;
    switch (port.ambisonics) {
        case UINT32_MAX:
        case 64: break;
        case 0: left = right = 1.0f; break;
        case 2:
        case 65: right = -half_power; break;
        default: return;  // other ambisonics channels carry nothing into a stereo decode
    }
    left *= port.gains[0];
    right *= port.gains[0];
    const auto* f32 = reinterpret_cast<const float*>(port.pcm.data());
    const auto* s16 = reinterpret_cast<const std::int16_t*>(port.pcm.data());
    for (std::uint32_t frame = 0; frame < grain; ++frame) {
        const float sample = port.int16 ? static_cast<float>(s16[frame]) / 32768.0f : f32[frame];
        out[2 * frame] += sample * left;
        out[2 * frame + 1] += sample * right;
    }
}

}  // namespace

extern "C" {

int APS5_VABI AudioOut2Initialize_nid_postfix() { return 0; }

int APS5_VABI AudioOut2ContextResetParam_nid_postfix(ContextParam* params) {
    if (params == nullptr) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    std::memset(params, 0, sizeof(*params));
    // Kyty AudioOut2ContextResetParam.
    params->max_ports = 256;
    params->max_object_ports = 256;
    params->guarantee_object_ports = 0;
    params->queue_depth = kDefaultQueueDepth;
    params->num_grains = kDefaultGrain;
    params->flags = 1;
    return 0;
}

int APS5_VABI AudioOut2ContextQueryMemory_nid_postfix(const ContextParam* params, std::size_t* memory_size) {
    if (params == nullptr || memory_size == nullptr) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    const std::uint32_t depth = params->queue_depth == 0 ? kDefaultQueueDepth : params->queue_depth;
    *memory_size = 0x10000u + static_cast<std::size_t>(depth) * 0x590u;  // Kyty
    return 0;
}

int APS5_VABI AudioOut2ContextCreate_nid_postfix(const ContextParam* params, void* buffer, std::size_t buffer_size, ContextHandle* ctx) {
    (void)buffer;
    (void)buffer_size;  // the context's working memory is host memory; the guest buffer stays untouched
    if (params == nullptr || ctx == nullptr) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    auto context = std::make_shared<Context>();
    context->grain = params->num_grains == 0 ? kDefaultGrain : params->num_grains;
    context->depth = params->queue_depth == 0 ? kDefaultQueueDepth : params->queue_depth;
    if (context->grain > kSampleRate || context->depth > 64) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    context->cushion = (CushionFrames() + context->grain - 1) / context->grain * context->grain;
    context->mix.assign(static_cast<std::size_t>(context->grain) * 2, 0.0f);
    {
        std::lock_guard lock(g_mutex);
        if (g_contexts.size() >= kContextsMax) return SCE_AUDIO_OUT2_ERROR_OUT_OF_RESOURCE;
    }
    rt::platform::AudioStreamConfig config;
    config.sample_rate = kSampleRate;
    config.channels = 2;
    config.period_frames = context->grain;
    config.capacity_frames = context->cushion + context->depth * context->grain;
    config.sink = rt::platform::AudioSink::Device;
    rt::platform::Status status = rt::platform::AudioStreamOpen(config, &context->stream);
    if (!status) {
        std::fprintf(stderr, "[libSceAudioOut2] host audio device unavailable (%s, os %d): the context plays silently on the output clock\n",
                     rt::platform::ErrName(status.err), status.os_code);
        config.sink = rt::platform::AudioSink::Timing;
        status = rt::platform::AudioStreamOpen(config, &context->stream);
        if (!status) return SCE_AUDIO_OUT2_ERROR_OUT_OF_RESOURCE;
    }
    std::lock_guard lock(g_mutex);
    if (g_contexts.size() >= kContextsMax) {
        rt::platform::AudioStreamClose(context->stream);
        return SCE_AUDIO_OUT2_ERROR_OUT_OF_RESOURCE;
    }
    context->handle = g_next_context++;
    *ctx = context->handle;
    if (AudioDebug()) {
        std::fprintf(stderr, "[audio-ctx] handle=%llu grain=%u depth=%u cushion=%u (%.1f ms) ring=%u frames\n",
                     static_cast<unsigned long long>(context->handle), context->grain, context->depth, context->cushion,
                     static_cast<double>(context->cushion) / kSampleRate * 1000.0,
                     context->cushion + context->depth * context->grain);
    }
    g_contexts.emplace(context->handle, std::move(context));
    return 0;
}

int APS5_VABI AudioOut2ContextDestroy_nid_postfix(ContextHandle ctx) {
    std::shared_ptr<Context> context;
    {
        std::lock_guard lock(g_mutex);
        const auto it = g_contexts.find(ctx);
        if (it == g_contexts.end()) return 0;  // Kyty: destroying an unknown context is not an error
        context = std::move(it->second);
        g_contexts.erase(it);
        for (auto port = g_ports.begin(); port != g_ports.end();) {
            port = port->second.context == ctx ? g_ports.erase(port) : std::next(port);
        }
    }
    std::lock_guard push(context->push_lock);  // waits for a Push in flight
    context->alive = false;
    rt::platform::AudioStreamClose(context->stream);
    context->stream = nullptr;
    return 0;
}

int APS5_VABI AudioOut2ContextAdvance_nid_postfix(ContextHandle ctx) {
    std::lock_guard lock(g_mutex);
    for (auto& [handle, port] : g_ports) {
        if (port.context == ctx) port.attributes_locked = false;
    }
    return 0;
}

int APS5_VABI AudioOut2ContextPush_nid_postfix(ContextHandle ctx, std::uint32_t blocking) {
    auto context = FindContext(ctx);
    if (!context) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    // PX-AUDIO-THREAD: the caller is the title's mixer thread, and the output clock waits on it. Unity's
    // FMOD thread does not always raise its own priority, and a default-QoS mixer misses grain deadlines
    // under load (audible crackle). Promote it once; APS5_AUDIO_THREAD_QOS=0 disables.
    static const bool promote_thread = [] { const char* e = std::getenv("APS5_AUDIO_THREAD_QOS"); return !(e && e[0] == '0'); }();
    static thread_local bool promoted = false;
    if (promote_thread && !promoted) {
        promoted = true;
        rt::platform::SetCurrentThreadQos(rt::platform::ThreadQos::UserInteractive);
    }
    std::lock_guard push(context->push_lock);
    if (!context->alive) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    if (QueueLevel(*context) >= context->depth) {
        if (blocking == 0) return SCE_AUDIO_OUT2_ERROR_NOT_READY;
        // Room for one more grain behind the cushion: one grain has played.
        (void)rt::platform::AudioStreamWaitQueuedAtMost(context->stream, context->cushion + (context->depth - 1) * context->grain);
    }
    std::fill(context->mix.begin(), context->mix.end(), 0.0f);
    {
        std::lock_guard lock(g_mutex);
        for (const auto& [handle, port] : g_ports) {
            if (port.context != ctx || port.pcm.empty() || port.type == kPortTypeVibration) continue;
            if (port.object) {
                MixObject(port, context->grain, context->mix.data());
            } else {
                rt::audio::MixToStereo(port.pcm.data(), port.int16, *port.fold, port.std_layout ? rt::audio::kStd8ChOrder : nullptr,
                                       port.gains.data(), context->grain, context->mix.data());
            }
        }
    }
    // PX-AUDIO-MASTER: the PS5 mastering stage is a system limiter; emulate its ceiling here so a burst of
    // simultaneous effects does not hit ClampStereo's hard clip. APS5_AUDIO_LIMITER=0 restores the bare clamp.
    static const bool limiter_on = [] { const char* e = std::getenv("APS5_AUDIO_LIMITER"); return !(e && e[0] == '0'); }();
    const bool audio_debug = AudioDebug();
    float pre_peak = 0.0f;
    std::uint32_t pre_clipped = 0;
    if (audio_debug) {
        for (std::uint32_t i = 0; i < context->grain * 2; ++i) {
            const float v = std::fabs(context->mix[i]);
            if (!std::isfinite(v)) continue;
            pre_peak = std::max(pre_peak, v);
            pre_clipped += v > 1.0f ? 1u : 0u;
        }
    }
    if (limiter_on) context->limiter.Process(context->mix.data(), context->grain, kSampleRate);
    rt::audio::ClampStereo(context->mix.data(), context->grain * 2);
    if (audio_debug) {
        static std::uint64_t pushes = 0;
        static std::uint64_t clipped_pushes = 0;
        static auto last_push = std::chrono::steady_clock::now();
        static std::uint32_t max_gap_ms = 0;
        static std::uint64_t late_pushes = 0;
        const auto now = std::chrono::steady_clock::now();
        const auto gap_ms = static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_push).count());
        last_push = now;
        max_gap_ms = std::max(max_gap_ms, gap_ms);
        const std::uint32_t grain_ms = context->grain * 1000 / kSampleRate;
        if (gap_ms > grain_ms + 8) ++late_pushes;
        ++pushes;
        if (pre_peak > 1.0f) {
            if (clipped_pushes < 200)
                std::fprintf(stderr, "[audio-master] push %llu peak %.3f (%u samples over full scale) -> gain %.3f\n",
                             static_cast<unsigned long long>(pushes), pre_peak, pre_clipped, context->limiter.gain);
            ++clipped_pushes;
        }
        if (pushes % 2000 == 0) {
            const auto stats = rt::platform::AudioStreamGetStats(context->stream);
            std::fprintf(stderr, "[audio-master] pushes=%llu clamped_pushes=%llu underrun_ms=%.1f max_gap_ms=%u late_pushes=%llu\n",
                         static_cast<unsigned long long>(pushes), static_cast<unsigned long long>(clipped_pushes),
                         static_cast<double>(stats.underrun_frames) / kSampleRate * 1000.0, max_gap_ms,
                         static_cast<unsigned long long>(late_pushes));
            max_gap_ms = 0;
            late_pushes = 0;
        }
    }
    {
        // GX-HAPTIC-RUMBLE: DualSense haptics are an audio stream (the vibration port, type 6). Titles that rumble through audio
        // (Unity PS5 'Gamepad DSP Feeder' + FMOD ControllerVibration banks) never call scePadSetVibration. Peak per channel
        // (fast attack, ~60 ms release) -> channel 0 = large motor, channel 1 (or 0 when mono) = small motor.
        // APS5_HAPTIC_GAIN (default 2.0) scales it, APS5_HAPTIC_RUMBLE=0 disables.
        static const bool on = [] { const char* e = std::getenv("APS5_HAPTIC_RUMBLE"); return !(e && e[0] == '0'); }();
        static const float gain = [] { const char* e = std::getenv("APS5_HAPTIC_GAIN"); return e ? static_cast<float>(std::atof(e)) : 2.0f; }();
        static float vib_l = 0, vib_r = 0;
        static std::uint32_t vib_calls = 0;
        bool seen = false;
        float pl = 0, pr = 0;
        if (on) {
            std::lock_guard lock(g_mutex);
            for (const auto& [handle, port] : g_ports) {
                if (port.context != ctx || port.type != kPortTypeVibration || port.pcm.empty() || port.channels == 0) continue;
                seen = true;
                const auto* f32 = reinterpret_cast<const float*>(port.pcm.data());
                const auto* s16 = reinterpret_cast<const std::int16_t*>(port.pcm.data());
                for (std::uint32_t f = 0; f < context->grain; ++f) {
                    const std::size_t base = static_cast<std::size_t>(f) * port.channels;
                    const auto at = [&](std::uint32_t c) { return std::fabs(port.int16 ? static_cast<float>(s16[base + c]) / 32768.0f : f32[base + c]); };
                    pl = std::max(pl, at(0));
                    pr = std::max(pr, at(port.channels > 1 ? 1 : 0));
                }
            }
        }
        if (seen) {
            const float release = std::exp(-static_cast<float>(context->grain) / (kSampleRate * 0.06f));
            vib_l = std::max(pl, vib_l * release);
            vib_r = std::max(pr, vib_r * release);
            const auto level = [&](float v) { return static_cast<std::uint8_t>(std::clamp(v * gain, 0.0f, 1.0f) * 255.0f + 0.5f); };
            const std::uint8_t large = level(vib_l), small = level(vib_r);
            if (vib_calls++ % 400 == 0 || ((large || small) && vib_calls < 64))
                std::fprintf(stderr, "[audio-haptic] GX-HAPTIC-RUMBLE (AudioOut2) ctx grain %u: peak L %.3f R %.3f -> large %u small %u (call %u)\n", context->grain, pl, pr, large, small, vib_calls);
            rt::pad::ApplyVibration(large, small);
        }
    }
    const rt::platform::Status status = rt::platform::AudioStreamWrite(context->stream, context->mix.data(), context->grain);
    if (!status) NotImplemented_nid_no_patch("sceAudioOut2ContextPush: host audio stream rejected a grain");
    return 0;
}

int APS5_VABI AudioOut2ContextGetQueueLevel_nid_postfix(ContextHandle ctx, std::uint32_t* queue_level, std::uint32_t* available_queues) {
    auto context = FindContext(ctx);
    // Kyty: an unknown context reads as an empty default-depth queue.
    const std::uint32_t depth = context ? context->depth : kDefaultQueueDepth;
    const std::uint32_t level = context ? QueueLevel(*context) : 0;
    if (queue_level != nullptr) *queue_level = level;
    if (available_queues != nullptr) *available_queues = depth - level;
    return 0;
}

int APS5_VABI AudioOut2PortCreate_nid_postfix(ContextHandle ctx, const PortParam* params, PortHandle* port) {
    if (params == nullptr || port == nullptr) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    const std::uint32_t format = params->data_format;
    const std::uint32_t channels = (format >> kFormatChannelsShift) & kFormatChannelsMask;
    const std::uint32_t sample_type = format & kFormatTypeMask;
    const bool object = (params->port_type & 0xFF00u) == kPortTypeObject;
    Port entry;
    entry.context = ctx;
    entry.user = params->user_handle;
    entry.type = params->port_type;
    entry.data_format = format;
    entry.channels = channels;
    entry.int16 = sample_type == 1;
    entry.std_layout = (format & kFormatStdFlag) != 0;
    entry.object = object;
    entry.fold = rt::audio::StereoFoldFor(channels);
    entry.gains.fill(1.0f);
    if (!object) {
        // AnyPS5 AudioOut2PortLayouts table: the STD flag needs 8 channels; then only 1/2/8/12-channel
        // float or S16 beds are accepted.
        if ((format & kFormatStdFlag) != 0 && channels != 8) {
            *port = static_cast<PortHandle>(-1);
            return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
        }
        if (entry.fold == nullptr || channels == 6 || sample_type > 1 || (format & ~kFormatFieldsMask) != 0) {
            *port = static_cast<PortHandle>(-1);
            return SCE_AUDIO_OUT2_ERROR_UNSUPPORTED_FORMAT;
        }
        // Beds are mixed grain-for-grain into the 48 kHz context; another rate would need a resampler.
        if (params->sampling_freq != kSampleRate) NotImplemented_nid_no_patch("sceAudioOut2PortCreate: bed port sampling_freq != 48000");
    }
    std::lock_guard lock(g_mutex);
    if (g_contexts.find(ctx) == g_contexts.end()) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    // Kyty: objects are mono 48 kHz ports of type 0x100.
    if (object && (params->port_type != kPortTypeObject || params->sampling_freq != kSampleRate || channels != 1 || sample_type > 1 ||
                   (format & ~kFormatFieldsMask & ~kFormatStdFlag) != 0 || entry.std_layout)) {
        return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    }
    if (!KnownUser(params->user_handle)) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    if (g_ports.size() >= kPortsMax) return SCE_AUDIO_OUT2_ERROR_PORT_FULL;
    const PortHandle handle = g_next_port++;
    if (AudioDebug()) {
        std::fprintf(stderr, "[audio-port] type=0x%x channels=%u int16=%d std=%d object=%d freq=%u\n", entry.type, entry.channels,
                     entry.int16 ? 1 : 0, entry.std_layout ? 1 : 0, entry.object ? 1 : 0, params->sampling_freq);
    }
    g_ports.emplace(handle, std::move(entry));
    *port = handle;
    return 0;
}

int APS5_VABI AudioOut2PortDestroy_nid_postfix(PortHandle port) {
    std::lock_guard lock(g_mutex);
    g_ports.erase(port);  // Kyty: an unknown port is not an error
    return 0;
}

int APS5_VABI AudioOut2PortSetAttributes_nid_postfix(PortHandle port, const Attribute* attributes, std::uint32_t num) {
    if (num != 0 && attributes == nullptr) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    std::lock_guard lock(g_mutex);
    const auto it = g_ports.find(port);
    if (it == g_ports.end()) return SCE_AUDIO_OUT2_ERROR_INVALID_PORT;
    Port& state = it->second;
    const auto context = g_contexts.find(state.context);
    const std::uint32_t grain = context != g_contexts.end() ? context->second->grain : kDefaultGrain;
    // Validate everything first (Kyty): a rejected call changes nothing.
    const void* pcm = nullptr;
    auto gains = state.gains;
    auto ambisonics = state.ambisonics;
    std::uint32_t seen = 0;
    for (std::uint32_t i = 0; i < num; ++i) {
        const Attribute& attribute = attributes[i];
        const std::uint32_t id = attribute.attribute_id;
        if (id != kAttributePcm && id != kAttributeGain && id != kAttributeAmbisonics) continue;  // not modelled (AnyPS5 ids 5, 9)
        if ((seen & (1u << id)) != 0) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
        seen |= 1u << id;
        if (id != kAttributePcm && state.attributes_locked) continue;
        if (attribute.value == nullptr) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
        if (id == kAttributePcm) {
            if (attribute.value_size < sizeof(void*)) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
            std::memcpy(&pcm, attribute.value, sizeof(pcm));
        } else if (id == kAttributeGain) {
            if (attribute.value_size != state.channels * sizeof(float)) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
            std::memcpy(gains.data(), attribute.value, attribute.value_size);
            for (std::uint32_t c = 0; c < state.channels; ++c) {
                if (!std::isfinite(gains[c]) || gains[c] < 0.0f) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
            }
        } else {
            if (!state.object || attribute.value_size != sizeof(ambisonics)) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
            std::memcpy(&ambisonics, attribute.value, sizeof(ambisonics));
            if (ambisonics != UINT32_MAX && ambisonics > 15 && (ambisonics < 64 || ambisonics > 99)) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
        }
    }
    state.gains = gains;
    state.ambisonics = ambisonics;
    if ((seen & (1u << kAttributePcm)) != 0) {
        if (pcm != nullptr) {
            const auto* bytes = static_cast<const std::uint8_t*>(pcm);
            state.pcm.assign(bytes, bytes + PcmBytes(state, grain));
        } else {
            state.pcm.clear();
        }
        state.attributes_locked = state.object;  // an object's placement is fixed until the next Advance
    }
    return 0;
}

int APS5_VABI AudioOut2PortGetState_nid_postfix(PortHandle port, PortState* state) {
    if (state == nullptr) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    std::memset(state, 0, sizeof(*state));
    state->output = 1;  // main output
    state->num_channels = 2;
    state->volume = 127;
    std::lock_guard lock(g_mutex);
    const auto it = g_ports.find(port);
    if (it != g_ports.end()) state->num_channels = static_cast<std::uint8_t>(it->second.channels);
    return 0;
}

int APS5_VABI AudioOut2GetSystemState_nid_postfix(SystemState* state) {
    if (state == nullptr) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    std::memset(state, 0, sizeof(*state));
    return 0;
}

int APS5_VABI AudioOut2UserCreate_nid_postfix(std::uint32_t user_id, UserHandle* handle) {
    (void)user_id;
    if (handle == nullptr) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    std::lock_guard lock(g_mutex);
    *handle = g_next_user++;
    g_users.push_back(*handle);
    return 0;
}

int APS5_VABI AudioOut2UserDestroy_nid_postfix(UserHandle handle) {
    std::lock_guard lock(g_mutex);
    const auto it = std::find(g_users.begin(), g_users.end(), handle);
    if (it == g_users.end()) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    for (const auto& [port, state] : g_ports) {
        if (state.user == handle) return SCE_AUDIO_OUT2_ERROR_BUSY;
    }
    g_users.erase(it);
    return 0;
}

int APS5_VABI AudioOut2UserGetSupportedAttributes_nid_postfix(UserHandle handle, std::uint32_t* context_attributes, std::uint32_t* port_attributes) {
    if (context_attributes == nullptr || port_attributes == nullptr) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    std::lock_guard lock(g_mutex);
    if (!KnownUser(handle)) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    *context_attributes = 0;
    *port_attributes = (1u << kAttributePcm) | (1u << kAttributeGain) | (1u << kAttributeAmbisonics);
    return 0;
}

int APS5_VABI AudioOut2GetSpeakerInfo_nid_postfix(SpeakerInfo* info, std::uint32_t flags) {
    (void)flags;
    if (info == nullptr) return SCE_AUDIO_OUT2_ERROR_INVALID_PARAM;
    // The host output is stereo: front left / right at -30 / +30 degrees (Kyty).
    std::memset(info, 0, sizeof(*info));
    info->available_bits = 0x03;
    info->speaker_angle[0] = {-30, 0};
    info->speaker_angle[1] = {30, 0};
    return 0;
}

// Mastering (system compressor / limiter): parameters are validated and accepted; the host mix applies no
// compressor (item AF-AUDIO-MASTERING), which is what GetState reports (all-zero states).
int APS5_VABI AudioOut2MasteringInit_nid_postfix(std::uint32_t flags) {
    (void)flags;
    return 0;
}

int APS5_VABI AudioOut2MasteringSetParam_nid_postfix(const void* param, std::uint32_t output, std::uint32_t flags) {
    (void)flags;
    if (param == nullptr || output > kMasteringOutputRecording) return SCE_AUDIO_OUT2_ERROR_MASTERING_INVALID_API_PARAM;
    return 0;
}

int APS5_VABI AudioOut2MasteringGetState_nid_postfix(void* state, std::uint32_t output, UserHandle user) {
    (void)output;
    (void)user;
    if (state == nullptr) return SCE_AUDIO_OUT2_ERROR_MASTERING_INVALID_API_PARAM;
    std::uint32_t states_id = 0;
    std::memcpy(&states_id, state, sizeof(states_id));
    auto fill = [&](auto* full, std::uint32_t compressor_id) {
        std::memset(full, 0, sizeof(*full));
        full->states_id = states_id;
        full->compressor_states.descriptor = {compressor_id, static_cast<std::uint32_t>(sizeof(full->compressor_states))};
        full->limiter_states.descriptor = {0x01010003u, static_cast<std::uint32_t>(sizeof(full->limiter_states))};
    };
    switch (states_id) {
        case 1: fill(static_cast<MasteringStates<3>*>(state), 0x01010001u); return 0;
        case 2: fill(static_cast<MasteringStates<4>*>(state), 0x01020001u); return 0;
        default: return SCE_AUDIO_OUT2_ERROR_MASTERING_INVALID_STATES_ID;
    }
}

int APS5_VABI AudioOut2MasteringTerm_nid_postfix() { return 0; }

// Test hook (not a guest export): the host stream of a context, nullptr if unknown.
rt::platform::AudioStream* AudioOut2HostStream_nid_no_patch(std::uint64_t ctx) {
    auto context = FindContext(ctx);
    return context ? context->stream : nullptr;
}

}  // extern "C"

APS5_EXPORT("gatEUKG+Ea4", AudioOut2PortGetState_nid_postfix);
APS5_EXPORT("DImz2Ft9E2g", AudioOut2GetSpeakerInfo_nid_postfix);
APS5_EXPORT("cd+Rtw+D1x8", AudioOut2PortDestroy_nid_postfix);
APS5_EXPORT("g2tViFIohHE", AudioOut2Initialize_nid_postfix);
APS5_EXPORT("JK2wamZPzwM", AudioOut2PortCreate_nid_postfix);
APS5_EXPORT("8XTArSPyWHk", AudioOut2PortSetAttributes_nid_postfix);
APS5_EXPORT("PE2zHMqLSHs", AudioOut2ContextAdvance_nid_postfix);
APS5_EXPORT("aII9h5nli9U", AudioOut2ContextPush_nid_postfix);
APS5_EXPORT("t5YrizufpQc", AudioOut2ContextResetParam_nid_postfix);
APS5_EXPORT("pDmme7Bgm6E", AudioOut2ContextQueryMemory_nid_postfix);
APS5_EXPORT("0x6o1VVAYSY", AudioOut2ContextCreate_nid_postfix);
APS5_EXPORT("on6ZH7Abo10", AudioOut2ContextDestroy_nid_postfix);
APS5_EXPORT("IaZXJ9M79uo", AudioOut2UserDestroy_nid_postfix);
APS5_EXPORT("xywYcRB7nbQ", AudioOut2UserCreate_nid_postfix);
APS5_EXPORT("R7d0F1g2qsU", AudioOut2ContextGetQueueLevel_nid_postfix);
APS5_EXPORT("2bbBBOkH4CY", AudioOut2MasteringTerm_nid_postfix);
APS5_EXPORT("XHl38ZNknbs", AudioOut2MasteringInit_nid_postfix);
APS5_EXPORT("v8iOE+j8a5o", AudioOut2MasteringSetParam_nid_postfix);
