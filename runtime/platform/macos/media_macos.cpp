// macOS implementation of platform/media.hpp:
//   audio  AudioToolbox AudioConverter (MP3 '.mp3', AAC 'aac '/'aach', Opus 'opus') -> interleaved float32
//   video  VideoToolbox VTDecompressionSession (H.264, HEVC; hardware on Apple silicon) -> NV12 ('420v')
//
// The frameworks are loaded with dlopen and the few C entry points, structs and constants used here are
// declared below with the layouts of the macOS SDK headers (AudioToolbox/AudioConverter.h,
// CoreAudioTypes.h, CoreAudioBaseTypes.h, CoreMedia/CMTime.h, CMSampleBuffer.h, CMBlockBuffer.h,
// CMFormatDescription.h, CoreVideo/CVPixelBuffer.h, VideoToolbox/VTDecompressionSession.h,
// CoreFoundation/CFDictionary.h, CFNumber.h): the zig cross build has no Apple SDK (same pattern as
// audio_macos.cpp), and the runtime then has no link-time dependency on these frameworks.
//
// This file is compiled (-Werror) in the sandbox but runs only on the Mac (item R-3: the macOS test binary).
#include <dlfcn.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <type_traits>

#include "platform/media.hpp"

namespace rt::platform::media {

namespace {

// ---------------------------------------------------------------------------------------------------------
// SDK declarations
// ---------------------------------------------------------------------------------------------------------
using OSStatus = std::int32_t;
using CFTypeRef = const void*;
using CFAllocatorRef = const void*;
using CFStringRef = const void*;
using CFDictionaryRef = const void*;
using CFMutableDictionaryRef = void*;
using CFNumberRef = const void*;
using AudioConverterRef = void*;
using CMFormatDescriptionRef = const void*;
using CMBlockBufferRef = void*;
using CMSampleBufferRef = void*;
using CVImageBufferRef = void*;
using VTDecompressionSessionRef = void*;

constexpr std::uint32_t FourCc(const char (&s)[5]) {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(s[0])) << 24) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(s[1])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(s[2])) << 8) | static_cast<std::uint32_t>(static_cast<unsigned char>(s[3]));
}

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

struct AudioStreamPacketDescription {
    std::int64_t mStartOffset;
    std::uint32_t mVariableFramesInPacket;
    std::uint32_t mDataByteSize;
};
static_assert(sizeof(AudioStreamPacketDescription) == 16);

struct AudioBuffer {
    std::uint32_t mNumberChannels;
    std::uint32_t mDataByteSize;
    void* mData;
};

struct AudioBufferList {
    std::uint32_t mNumberBuffers;
    AudioBuffer mBuffers[1];
};

struct AudioChannelDescription {
    std::uint32_t mChannelLabel;
    std::uint32_t mChannelFlags;
    float mCoordinates[3];
};

struct AudioChannelLayout {
    std::uint32_t mChannelLayoutTag;
    std::uint32_t mChannelBitmap;
    std::uint32_t mNumberChannelDescriptions;
    AudioChannelDescription mChannelDescriptions[1];
};
static_assert(sizeof(AudioChannelLayout) == 32);

using AudioConverterComplexInputDataProc = OSStatus (*)(AudioConverterRef, std::uint32_t* ioNumberDataPackets, AudioBufferList* ioData,
                                                         AudioStreamPacketDescription** outDataPacketDescription, void* inUserData);

constexpr std::uint32_t kAudioFormatLinearPCM = FourCc("lpcm");
constexpr std::uint32_t kAudioFormatMPEGLayer3 = FourCc(".mp3");
constexpr std::uint32_t kAudioFormatMPEG4AAC = FourCc("aac ");
constexpr std::uint32_t kAudioFormatMPEG4AAC_HE = FourCc("aach");
constexpr std::uint32_t kAudioFormatMPEG4AAC_HE_V2 = FourCc("aacp");
constexpr std::uint32_t kAudioFormatOpus = FourCc("opus");
constexpr std::uint32_t kAudioFormatFlagIsFloat = 1u << 0;
constexpr std::uint32_t kAudioFormatFlagIsPacked = 1u << 3;
constexpr std::uint32_t kAudioConverterDecompressionMagicCookie = FourCc("dmgc");
constexpr std::uint32_t kAudioConverterOutputChannelLayout = FourCc("ocl ");
// AudioChannelLayoutTags in WAVE order: L R C LFE Ls Rs (MPEG_5_1_A), L R C LFE Ls Rs Rls Rrs (MPEG_7_1_C).
constexpr std::uint32_t kAudioChannelLayoutTag_MPEG_5_1_A = (121u << 16) | 6u;
constexpr std::uint32_t kAudioChannelLayoutTag_MPEG_7_1_C = (130u << 16) | 8u;
constexpr OSStatus kFeedExhausted = 0x6E6D6F72;  // 'nmor': our input proc has no packet left this call

