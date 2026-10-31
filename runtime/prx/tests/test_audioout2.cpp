// libSceAudioOut2: contexts, ports, attribute validation, grain pacing on the host output clock, mixing.
#include "minitest.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <vector>

#include "platform/audio.hpp"
#include "platform/common/audio_internal.hpp"
#include "platform/time.hpp"

namespace {

struct ContextParam {
    std::uint32_t max_ports, max_object_ports, guarantee_object_ports, queue_depth, num_grains, flags;
    std::uint32_t reserved[10];
};
struct PortParam {
    std::uint16_t port_type, pad;
    std::uint32_t data_format, sampling_freq, flags;
    std::uintptr_t user_handle;
    std::uint32_t reserved[10];
};
struct Attribute {
    std::uint32_t attribute_id;
    std::int32_t reserved;
    const void* value;
    std::size_t value_size;
};
struct PortState {
    std::uint16_t output;
    std::uint8_t num_channels, pad1;
    std::int16_t volume;
    std::uint16_t reroute_counter;
    std::uint32_t flags, pad2;
    std::uint64_t reserved[6];
};
struct SpeakerInfo {
    std::uint8_t type, pad1;
    std::int16_t pad2;
    std::uint32_t available_bits, flags, pad3;
    std::int16_t angles[32];
};

constexpr int kInvalidParam = static_cast<int>(0x80268001);
constexpr int kBusy = static_cast<int>(0x80268007);
constexpr int kNotReady = static_cast<int>(0x80268008);
constexpr int kInvalidPort = static_cast<int>(0x80268009);
constexpr int kUnsupportedFormat = static_cast<int>(0x8026800E);
constexpr int kMasteringInvalidParam = static_cast<int>(0x80268201);
constexpr int kMasteringInvalidStatesId = static_cast<int>(0x80268204);

}  // namespace

extern "C" {
int AudioOut2Initialize_nid_postfix();
int AudioOut2ContextResetParam_nid_postfix(ContextParam*);
int AudioOut2ContextQueryMemory_nid_postfix(const ContextParam*, std::size_t*);
int AudioOut2ContextCreate_nid_postfix(const ContextParam*, void*, std::size_t, std::uint64_t*);
int AudioOut2ContextDestroy_nid_postfix(std::uint64_t);
int AudioOut2ContextAdvance_nid_postfix(std::uint64_t);
int AudioOut2ContextPush_nid_postfix(std::uint64_t, std::uint32_t);
int AudioOut2ContextGetQueueLevel_nid_postfix(std::uint64_t, std::uint32_t*, std::uint32_t*);
int AudioOut2PortCreate_nid_postfix(std::uint64_t, const PortParam*, std::uint64_t*);
int AudioOut2PortDestroy_nid_postfix(std::uint64_t);
int AudioOut2PortSetAttributes_nid_postfix(std::uint64_t, const Attribute*, std::uint32_t);
int AudioOut2PortGetState_nid_postfix(std::uint64_t, PortState*);
int AudioOut2UserCreate_nid_postfix(std::uint32_t, std::uintptr_t*);
int AudioOut2UserDestroy_nid_postfix(std::uintptr_t);
int AudioOut2UserGetSupportedAttributes_nid_postfix(std::uintptr_t, std::uint32_t*, std::uint32_t*);
int AudioOut2GetSpeakerInfo_nid_postfix(SpeakerInfo*, std::uint32_t);
int AudioOut2MasteringInit_nid_postfix(std::uint32_t);
int AudioOut2MasteringSetParam_nid_postfix(const void*, std::uint32_t, std::uint32_t);
int AudioOut2MasteringGetState_nid_postfix(void*, std::uint32_t, std::uintptr_t);
int AudioOut2MasteringTerm_nid_postfix();
rt::platform::AudioStream* AudioOut2HostStream_nid_no_patch(std::uint64_t);
}

