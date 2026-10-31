// macOS implementation of the AudioSink::Device hooks: the default output AudioUnit (AUHAL,
// kAudioUnitSubType_DefaultOutput), which follows the user's selected output device and converts our
// interleaved float stream (any rate, 1..8 channels) to the device format itself.
//
// AudioToolbox is loaded with dlopen and its few entry points declared here (layouts and constants from
// the macOS SDK headers AudioToolbox/AudioComponent.h, AudioUnitProperties.h, CoreAudioTypes.h): the
// cross build (zig, no Apple SDK) cannot link -framework AudioToolbox, and the runtime then has no
// link-time dependency on it. The render callback runs on the HAL's real-time thread and only does the
// lock-free ring read (AudioStreamConsume).
#include <dlfcn.h>

#include <cstdint>
#include <type_traits>

#include "../common/audio_internal.hpp"

namespace rt::platform {

namespace {

using OSStatus = std::int32_t;
using OSType = std::uint32_t;
using AudioComponent = void*;
using AudioUnit = void*;

struct AudioComponentDescription {
    OSType componentType;
    OSType componentSubType;
    OSType componentManufacturer;
    std::uint32_t componentFlags;
    std::uint32_t componentFlagsMask;
};

struct AudioStreamBasicDescription {
    double mSampleRate;
    std::uint32_t mFormatID;
    std::uint32_t mFormatFlags;
    std::uint32_t mBytesPerPacket;
    std::uint32_t mFramesPerPacket;
    std::uint32_t mBytesPerFrame;
    std::uint32_t mChannelsPerFrame;
    std::uint32_t mBitsPerChannel;
    std::uint32_t mReserved;
};
static_assert(sizeof(AudioStreamBasicDescription) == 40);

struct AudioBuffer {
    std::uint32_t mNumberChannels;
    std::uint32_t mDataByteSize;
    void* mData;
};

struct AudioBufferList {
    std::uint32_t mNumberBuffers;
    AudioBuffer mBuffers[1];
};

using AURenderCallback = OSStatus (*)(void* refcon, std::uint32_t* action_flags, const void* timestamp,
                                      std::uint32_t bus, std::uint32_t frames, AudioBufferList* data);

struct AURenderCallbackStruct {
    AURenderCallback inputProc;
    void* inputProcRefCon;
};

constexpr OSType FourCc(const char (&s)[5]) {
    return (static_cast<OSType>(static_cast<unsigned char>(s[0])) << 24) |
           (static_cast<OSType>(static_cast<unsigned char>(s[1])) << 16) |
           (static_cast<OSType>(static_cast<unsigned char>(s[2])) << 8) | static_cast<OSType>(static_cast<unsigned char>(s[3]));
}

constexpr OSType kAudioUnitType_Output = FourCc("auou");
constexpr OSType kAudioUnitSubType_DefaultOutput = FourCc("def ");
constexpr OSType kAudioUnitManufacturer_Apple = FourCc("appl");
constexpr std::uint32_t kAudioFormatLinearPCM = FourCc("lpcm");
constexpr std::uint32_t kAudioFormatFlagIsFloat = 1u << 0;
constexpr std::uint32_t kAudioFormatFlagIsPacked = 1u << 3;
constexpr std::uint32_t kAudioUnitProperty_StreamFormat = 8;
constexpr std::uint32_t kAudioUnitProperty_SetRenderCallback = 23;
constexpr std::uint32_t kAudioUnitScope_Input = 1;
constexpr std::uint32_t kAudioUnitRenderAction_OutputIsSilence = 1u << 4;

struct AudioToolbox {
    AudioComponent (*FindNext)(AudioComponent, const AudioComponentDescription*) = nullptr;
    OSStatus (*InstanceNew)(AudioComponent, AudioUnit*) = nullptr;
    OSStatus (*InstanceDispose)(AudioUnit) = nullptr;
    OSStatus (*SetProperty)(AudioUnit, std::uint32_t, std::uint32_t, std::uint32_t, const void*, std::uint32_t) = nullptr;
    OSStatus (*Initialize)(AudioUnit) = nullptr;
    OSStatus (*Uninitialize)(AudioUnit) = nullptr;
    OSStatus (*Start)(AudioUnit) = nullptr;
    OSStatus (*Stop)(AudioUnit) = nullptr;
    bool ok = false;
};

const AudioToolbox& Toolbox() {
    static const AudioToolbox toolbox = [] {
        AudioToolbox t;
        void* lib = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_NOW | RTLD_LOCAL);
        if (lib == nullptr) return t;
        bool all = true;
        auto bind = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            all = all && fn != nullptr;
        };
        bind(t.FindNext, "AudioComponentFindNext");
        bind(t.InstanceNew, "AudioComponentInstanceNew");
        bind(t.InstanceDispose, "AudioComponentInstanceDispose");
        bind(t.SetProperty, "AudioUnitSetProperty");
        bind(t.Initialize, "AudioUnitInitialize");
        bind(t.Uninitialize, "AudioUnitUninitialize");
        bind(t.Start, "AudioOutputUnitStart");
        bind(t.Stop, "AudioOutputUnitStop");
        t.ok = all;
        return t;
    }();
    return toolbox;
}