struct CMTime {
    std::int64_t value;
    std::int32_t timescale;
    std::uint32_t flags;
    std::int64_t epoch;
};
static_assert(sizeof(CMTime) == 24);

struct CMSampleTimingInfo {
    CMTime duration;
    CMTime presentationTimeStamp;
    CMTime decodeTimeStamp;
};

constexpr std::uint32_t kCMTimeFlags_Valid = 1;
constexpr CMTime kInvalidTime{0, 0, 0, 0};

using VTDecompressionOutputCallback = void (*)(void* decompressionOutputRefCon, void* sourceFrameRefCon, OSStatus status,
                                               std::uint32_t infoFlags, CVImageBufferRef imageBuffer, CMTime presentationTimeStamp,
                                               CMTime presentationDuration);
struct VTDecompressionOutputCallbackRecord {
    VTDecompressionOutputCallback decompressionOutputCallback;
    void* decompressionOutputRefCon;
};

constexpr std::int32_t kCFNumberSInt32Type = 3;
constexpr std::uint64_t kCVPixelBufferLock_ReadOnly = 1;
constexpr std::uint32_t kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange = FourCc("420v");

// ---------------------------------------------------------------------------------------------------------
// Framework loading
// ---------------------------------------------------------------------------------------------------------
struct Frameworks {
    // AudioToolbox
    OSStatus (*AudioConverterNew)(const AudioStreamBasicDescription*, const AudioStreamBasicDescription*, AudioConverterRef*) = nullptr;
    OSStatus (*AudioConverterDispose)(AudioConverterRef) = nullptr;
    OSStatus (*AudioConverterReset)(AudioConverterRef) = nullptr;
    OSStatus (*AudioConverterSetProperty)(AudioConverterRef, std::uint32_t, std::uint32_t, const void*) = nullptr;
    OSStatus (*AudioConverterFillComplexBuffer)(AudioConverterRef, AudioConverterComplexInputDataProc, void*, std::uint32_t*, AudioBufferList*,
                                                AudioStreamPacketDescription*) = nullptr;
    bool audio = false;
    // CoreFoundation
    CFMutableDictionaryRef (*CFDictionaryCreateMutable)(CFAllocatorRef, long, const void*, const void*) = nullptr;
    void (*CFDictionarySetValue)(CFMutableDictionaryRef, const void*, const void*) = nullptr;
    CFNumberRef (*CFNumberCreate)(CFAllocatorRef, std::int32_t, const void*) = nullptr;
    void (*CFRelease)(CFTypeRef) = nullptr;
    const void* kCFTypeDictionaryKeyCallBacks = nullptr;    // data symbols: the address is the value we pass
    const void* kCFTypeDictionaryValueCallBacks = nullptr;
    const CFAllocatorRef* kCFAllocatorNull = nullptr;
    // CoreMedia
    OSStatus (*CMVideoFormatDescriptionCreateFromH264ParameterSets)(CFAllocatorRef, std::size_t, const std::uint8_t* const*, const std::size_t*, int,
                                                                    CMFormatDescriptionRef*) = nullptr;
    OSStatus (*CMVideoFormatDescriptionCreateFromHEVCParameterSets)(CFAllocatorRef, std::size_t, const std::uint8_t* const*, const std::size_t*, int,
                                                                    CFDictionaryRef, CMFormatDescriptionRef*) = nullptr;
    OSStatus (*CMBlockBufferCreateWithMemoryBlock)(CFAllocatorRef, void*, std::size_t, CFAllocatorRef, const void*, std::size_t, std::size_t,
                                                   std::uint32_t, CMBlockBufferRef*) = nullptr;
    OSStatus (*CMSampleBufferCreateReady)(CFAllocatorRef, CMBlockBufferRef, CMFormatDescriptionRef, long, long, const CMSampleTimingInfo*, long,
                                          const std::size_t*, CMSampleBufferRef*) = nullptr;
    // CoreVideo
    const CFStringRef* kCVPixelBufferPixelFormatTypeKey = nullptr;
    OSStatus (*CVPixelBufferLockBaseAddress)(CVImageBufferRef, std::uint64_t) = nullptr;
    OSStatus (*CVPixelBufferUnlockBaseAddress)(CVImageBufferRef, std::uint64_t) = nullptr;
    void* (*CVPixelBufferGetBaseAddressOfPlane)(CVImageBufferRef, std::size_t) = nullptr;
    std::size_t (*CVPixelBufferGetBytesPerRowOfPlane)(CVImageBufferRef, std::size_t) = nullptr;
    std::size_t (*CVPixelBufferGetWidth)(CVImageBufferRef) = nullptr;
    std::size_t (*CVPixelBufferGetHeight)(CVImageBufferRef) = nullptr;
    std::uint32_t (*CVPixelBufferGetPixelFormatType)(CVImageBufferRef) = nullptr;
    // VideoToolbox
    OSStatus (*VTDecompressionSessionCreate)(CFAllocatorRef, CMFormatDescriptionRef, CFDictionaryRef, CFDictionaryRef,
                                             const VTDecompressionOutputCallbackRecord*, VTDecompressionSessionRef*) = nullptr;
    OSStatus (*VTDecompressionSessionDecodeFrame)(VTDecompressionSessionRef, CMSampleBufferRef, std::uint32_t, void*, std::uint32_t*) = nullptr;
    OSStatus (*VTDecompressionSessionFinishDelayedFrames)(VTDecompressionSessionRef) = nullptr;
    OSStatus (*VTDecompressionSessionWaitForAsynchronousFrames)(VTDecompressionSessionRef) = nullptr;
    void (*VTDecompressionSessionInvalidate)(VTDecompressionSessionRef) = nullptr;
    bool video = false;
};

