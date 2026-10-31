// Linux (test host) implementation of the AudioSink::Device hooks: a null sink with real timing. The
// sandbox has no sound device, and the unit tests need the exact pacing the Mac device gives, so the
// device is the clock-driven consumer (platform/common/audio_stream.cpp) under its own name.
#include "../common/audio_internal.hpp"

namespace rt::platform {

Status AudioHostDeviceStart(AudioStream* stream) {
    stream->backend = "null-timing";
    return AudioStreamStartTiming(stream);
}

void AudioHostDeviceStop(AudioStream* stream) { AudioStreamStopTiming(stream); }

}  // namespace rt::platform