OSStatus Render(void* refcon, std::uint32_t* action_flags, const void*, std::uint32_t, std::uint32_t frames, AudioBufferList* data) {
    auto* stream = static_cast<AudioStream*>(refcon);
    if (data == nullptr || data->mNumberBuffers == 0 || data->mBuffers[0].mData == nullptr) return 0;
    const std::uint32_t frame_bytes = stream->config.channels * static_cast<std::uint32_t>(sizeof(float));
    const std::uint32_t room = data->mBuffers[0].mDataByteSize / frame_bytes;
    const std::uint32_t count = frames < room ? frames : room;
    const auto before = stream->underrun_frames.load(std::memory_order_relaxed);
    AudioStreamConsume(stream, static_cast<float*>(data->mBuffers[0].mData), count);
    if (action_flags != nullptr && stream->underrun_frames.load(std::memory_order_relaxed) - before == count) {
        *action_flags |= kAudioUnitRenderAction_OutputIsSilence;
    }
    return 0;
}

}  // namespace

Status AudioHostDeviceStart(AudioStream* stream) {
    const AudioToolbox& at = Toolbox();
    if (!at.ok) return Status::Fail(Err::Os, -1);
    const AudioComponentDescription description{kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput,
                                                kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponent component = at.FindNext(nullptr, &description);
    if (component == nullptr) return Status::Fail(Err::Os, -1);
    AudioUnit unit = nullptr;
    OSStatus status = at.InstanceNew(component, &unit);
    if (status != 0 || unit == nullptr) return Status::Fail(Err::Os, status);
    const std::uint32_t channels = stream->config.channels;
    const AudioStreamBasicDescription format{static_cast<double>(stream->config.sample_rate),
                                             kAudioFormatLinearPCM,
                                             kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
                                             channels * 4u, 1u, channels * 4u, channels, 32u, 0u};
    const AURenderCallbackStruct callback{Render, stream};
    status = at.SetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format, sizeof(format));
    if (status == 0) status = at.SetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback, sizeof(callback));
    if (status == 0) status = at.Initialize(unit);
    if (status == 0) {
        status = at.Start(unit);
        if (status != 0) at.Uninitialize(unit);
    }
    if (status != 0) {
        at.InstanceDispose(unit);
        return Status::Fail(Err::Os, status);
    }
    stream->device = unit;
    stream->backend = "coreaudio-auhal";
    return Status::Ok();
}

void AudioHostDeviceStop(AudioStream* stream) {
    if (stream->device == nullptr) return;
    const AudioToolbox& at = Toolbox();
    // AudioOutputUnitStop returns after the render callback has finished, so the ring can be freed after.
    at.Stop(stream->device);
    at.Uninitialize(stream->device);
    at.InstanceDispose(stream->device);
    stream->device = nullptr;
}

}  // namespace rt::platform