const Frameworks& Fw() {
    static const Frameworks fw = [] {
        Frameworks f;
        auto open = [](const char* name) {
            const std::string path = std::string("/System/Library/Frameworks/") + name + ".framework/" + name;
            return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        };
        void* at = open("AudioToolbox");
        void* cf = open("CoreFoundation");
        void* cm = open("CoreMedia");
        void* cv = open("CoreVideo");
        void* vt = open("VideoToolbox");
        bool ok = true;
        auto bind = [&ok](void* lib, auto& fn, const char* name) {
            fn = lib != nullptr ? reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name)) : nullptr;
            ok = ok && fn != nullptr;
        };
        bind(at, f.AudioConverterNew, "AudioConverterNew");
        bind(at, f.AudioConverterDispose, "AudioConverterDispose");
        bind(at, f.AudioConverterReset, "AudioConverterReset");
        bind(at, f.AudioConverterSetProperty, "AudioConverterSetProperty");
        bind(at, f.AudioConverterFillComplexBuffer, "AudioConverterFillComplexBuffer");
        f.audio = ok;
        ok = true;
        bind(cf, f.CFDictionaryCreateMutable, "CFDictionaryCreateMutable");
        bind(cf, f.CFDictionarySetValue, "CFDictionarySetValue");
        bind(cf, f.CFNumberCreate, "CFNumberCreate");
        bind(cf, f.CFRelease, "CFRelease");
        bind(cf, f.kCFTypeDictionaryKeyCallBacks, "kCFTypeDictionaryKeyCallBacks");
        bind(cf, f.kCFTypeDictionaryValueCallBacks, "kCFTypeDictionaryValueCallBacks");
        bind(cf, f.kCFAllocatorNull, "kCFAllocatorNull");
        bind(cm, f.CMVideoFormatDescriptionCreateFromH264ParameterSets, "CMVideoFormatDescriptionCreateFromH264ParameterSets");
        bind(cm, f.CMVideoFormatDescriptionCreateFromHEVCParameterSets, "CMVideoFormatDescriptionCreateFromHEVCParameterSets");
        bind(cm, f.CMBlockBufferCreateWithMemoryBlock, "CMBlockBufferCreateWithMemoryBlock");
        bind(cm, f.CMSampleBufferCreateReady, "CMSampleBufferCreateReady");
        bind(cv, f.kCVPixelBufferPixelFormatTypeKey, "kCVPixelBufferPixelFormatTypeKey");
        bind(cv, f.CVPixelBufferLockBaseAddress, "CVPixelBufferLockBaseAddress");
        bind(cv, f.CVPixelBufferUnlockBaseAddress, "CVPixelBufferUnlockBaseAddress");
        bind(cv, f.CVPixelBufferGetBaseAddressOfPlane, "CVPixelBufferGetBaseAddressOfPlane");
        bind(cv, f.CVPixelBufferGetBytesPerRowOfPlane, "CVPixelBufferGetBytesPerRowOfPlane");
        bind(cv, f.CVPixelBufferGetWidth, "CVPixelBufferGetWidth");
        bind(cv, f.CVPixelBufferGetHeight, "CVPixelBufferGetHeight");
        bind(cv, f.CVPixelBufferGetPixelFormatType, "CVPixelBufferGetPixelFormatType");
        bind(vt, f.VTDecompressionSessionCreate, "VTDecompressionSessionCreate");
        bind(vt, f.VTDecompressionSessionDecodeFrame, "VTDecompressionSessionDecodeFrame");
        bind(vt, f.VTDecompressionSessionFinishDelayedFrames, "VTDecompressionSessionFinishDelayedFrames");
        bind(vt, f.VTDecompressionSessionWaitForAsynchronousFrames, "VTDecompressionSessionWaitForAsynchronousFrames");
        bind(vt, f.VTDecompressionSessionInvalidate, "VTDecompressionSessionInvalidate");
        f.video = ok;
        return f;
    }();
    return fw;
}

