// PCM conversion shared by libSceAudioOut and libSceAudioOut2: guest S16/F32 frames of 1..12 channels,
// per-channel gain, folded to the stereo float stream the host output plays (the Mac's output is stereo;
// CoreAudio would otherwise drop channels 3+ instead of mixing them).
//
// Fold coefficients are AnyPS5's (core/libs/prx/libSceAudioOut/src/AudioOut2Port.cpp STEREO_FOLDS): front
// L/R at unity, centre and surrounds at -3 dB into their side, LFE dropped, 12-channel top pairs at -3 dB
// and the rear-top pair at -6 dB. Channel order is the SCE layout L R C LFE Ls Rs Lb Rb [Ltf Rtf Ltr Rtr].
#pragma once

#include <cstdint>

namespace rt::audio {

inline constexpr std::uint32_t kMaxPcmChannels = 12;

struct StereoFold {
    std::uint32_t channels;
    float left[kMaxPcmChannels];
    float right[kMaxPcmChannels];
};

// nullptr for a channel count without a stereo fold (only 1, 2, 6, 8 and 12 have one).
const StereoFold* StereoFoldFor(std::uint32_t channels);

// Adds `frames` frames of `src` (interleaved, `channels` per frame, S16 when int16 else F32) to out
// (interleaved stereo float). order[c], if given, is the source channel feeding canonical channel c (the
// "STD" 8-channel layout); gains[c] is the linear gain of canonical channel c (nullptr = unity).
void MixToStereo(const void* src, bool int16, const StereoFold& fold, const std::uint8_t* order,
                 const float* gains, std::uint32_t frames, float* out);

// Clamps a mixed buffer to [-1, 1] (the device clips harder than a clamp; NaN becomes 0).
void ClampStereo(float* samples, std::uint32_t count);

// PX-AUDIO-MASTER: lookahead peak limiter for the final stereo mix. The PS5 runs a system mastering
// compressor/limiter after the port mix (sceAudioOut2Mastering*); without it, stacked effects (orb
// pickups, explosions) sum past full scale and ClampStereo turns the overload into hard distortion.
// The delay line also gives the envelope time to duck before the peak reaches the output.
// APS5_AUDIO_LIMITER=0 restores the bare clamp.
struct StereoLimiter {
    static constexpr std::uint32_t kWindow = 97;  // 2 ms at 48 kHz, one extra so the peak survives its own delay
    static constexpr float kThreshold = 0.95f;    // about -0.45 dBFS
    float delay[2 * kWindow] = {};
    float peak[kWindow] = {};
    std::uint32_t pos = 0;
    float gain = 1.0f;
    // Limits `frames` interleaved stereo frames in place. `sample_rate` sets the envelope times.
    void Process(float* interleaved, std::uint32_t frames, std::uint32_t sample_rate);
};

// Source order of the SCE "STD" 8-channel layout (AnyPS5 STD_8CH_MAP): canonical Ls/Rs come from source
// channels 6/7 and Lb/Rb from 4/5.
inline constexpr std::uint8_t kStd8ChOrder[8] = {0, 1, 2, 3, 6, 7, 4, 5};

}  // namespace rt::audio
