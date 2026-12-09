#include "prx/libSceAudioOut/PcmMix.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace rt::audio {

namespace {

constexpr float F = 0.70710678f;
constexpr float FF = F * F;

constexpr StereoFold kFolds[] = {
    {1, {1.0f}, {1.0f}},
    {2, {1.0f, 0.0f}, {0.0f, 1.0f}},
    {6, {1.0f, 0.0f, F, 0.0f, F, 0.0f}, {0.0f, 1.0f, F, 0.0f, 0.0f, F}},
    {8, {1.0f, 0.0f, F, 0.0f, F, 0.0f, F, 0.0f}, {0.0f, 1.0f, F, 0.0f, 0.0f, F, 0.0f, F}},
    {12, {1.0f, 0.0f, F, 0.0f, F, 0.0f, F, 0.0f, F, 0.0f, FF, 0.0f}, {0.0f, 1.0f, F, 0.0f, 0.0f, F, 0.0f, F, 0.0f, F, 0.0f, FF}},
};

}  // namespace

const StereoFold* StereoFoldFor(std::uint32_t channels) {
    const auto* found = std::find_if(std::begin(kFolds), std::end(kFolds), [&](const StereoFold& f) { return f.channels == channels; });
    return found == std::end(kFolds) ? nullptr : found;
}

void MixToStereo(const void* src, bool int16, const StereoFold& fold, const std::uint8_t* order,
                 const float* gains, std::uint32_t frames, float* out) {
    const std::uint32_t channels = fold.channels;
    float left_gain[kMaxPcmChannels];
    float right_gain[kMaxPcmChannels];
    std::uint32_t source[kMaxPcmChannels];
    for (std::uint32_t c = 0; c < channels; ++c) {
        const float g = gains != nullptr ? gains[c] : 1.0f;
        left_gain[c] = fold.left[c] * g;
        right_gain[c] = fold.right[c] * g;
        source[c] = order != nullptr ? order[c] : c;
    }
    const auto* s16 = static_cast<const std::int16_t*>(src);
    const auto* f32 = static_cast<const float*>(src);
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        const std::size_t base = static_cast<std::size_t>(frame) * channels;
        float l = 0.0f;
        float r = 0.0f;
        for (std::uint32_t c = 0; c < channels; ++c) {
            const float sample = int16 ? static_cast<float>(s16[base + source[c]]) * (1.0f / 32768.0f) : f32[base + source[c]];
            l += sample * left_gain[c];
            r += sample * right_gain[c];
        }
        out[2 * frame] += l;
        out[2 * frame + 1] += r;
    }
}

void ClampStereo(float* samples, std::uint32_t count) {
    for (std::uint32_t i = 0; i < count; ++i) {
        const float v = samples[i];
        samples[i] = std::isnan(v) ? 0.0f : std::clamp(v, -1.0f, 1.0f);
    }
}

void StereoLimiter::Process(float* interleaved, std::uint32_t frames, std::uint32_t sample_rate) {
    const float attack = 1.0f - std::exp(-1.0f / (static_cast<float>(sample_rate) * 0.00015f));  // 0.15 ms
    const float release = 1.0f - std::exp(-1.0f / (static_cast<float>(sample_rate) * 0.100f));    // 100 ms
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        float left = interleaved[2 * frame];
        float right = interleaved[2 * frame + 1];
        if (!std::isfinite(left)) left = 0.0f;
        if (!std::isfinite(right)) right = 0.0f;
        peak[pos] = std::max(std::fabs(left), std::fabs(right));
        float loudest = 0.0f;
        for (const float p : peak) loudest = std::max(loudest, p);
        const float target = loudest > kThreshold ? kThreshold / loudest : 1.0f;
        gain += (target - gain) * (target < gain ? attack : release);
        const float out_left = delay[2 * pos];
        const float out_right = delay[2 * pos + 1];
        delay[2 * pos] = left;
        delay[2 * pos + 1] = right;
        interleaved[2 * frame] = out_left * gain;
        interleaved[2 * frame + 1] = out_right * gain;
        pos = pos + 1 == kWindow ? 0 : pos + 1;
    }
}

}  // namespace rt::audio