// ---------------------------------------------------------------------------------------------------------
// Audio
// ---------------------------------------------------------------------------------------------------------

// Samples per channel of an Opus packet from its TOC byte (RFC 6716 3.1).
std::uint32_t OpusPacketSamples(const std::uint8_t* packet, std::size_t size) {
    if (size < 1) return 0;
    const std::uint32_t config = packet[0] >> 3;
    std::uint32_t frame = 0;
    static constexpr std::uint32_t silk[4] = {480, 960, 1920, 2880};  // 10, 20, 40, 60 ms at 48 kHz
    if (config < 12) frame = silk[config & 3u];
    else if (config < 16) frame = (config & 1u) == 0 ? 480 : 960;
    else frame = 120u << (config & 3u);
    std::uint32_t frames = 1;
    if ((packet[0] & 3u) == 1 || (packet[0] & 3u) == 2) frames = 2;
    if ((packet[0] & 3u) == 3) {
        if (size < 2) return 0;
        frames = packet[1] & 0x3Fu;
    }
    return frames * frame;
}

struct Mp3Header {
    std::uint32_t sample_rate;
    std::uint32_t channels;
    std::uint32_t samples;
};

bool ParseMp3(const std::uint8_t* d, std::size_t size, Mp3Header* out) {
    if (size < 4 || d[0] != 0xFF || (d[1] & 0xE0u) != 0xE0u || ((d[1] >> 1) & 3u) != 1u) return false;  // sync, layer III
    const std::uint32_t version = (d[1] >> 3) & 3u;  // 3 MPEG-1, 2 MPEG-2, 0 MPEG-2.5
    const std::uint32_t rateIndex = (d[2] >> 2) & 3u;
    if (version == 1 || rateIndex == 3) return false;
    static constexpr std::uint32_t base[3] = {44100, 48000, 32000};
    out->sample_rate = version == 3 ? base[rateIndex] : version == 2 ? base[rateIndex] / 2 : base[rateIndex] / 4;
    out->channels = ((d[3] >> 6) & 3u) == 3 ? 1 : 2;
    out->samples = version == 3 ? 1152 : 576;
    return true;
}

class ToolboxAudio final : public AudioDecoder {
public:
    explicit ToolboxAudio(const AudioDecoderConfig& c) : config(c) {}
    ~ToolboxAudio() override { Close(); }

    Status Open() {
        if (config.codec == AudioCodec::Aac && !config.config.empty()) return Configure(config.config);
        if (config.codec == AudioCodec::Opus) {
            if (config.channels < 1 || config.channels > 8 || (config.channels > 2 && config.config.empty())) return Status::Fail(Err::Invalid);
            AudioStreamBasicDescription in{};
            in.mSampleRate = 48000;
            in.mFormatID = kAudioFormatOpus;
            in.mChannelsPerFrame = config.channels;
            return Create(in, config.config);
        }
        return Status::Ok();  // MP3 and ADTS AAC configure from the first frame's header
    }