namespace {

double Seconds() { return static_cast<double>(rt::platform::MonotonicNanos()) * 1e-9; }

double CpuSeconds() {
    timespec ts{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

std::uint64_t MakeContext(std::uint32_t depth, std::uint32_t grain) {
    ContextParam params{};
    CHECK(AudioOut2ContextResetParam_nid_postfix(&params) == 0);
    params.queue_depth = depth;
    params.num_grains = grain;
    std::size_t bytes = 0;
    CHECK(AudioOut2ContextQueryMemory_nid_postfix(&params, &bytes) == 0);
    std::vector<std::uint8_t> memory(bytes);
    std::uint64_t ctx = 0;
    CHECK(AudioOut2ContextCreate_nid_postfix(&params, memory.data(), memory.size(), &ctx) == 0);
    return ctx;
}

int MakePort(std::uint64_t ctx, std::uintptr_t user, std::uint16_t type, std::uint32_t format, std::uint64_t* port) {
    PortParam params{};
    params.port_type = type;
    params.data_format = format;
    params.sampling_freq = 48000;
    params.user_handle = user;
    return AudioOut2PortCreate_nid_postfix(ctx, &params, port);
}

int SetPcm(std::uint64_t port, const void* pcm) {
    const Attribute attribute{0, 0, &pcm, sizeof(pcm)};
    return AudioOut2PortSetAttributes_nid_postfix(port, &attribute, 1);
}

std::vector<float> LastGrain(std::uint64_t ctx, std::uint32_t frames) {
    rt::platform::AudioStream* s = AudioOut2HostStream_nid_no_patch(ctx);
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

TEST(audioout2_params_users_and_port_formats) {
    CHECK(AudioOut2Initialize_nid_postfix() == 0);
    ContextParam params{};
    CHECK(AudioOut2ContextResetParam_nid_postfix(nullptr) == kInvalidParam);
    CHECK(AudioOut2ContextResetParam_nid_postfix(&params) == 0);
    CHECK(params.max_ports == 256 && params.queue_depth == 4 && params.num_grains == 512 && params.flags == 1);
    std::size_t bytes = 0;
    CHECK(AudioOut2ContextQueryMemory_nid_postfix(&params, nullptr) == kInvalidParam);
    CHECK(AudioOut2ContextQueryMemory_nid_postfix(&params, &bytes) == 0 && bytes == 0x10000 + 4 * 0x590);
    std::uint64_t ctx = 0;
    CHECK(AudioOut2ContextCreate_nid_postfix(nullptr, nullptr, 0, &ctx) == kInvalidParam);
    ctx = MakeContext(4, 512);

    std::uint64_t port = 0;
    CHECK(MakePort(ctx, 12345, 0, 0x200, &port) == kInvalidParam);  // unknown user handle
    std::uintptr_t user = 0;
    CHECK(AudioOut2UserCreate_nid_postfix(0, nullptr) == kInvalidParam);
    CHECK(AudioOut2UserCreate_nid_postfix(1, &user) == 0);
    std::uint32_t context_attrs = 9, port_attrs = 9;
    CHECK(AudioOut2UserGetSupportedAttributes_nid_postfix(user, &context_attrs, &port_attrs) == 0);
    CHECK(context_attrs == 0 && port_attrs == ((1u << 0) | (1u << 1) | (1u << 8)));
    CHECK(AudioOut2UserGetSupportedAttributes_nid_postfix(user + 1000, &context_attrs, &port_attrs) == kInvalidParam);

    // AnyPS5 AudioOut2PortLayouts table rows.
    const struct { std::uint32_t format; int result; } rows[] = {
        {0x000, kUnsupportedFormat}, {0x080, kInvalidParam}, {0x100, 0}, {0x101, 0}, {0x102, kUnsupportedFormat},
        {0x17F, kUnsupportedFormat}, {0x180, kInvalidParam}, {0x200, 0}, {0x201, 0}, {0x300, kUnsupportedFormat},
        {0x600, kUnsupportedFormat}, {0x680, kInvalidParam}, {0x800, 0}, {0x880, 0}, {0x881, 0}, {0x882, kUnsupportedFormat},
        {0xC00, 0}, {0xC01, 0}, {0xC80, kInvalidParam},
    };
    std::vector<std::uint64_t> ports;
    for (const auto& row : rows) {
        port = 0;
        const int r = MakePort(ctx, user, 0, row.format, &port);
        CHECK(r == row.result);
        if (r == 0) ports.push_back(port);
        else CHECK(port == static_cast<std::uint64_t>(-1));
    }
    CHECK(MakePort(ctx + 999, user, 0, 0x200, &port) == kInvalidParam);  // unknown context
    CHECK(MakePort(ctx, user, 0x100, 0x100, &port) == 0);                 // mono object
    ports.push_back(port);
    CHECK(MakePort(ctx, user, 0x100, 0x200, &port) == kInvalidParam);     // objects are mono
    CHECK(MakePort(ctx, user, 0x101, 0x100, &port) == kInvalidParam);
    PortState state{};
    CHECK(AudioOut2PortGetState_nid_postfix(ports[0], nullptr) == kInvalidParam);
    CHECK(AudioOut2PortGetState_nid_postfix(ports[0], &state) == 0);
    CHECK(state.output == 1 && state.volume == 127 && state.num_channels == 1);

    CHECK(AudioOut2UserDestroy_nid_postfix(user) == kBusy);
    for (auto p : ports) CHECK(AudioOut2PortDestroy_nid_postfix(p) == 0);
    CHECK(AudioOut2UserDestroy_nid_postfix(user) == 0);
    CHECK(AudioOut2UserDestroy_nid_postfix(user) == kInvalidParam);
    CHECK(AudioOut2ContextDestroy_nid_postfix(ctx) == 0);
}

TEST(audioout2_set_attributes_validation) {
    const std::uint64_t ctx = MakeContext(2, 256);
    std::uintptr_t user = 0;
    CHECK(AudioOut2UserCreate_nid_postfix(1, &user) == 0);
    std::uint64_t bed = 0, object = 0;
    CHECK(MakePort(ctx, user, 0, 0x200, &bed) == 0);
    CHECK(MakePort(ctx, user, 0x100, 0x100, &object) == 0);
    CHECK(AudioOut2PortSetAttributes_nid_postfix(bed, nullptr, 1) == kInvalidParam);
    CHECK(AudioOut2PortSetAttributes_nid_postfix(999999, nullptr, 0) == kInvalidPort);
    const float gains[2] = {1.0f, 0.5f};
    const float negative[2] = {1.0f, -0.5f};
    const float* pcm = nullptr;
    const Attribute dup[2] = {{1, 0, gains, sizeof(gains)}, {1, 0, gains, sizeof(gains)}};
    CHECK(AudioOut2PortSetAttributes_nid_postfix(bed, dup, 2) == kInvalidParam);
    const Attribute short_gain{1, 0, gains, sizeof(float)};
    CHECK(AudioOut2PortSetAttributes_nid_postfix(bed, &short_gain, 1) == kInvalidParam);
    const Attribute neg_gain{1, 0, negative, sizeof(negative)};
    CHECK(AudioOut2PortSetAttributes_nid_postfix(bed, &neg_gain, 1) == kInvalidParam);
    const Attribute null_value{1, 0, nullptr, 8};
    CHECK(AudioOut2PortSetAttributes_nid_postfix(bed, &null_value, 1) == kInvalidParam);
    const Attribute short_pcm{0, 0, &pcm, 4};
    CHECK(AudioOut2PortSetAttributes_nid_postfix(bed, &short_pcm, 1) == kInvalidParam);
    const std::uint32_t ambisonics = 0;
    const Attribute bed_ambi{8, 0, &ambisonics, sizeof(ambisonics)};
    CHECK(AudioOut2PortSetAttributes_nid_postfix(bed, &bed_ambi, 1) == kInvalidParam);
    const std::uint32_t bad_ambi = 30;
    const Attribute obj_bad_ambi{8, 0, &bad_ambi, sizeof(bad_ambi)};
    CHECK(AudioOut2PortSetAttributes_nid_postfix(object, &obj_bad_ambi, 1) == kInvalidParam);
    const Attribute ignored{5, 0, nullptr, 0};  // ids the library does not model are skipped
    CHECK(AudioOut2PortSetAttributes_nid_postfix(bed, &ignored, 1) == 0);
    CHECK(AudioOut2ContextDestroy_nid_postfix(ctx) == 0);
    CHECK(AudioOut2PortSetAttributes_nid_postfix(bed, &ignored, 1) == kInvalidPort);  // destroyed with its context
    CHECK(AudioOut2UserDestroy_nid_postfix(user) == 0);
}

TEST(audioout2_push_paces_on_the_output_clock) {
    constexpr std::uint32_t grain = 256;
    const std::uint64_t ctx = MakeContext(2, grain);
    // Non-blocking pushes fill the 40 ms cushion (8 grains) plus the title's 2-grain queue, then NOT_READY.
    int accepted = 0;
    while (AudioOut2ContextPush_nid_postfix(ctx, 0) == 0) ++accepted;
    CHECK(accepted >= 10 && accepted <= 12);
    std::uint32_t level = 0, available = 9;
    CHECK(AudioOut2ContextGetQueueLevel_nid_postfix(ctx, &level, &available) == 0);
    CHECK(level + available == 2);
    CHECK(AudioOut2ContextPush_nid_postfix(ctx, 0) == kNotReady || level < 2);
    constexpr int kPushes = 40;  // 10240 frames = 213 ms
    const double cpu0 = CpuSeconds();
    const double t0 = Seconds();
    for (int i = 0; i < kPushes; ++i) CHECK(AudioOut2ContextPush_nid_postfix(ctx, 1) == 0);
    const double wall = Seconds() - t0;
    const double cpu = CpuSeconds() - cpu0;
    CHECK(wall >= kPushes * grain / 48000.0 - 0.012);  // one grain played per blocking push
    CHECK(wall < 2.0);
    CHECK(cpu < 0.25 * wall + 0.02);
    CHECK(AudioOut2ContextPush_nid_postfix(ctx + 12345, 1) == kInvalidParam);
    // An unknown context reads as an empty default queue (Kyty).
    CHECK(AudioOut2ContextGetQueueLevel_nid_postfix(ctx + 12345, &level, &available) == 0 && level == 0 && available == 4);
    CHECK(AudioOut2ContextDestroy_nid_postfix(ctx) == 0);
    CHECK(AudioOut2ContextPush_nid_postfix(ctx, 1) == kInvalidParam);
}

TEST(audioout2_mixes_beds_and_objects) {
    constexpr std::uint32_t grain = 256;
    const std::uint64_t ctx = MakeContext(4, grain);
    std::uintptr_t user = 0;
    CHECK(AudioOut2UserCreate_nid_postfix(1, &user) == 0);
    std::uint64_t bed = 0, s16 = 0, object = 0, vibration = 0;
    CHECK(MakePort(ctx, user, 0, 0x200, &bed) == 0);        // float stereo
    CHECK(MakePort(ctx, user, 1, 0x101, &s16) == 0);        // S16 mono BGM
    CHECK(MakePort(ctx, user, 0x100, 0x100, &object) == 0); // float mono object
    CHECK(MakePort(ctx, user, 6, 0x100, &vibration) == 0);  // vibration: never in the speaker mix
    std::vector<float> stereo(grain * 2, 0.3f);
    std::vector<std::int16_t> mono16(grain, 4096);  // 0.125
    std::vector<float> obj(grain, 0.4f);
    std::vector<float> loud(grain, 1.0f);
    const float gains[2] = {1.0f, 0.5f};
    const float* stereo_ptr = stereo.data();
    const Attribute bed_attrs[2] = {{0, 0, &stereo_ptr, sizeof(stereo_ptr)}, {1, 0, gains, sizeof(gains)}};
    CHECK(AudioOut2PortSetAttributes_nid_postfix(bed, bed_attrs, 2) == 0);
    CHECK(SetPcm(s16, mono16.data()) == 0);
    CHECK(SetPcm(object, obj.data()) == 0);
    CHECK(SetPcm(vibration, loud.data()) == 0);
    stereo.assign(stereo.size(), 0.0f);  // the PCM was captured when it was set
    CHECK(AudioOut2ContextPush_nid_postfix(ctx, 1) == 0);
    auto out = LastGrain(ctx, grain);
    const float centre = 0.4f * 0.70710678f;
    CHECK(Near(out[0], 0.3f + 0.125f + centre) && Near(out[1], 0.15f + 0.125f + centre));
    CHECK(Near(out[510], out[0]) && Near(out[511], out[1]));

    // An object's placement is locked after its PCM is set, until Advance.
    const std::uint32_t omni = 0;
    const Attribute ambi{8, 0, &omni, sizeof(omni)};
    CHECK(AudioOut2PortSetAttributes_nid_postfix(object, &ambi, 1) == 0);  // ignored while locked
    CHECK(AudioOut2ContextPush_nid_postfix(ctx, 1) == 0);
    out = LastGrain(ctx, grain);
    CHECK(Near(out[0], 0.3f + 0.125f + centre));  // the bed PCM persists until it is set again
    CHECK(AudioOut2ContextAdvance_nid_postfix(ctx) == 0);
    CHECK(AudioOut2PortSetAttributes_nid_postfix(object, &ambi, 1) == 0);
    CHECK(SetPcm(bed, nullptr) == 0);  // a null PCM pointer silences the bed
    CHECK(AudioOut2ContextPush_nid_postfix(ctx, 1) == 0);
    out = LastGrain(ctx, grain);
    CHECK(Near(out[0], 0.125f + 0.4f) && Near(out[1], 0.125f + 0.4f));  // W at unity on both sides

    // Sums past full scale are clamped.
    std::vector<float> hot(grain * 2, 3.0f);
    CHECK(SetPcm(bed, hot.data()) == 0);
    CHECK(AudioOut2ContextPush_nid_postfix(ctx, 1) == 0);
    out = LastGrain(ctx, grain);
    CHECK(out[0] == 1.0f && out[1] == 1.0f);
    CHECK(AudioOut2ContextDestroy_nid_postfix(ctx) == 0);
    CHECK(AudioOut2UserDestroy_nid_postfix(user) == 0);
}

TEST(audioout2_speaker_info_and_mastering) {
    SpeakerInfo info{};
    CHECK(AudioOut2GetSpeakerInfo_nid_postfix(nullptr, 0) == kInvalidParam);
    CHECK(AudioOut2GetSpeakerInfo_nid_postfix(&info, 0) == 0);
    CHECK(info.available_bits == 3 && info.angles[0] == -30 && info.angles[2] == 30);
    CHECK(AudioOut2MasteringInit_nid_postfix(0) == 0);
    const std::uint32_t header = 1;
    CHECK(AudioOut2MasteringSetParam_nid_postfix(nullptr, 0, 0) == kMasteringInvalidParam);
    CHECK(AudioOut2MasteringSetParam_nid_postfix(&header, 3, 0) == kMasteringInvalidParam);
    CHECK(AudioOut2MasteringSetParam_nid_postfix(&header, 0, 0) == 0);
    std::vector<std::uint32_t> states(256, 0xFFFFFFFFu);
    states[0] = 2;
    CHECK(AudioOut2MasteringGetState_nid_postfix(states.data(), 0, 0) == 0);
    CHECK(states[0] == 2 && states[4] == 0x01020001u && states[1] == 0);
    states[0] = 7;
    CHECK(AudioOut2MasteringGetState_nid_postfix(states.data(), 0, 0) == kMasteringInvalidStatesId);
    CHECK(AudioOut2MasteringGetState_nid_postfix(nullptr, 0, 0) == kMasteringInvalidParam);
    CHECK(AudioOut2MasteringTerm_nid_postfix() == 0);
}