    Status Decode(const std::uint8_t* data, std::size_t size, std::vector<AudioFrame>& out) override {
        if (data == nullptr || size == 0) return Status::Fail(Err::Invalid);
        std::uint32_t variableFrames = 0;
        if (config.codec == AudioCodec::Mp3) {
            Mp3Header header{};
            if (!ParseMp3(data, size, &header)) return Status::Fail(Err::Invalid);
            if (converter == nullptr || header.sample_rate != input.mSampleRate || header.channels != input.mChannelsPerFrame) {
                AudioStreamBasicDescription in{};
                in.mSampleRate = header.sample_rate;
                in.mFormatID = kAudioFormatMPEGLayer3;
                in.mFramesPerPacket = header.samples;
                in.mChannelsPerFrame = header.channels;
                if (const Status status = Create(in, {}); !status) return status;
            }
        } else if (config.codec == AudioCodec::Aac && config.config.empty()) {
            AdtsHeader adts{};
            if (!ParseAdts(data, size, &adts) || adts.frame_bytes > size || adts.raw_blocks != 0) return Status::Fail(Err::Invalid);
            const auto asc = AacAudioSpecificConfig(adts.object_type, adts.frequency_index, adts.channel_config);
            if (converter == nullptr || asc != currentAsc) {
                if (const Status status = Configure(asc); !status) return status;
            }
            data += adts.header_bytes;
            size = adts.frame_bytes - adts.header_bytes;
        } else if (config.codec == AudioCodec::Opus) {
            variableFrames = OpusPacketSamples(data, size);
            if (variableFrames == 0) return Status::Fail(Err::Invalid);
        }
        if (converter == nullptr) return Status::Fail(Err::Invalid);
        return Run(data, size, variableFrames, out);
    }

    void Reset() override {
        if (converter != nullptr) Fw().AudioConverterReset(converter);
    }

private:
    struct Feed {
        const std::uint8_t* data;
        std::uint32_t size;
        std::uint32_t channels;
        std::uint32_t variableFrames;
        bool given;
        AudioStreamPacketDescription description;
    };

    static OSStatus Input(AudioConverterRef, std::uint32_t* packets, AudioBufferList* io, AudioStreamPacketDescription** descriptions, void* user) {
        auto* feed = static_cast<Feed*>(user);
        if (feed->given) {
            *packets = 0;
            return kFeedExhausted;
        }
        io->mNumberBuffers = 1;
        io->mBuffers[0].mNumberChannels = feed->channels;
        io->mBuffers[0].mDataByteSize = feed->size;
        io->mBuffers[0].mData = const_cast<std::uint8_t*>(feed->data);
        feed->description = {0, feed->variableFrames, feed->size};
        if (descriptions != nullptr) *descriptions = &feed->description;
        *packets = 1;
        feed->given = true;
        return 0;
    }

    Status Run(const std::uint8_t* data, std::size_t size, std::uint32_t variableFrames, std::vector<AudioFrame>& out) {
        const Frameworks& fw = Fw();
        Feed feed{data, static_cast<std::uint32_t>(size), input.mChannelsPerFrame, variableFrames, false, {}};
        const std::uint32_t channels = outputFormat.mChannelsPerFrame;
        for (;;) {
            constexpr std::uint32_t capacity = 8192;
            std::vector<float> pcm(std::size_t{capacity} * channels);
            AudioBufferList list{};
            list.mNumberBuffers = 1;
            list.mBuffers[0].mNumberChannels = channels;
            list.mBuffers[0].mDataByteSize = static_cast<std::uint32_t>(pcm.size() * sizeof(float));
            list.mBuffers[0].mData = pcm.data();
            std::uint32_t frames = capacity;
            const OSStatus status = fw.AudioConverterFillComplexBuffer(converter, &ToolboxAudio::Input, &feed, &frames, &list, nullptr);
            if (frames > 0) {
                AudioFrame frame;
                frame.sample_rate = static_cast<std::uint32_t>(outputFormat.mSampleRate);
                frame.channels = channels;
                frame.frames = frames;
                frame.aac_object_type = config.codec == AudioCodec::Aac ? static_cast<std::int32_t>(objectType) : 0;
                pcm.resize(std::size_t{frames} * channels);
                frame.pcm = std::move(pcm);
                out.push_back(std::move(frame));
            }
            if (status == kFeedExhausted || (status == 0 && frames == 0)) return Status::Ok();
            if (status != 0) {
                fw.AudioConverterReset(converter);
                return Status::Fail(Err::Invalid, status);
            }
        }
    }

    // AAC: the converter input format follows the AudioSpecificConfig (object type, rate, channels).
    Status Configure(const std::vector<std::uint8_t>& asc) {
        if (asc.size() < 2) return Status::Fail(Err::Invalid);
        objectType = asc[0] >> 3;
        const std::uint32_t frequencyIndex = ((asc[0] & 7u) << 1) | (asc[1] >> 7);
        const std::uint32_t channelConfig = (asc[1] >> 3) & 0xFu;
        const std::uint32_t rate = AacSampleRate(frequencyIndex);
        if (objectType == 31 || rate == 0 || channelConfig == 0 || channelConfig > 7) return Status::Fail(Err::Invalid);
        AudioStreamBasicDescription in{};
        // Explicitly signalled SBR/PS (object type 5/29) needs the HE decoders; their output rate is the
        // extension rate (twice the core rate).
        in.mFormatID = objectType == 5 ? kAudioFormatMPEG4AAC_HE : objectType == 29 ? kAudioFormatMPEG4AAC_HE_V2 : kAudioFormatMPEG4AAC;
        in.mSampleRate = objectType == 5 || objectType == 29 ? rate * 2.0 : rate;
        in.mFramesPerPacket = objectType == 5 || objectType == 29 ? 2048 : 1024;
        in.mChannelsPerFrame = channelConfig == 7 ? 8 : channelConfig;
        currentAsc = asc;
        return Create(in, AacEsdsCookie(asc));
    }

    Status Create(const AudioStreamBasicDescription& in, const std::vector<std::uint8_t>& cookie) {
        const Frameworks& fw = Fw();
        Close();
        input = in;
        outputFormat = {};
        outputFormat.mSampleRate = in.mSampleRate;
        outputFormat.mFormatID = kAudioFormatLinearPCM;
        outputFormat.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
        outputFormat.mChannelsPerFrame = in.mChannelsPerFrame;
        outputFormat.mBytesPerFrame = 4 * in.mChannelsPerFrame;
        outputFormat.mBytesPerPacket = outputFormat.mBytesPerFrame;
        outputFormat.mFramesPerPacket = 1;
        outputFormat.mBitsPerChannel = 32;
        if (const OSStatus status = fw.AudioConverterNew(&input, &outputFormat, &converter); status != 0) {
            converter = nullptr;
            return Status::Fail(Err::Unsupported, status);
        }
        if (!cookie.empty()) {
            if (const OSStatus status = fw.AudioConverterSetProperty(converter, kAudioConverterDecompressionMagicCookie,
                                                                     static_cast<std::uint32_t>(cookie.size()), cookie.data());
                status != 0) {
                Close();
                return Status::Fail(Err::Invalid, status);
            }
        }
        if (in.mChannelsPerFrame == 6 || in.mChannelsPerFrame == 8) {
            AudioChannelLayout layout{};
            layout.mChannelLayoutTag = in.mChannelsPerFrame == 6 ? kAudioChannelLayoutTag_MPEG_5_1_A : kAudioChannelLayoutTag_MPEG_7_1_C;
            if (const OSStatus status = fw.AudioConverterSetProperty(converter, kAudioConverterOutputChannelLayout, sizeof(layout), &layout); status != 0) {
                Close();
                return Status::Fail(Err::Unsupported, status);
            }
        }
        return Status::Ok();
    }

    void Close() {
        if (converter != nullptr) Fw().AudioConverterDispose(converter);
        converter = nullptr;
    }

    AudioDecoderConfig config;
    AudioConverterRef converter = nullptr;
    AudioStreamBasicDescription input{};
    AudioStreamBasicDescription outputFormat{};
    std::vector<std::uint8_t> currentAsc;
    std::uint32_t objectType = 0;
};

// ---------------------------------------------------------------------------------------------------------
// Video
// ---------------------------------------------------------------------------------------------------------

class ToolboxVideo final : public VideoDecoder {
public:
    ~ToolboxVideo() override {
        const Frameworks& fw = Fw();
        if (session != nullptr) {
            fw.VTDecompressionSessionWaitForAsynchronousFrames(session);
            fw.VTDecompressionSessionInvalidate(session);
            fw.CFRelease(session);
        }
        if (format != nullptr) fw.CFRelease(format);
    }

    Status Open(const VideoDecoderConfig& config) {
        const Frameworks& fw = Fw();
        ParameterSets sets;
        const bool h264 = config.codec == VideoCodec::H264;
        if (!(h264 ? ParseAvcC(config.extradata.data(), config.extradata.size(), &sets)
                   : ParseHvcC(config.extradata.data(), config.extradata.size(), &sets)))
            return Status::Fail(Err::Invalid);
        nalLengthSize = sets.nal_length_size;
        std::vector<const std::uint8_t*> pointers;
        std::vector<std::size_t> sizes;
        for (const auto& nal : sets.nal_units) {
            pointers.push_back(nal.data());
            sizes.push_back(nal.size());
        }
        const OSStatus described =
            h264 ? fw.CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, pointers.size(), pointers.data(), sizes.data(),
                                                                          static_cast<int>(nalLengthSize), &format)
                 : fw.CMVideoFormatDescriptionCreateFromHEVCParameterSets(nullptr, pointers.size(), pointers.data(), sizes.data(),
                                                                          static_cast<int>(nalLengthSize), nullptr, &format);
        if (described != 0) return Status::Fail(Err::Invalid, described);
        CFMutableDictionaryRef attributes = fw.CFDictionaryCreateMutable(nullptr, 1, fw.kCFTypeDictionaryKeyCallBacks, fw.kCFTypeDictionaryValueCallBacks);
        const std::int32_t pixelFormat = static_cast<std::int32_t>(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        CFNumberRef number = fw.CFNumberCreate(nullptr, kCFNumberSInt32Type, &pixelFormat);
        fw.CFDictionarySetValue(attributes, *fw.kCVPixelBufferPixelFormatTypeKey, number);
        fw.CFRelease(number);
        const VTDecompressionOutputCallbackRecord callback{&ToolboxVideo::Output, this};
        const OSStatus created = fw.VTDecompressionSessionCreate(nullptr, format, nullptr, attributes, &callback, &session);
        fw.CFRelease(attributes);
        if (created != 0) {
            session = nullptr;
            return Status::Fail(Err::Unsupported, created);
        }
        return Status::Ok();
    }

    Status Decode(const std::uint8_t* data, std::size_t size, std::int64_t pts, std::vector<VideoFrame>& out) override {
        const Frameworks& fw = Fw();
        if (data == nullptr || size == 0) return Status::Fail(Err::Invalid);
        // The block buffer wraps our copy without taking ownership (kCFAllocatorNull); the decode is synchronous
        // (no kVTDecodeFrame_EnableAsynchronousDecompression), so the copy outlives it.
        sample.assign(data, data + size);
        CMBlockBufferRef block = nullptr;
        OSStatus status = fw.CMBlockBufferCreateWithMemoryBlock(nullptr, sample.data(), sample.size(), *fw.kCFAllocatorNull, nullptr, 0, sample.size(), 0, &block);
        if (status != 0) return Status::Fail(Err::NoMemory, status);
        CMSampleTimingInfo timing{kInvalidTime, CMTime{pts, 1, kCMTimeFlags_Valid, 0}, kInvalidTime};
        const std::size_t sampleSize = sample.size();
        CMSampleBufferRef buffer = nullptr;
        status = fw.CMSampleBufferCreateReady(nullptr, block, format, 1, 1, &timing, 1, &sampleSize, &buffer);
        fw.CFRelease(block);
        if (status != 0) return Status::Fail(Err::NoMemory, status);
        callbackFailed = false;
        std::uint32_t info = 0;
        status = fw.VTDecompressionSessionDecodeFrame(session, buffer, 0, nullptr, &info);
        fw.CFRelease(buffer);
        Emit(out, false);
        if (status != 0 || callbackFailed) return Status::Fail(Err::Invalid, status);
        return Status::Ok();
    }

    Status Drain(std::vector<VideoFrame>& out) override {
        const Frameworks& fw = Fw();
        fw.VTDecompressionSessionFinishDelayedFrames(session);
        fw.VTDecompressionSessionWaitForAsynchronousFrames(session);
        Emit(out, true);
        return Status::Ok();
    }

    void Flush() override {
        const Frameworks& fw = Fw();
        fw.VTDecompressionSessionFinishDelayedFrames(session);
        fw.VTDecompressionSessionWaitForAsynchronousFrames(session);
        held.clear();
    }

private:
    // VideoToolbox outputs pictures in decode order; they are held here and released in presentation order
    // once more than kReorderDepth pictures are waiting (deeper than the reorder depth of the B-frame
    // structures H.264/HEVC encoders emit for playback content), or all at Drain.
    static constexpr std::size_t kReorderDepth = 4;

    static void Output(void* refcon, void*, OSStatus status, std::uint32_t, CVImageBufferRef image, CMTime pts, CMTime) {
        auto* self = static_cast<ToolboxVideo*>(refcon);
        if (status != 0 || image == nullptr) {
            self->callbackFailed = status != 0;
            return;  // a dropped frame (status 0, no image) is not an error
        }
        const Frameworks& fw = Fw();
        if (fw.CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
            fw.CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != 0) {
            self->callbackFailed = true;
            return;
        }
        VideoFrame frame;
        frame.pts = pts.value;
        frame.width = static_cast<std::uint32_t>(fw.CVPixelBufferGetWidth(image));
        frame.height = static_cast<std::uint32_t>(fw.CVPixelBufferGetHeight(image));
        frame.full_range = false;  // '420v' output: VideoToolbox converts full-range streams to video range
        const std::size_t lumaPitch = frame.width;
        const std::size_t chromaPitch = (frame.width + 1u) & ~1u;
        const std::size_t chromaRows = (frame.height + 1u) / 2u;
        frame.nv12.resize(lumaPitch * frame.height + chromaPitch * chromaRows);
        const auto* luma = static_cast<const std::uint8_t*>(fw.CVPixelBufferGetBaseAddressOfPlane(image, 0));
        const auto* chroma = static_cast<const std::uint8_t*>(fw.CVPixelBufferGetBaseAddressOfPlane(image, 1));
        const std::size_t lumaStride = fw.CVPixelBufferGetBytesPerRowOfPlane(image, 0);
        const std::size_t chromaStride = fw.CVPixelBufferGetBytesPerRowOfPlane(image, 1);
        for (std::size_t row = 0; row < frame.height; ++row) std::memcpy(frame.nv12.data() + row * lumaPitch, luma + row * lumaStride, lumaPitch);
        std::uint8_t* chromaOut = frame.nv12.data() + lumaPitch * frame.height;
        for (std::size_t row = 0; row < chromaRows; ++row) std::memcpy(chromaOut + row * chromaPitch, chroma + row * chromaStride, chromaPitch);
        fw.CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        const auto at = std::upper_bound(self->held.begin(), self->held.end(), frame.pts, [](std::int64_t value, const VideoFrame& f) { return value < f.pts; });
        self->held.insert(at, std::move(frame));
    }

    void Emit(std::vector<VideoFrame>& out, bool all) {
        while (!held.empty() && (all || held.size() > kReorderDepth)) {
            out.push_back(std::move(held.front()));
            held.pop_front();
        }
    }

    CMFormatDescriptionRef format = nullptr;
    VTDecompressionSessionRef session = nullptr;
    std::uint32_t nalLengthSize = 4;
    std::vector<std::uint8_t> sample;
    std::deque<VideoFrame> held;
    bool callbackFailed = false;
};

}  // namespace

Status CreateAudioDecoder(const AudioDecoderConfig& config, std::unique_ptr<AudioDecoder>* out) {
    if (out == nullptr || config.channels > 8) return Status::Fail(Err::Invalid);
    if (!Fw().audio) return Status::Fail(Err::Unsupported);
    auto decoder = std::make_unique<ToolboxAudio>(config);
    if (const Status status = decoder->Open(); !status) return status;
    *out = std::move(decoder);
    return Status::Ok();
}

Status CreateVideoDecoder(const VideoDecoderConfig& config, std::unique_ptr<VideoDecoder>* out) {
    if (out == nullptr || config.extradata.empty()) return Status::Fail(Err::Invalid);
    if (!Fw().video) return Status::Fail(Err::Unsupported);
    auto decoder = std::make_unique<ToolboxVideo>();
    if (const Status status = decoder->Open(config); !status) return status;
    *out = std::move(decoder);
    return Status::Ok();
}

}  // namespace rt::platform::media
