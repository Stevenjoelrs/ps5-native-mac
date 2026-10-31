// libSceAjm: the PS5 audio job manager (ATRAC9, MP3, MPEG-4 AAC, Opus decode in batches).
//
// Ported from AnyPS5 core/libs/prx/libSceAjm.native/src/Ajm.cpp (GPL-2.0, commit 5507642). Port changes:
//  * MP3 / AAC / Opus decode on the host codecs through platform/media.hpp (AudioToolbox AudioConverter on the
//    Mac, FFmpeg only in the Linux test build) instead of linking FFmpeg; the batch/sideband/gapless/resampler
//    logic is AnyPS5's. ATRAC9 stays on LibAtrac9 (third_party/LibAtrac9), as in AnyPS5.
//  * An AAC access unit may come back from the host decoder as several pieces or none (decoder delay); they
//    are emitted in order (AnyPS5 treated more than one FFmpeg frame per unit as an error).
//  * sceAjmStrError is implemented (AnyPS5 aborted): the SCE_AJM_ERROR_* names (codes as in shadPS4
//    src/core/libraries/ajm/ajm_error.h).
//  * Exports are published under their NIDs (APS5_EXPORT).
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include "third_party/LibAtrac9/src/libatrac9.h"
#include "platform/media.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include <span>

// The batch buffer and its job records are private to this library: the guest only reserves the
// memory and reads the "used bytes" field of AjmBatchInfo. Sideband results written back to guest
// memory follow the SDK layouts.
namespace {

constexpr int SCE_AJM_ERROR_INVALID_CONTEXT = static_cast<int>(0x80930002);
constexpr int SCE_AJM_ERROR_INVALID_INSTANCE = static_cast<int>(0x80930003);
constexpr int SCE_AJM_ERROR_INVALID_BATCH = static_cast<int>(0x80930004);
constexpr int SCE_AJM_ERROR_INVALID_PARAMETER = static_cast<int>(0x80930005);
constexpr int SCE_AJM_ERROR_OUT_OF_RESOURCES = static_cast<int>(0x80930007);
constexpr int SCE_AJM_ERROR_MALFORMED_BATCH = static_cast<int>(0x80930011);

constexpr std::int32_t AJM_RESULT_NOT_INITIALIZED = 0x00000001;
constexpr std::int32_t AJM_RESULT_INVALID_DATA = 0x00000002;
constexpr std::int32_t AJM_RESULT_INVALID_PARAMETER = 0x00000004;
constexpr std::int32_t AJM_RESULT_PARTIAL_INPUT = 0x00000008;
constexpr std::int32_t AJM_RESULT_NOT_ENOUGH_ROOM = 0x00000010;
constexpr std::int32_t AJM_RESULT_CODEC_ERROR = 0x40000000;
constexpr std::int32_t AJM_RESULT_FATAL = static_cast<std::int32_t>(0x80000000u);

constexpr std::uint32_t CODEC_MP3 = 0;
constexpr std::uint32_t CODEC_AT9 = 1;
constexpr std::uint32_t CODEC_M4AAC = 2;
constexpr std::uint32_t CODEC_OPUS = 24;

constexpr std::uint32_t M4AAC_CONFIG_ADTS = 1;
constexpr std::uint32_t M4AAC_CONFIG_RAW = 2;
constexpr std::uint64_t M4AAC_ENABLE_SBR_DECODE = 1ull << 32;
constexpr std::uint64_t M4AAC_ENABLE_NONDELAY_OUTPUT = 1ull << 33;
constexpr std::uint64_t M4AAC_SURROUND_INTERLEAVE_ORDERS = 3ull << 34;
constexpr std::uint32_t M4AAC_DELAY_FRAMES = 2;

// APS5_TRACE_AJM=1 logs every job the title submits and what the library writes back.
bool TraceEnabled() {
    static const bool enabled = std::getenv("APS5_TRACE_AJM") != nullptr;
    return enabled;
}

#define AJM_TRACE(...) \
    do { \
        if (TraceEnabled()) std::fprintf(stderr, __VA_ARGS__); \
    } while (0)

constexpr std::uint64_t RUN_GET_CODEC_INFO = 1ull << 11;
constexpr std::uint64_t RUN_MULTIPLE_FRAMES = 1ull << 12;
constexpr std::uint64_t CONTROL_RESET = 1ull << 13;
constexpr std::uint64_t CONTROL_INITIALIZE = 1ull << 14;
constexpr std::uint64_t SIDEBAND_GAPLESS_DECODE = 1ull << 45;
constexpr std::uint64_t SIDEBAND_FORMAT = 1ull << 46;
constexpr std::uint64_t SIDEBAND_STREAM = 1ull << 47;

struct SidebandResult {
    std::int32_t result;
    std::int32_t internalResult;
};

struct SidebandStream {
    std::int32_t inputConsumed;
    std::int32_t outputWritten;
    std::uint64_t totalDecodedSamples;
};

struct SidebandFormat {
    std::uint32_t numChannels;
    std::uint32_t channelMask;
    std::uint32_t sampleRate;
    std::uint32_t sampleFormat;
    std::uint32_t bitrate;
    std::uint32_t reserved;
};

struct SidebandGaplessDecode {
    std::uint32_t totalSamples;
    std::uint16_t skipSamples;
    std::uint16_t skippedSamples;
};

struct SidebandMultipleFrames {
    std::uint32_t numFrames;
    std::uint32_t reserved;
};

struct SidebandAt9CodecInfo {
    std::uint32_t superframeSize;
    std::uint32_t framesInSuperframe;
    std::uint32_t nextFrameSize;
    std::uint32_t frameSamples;
};

struct SidebandM4aacCodecInfo {
    std::uint32_t heaac;
    std::uint32_t reserved;
};

struct SidebandResampleInfo {
    float ratio;
    std::int32_t samples;
    std::uint32_t reserved[8];
};

struct Resampler {
    float ratio = 1.0f;
    std::vector<double> frames;
    double position = 1.0;
};

struct Instance {
    std::uint32_t codec = 0;
    std::uint64_t flags = 0;
    void* decoder = nullptr;
    std::vector<void*> channelDecoders;
    std::vector<std::uint32_t> channelBytes;
    std::vector<std::uint8_t> blockPcm;
    Atrac9CodecInfo info{};
    bool initialized = false;
    std::uint32_t superframeRemaining = 0;
    std::uint32_t frameInSuperframe = 0;
    std::uint64_t totalDecodedSamples = 0;
    std::uint64_t segmentSamples = 0;
    SidebandGaplessDecode gapless{};
    bool flagsReported = false;
    std::unique_ptr<rt::platform::media::AudioDecoder> mp3;
    std::uint32_t mp3Channels = 0;
    std::uint32_t mp3SampleRate = 0;
    std::uint32_t mp3Bitrate = 0;
    std::unique_ptr<rt::platform::media::AudioDecoder> opus;
    std::uint32_t opusChannels = 0;
    std::uint32_t opusMappingFamily = 0;
    std::uint32_t opusSampleRate = 0;
    std::vector<std::uint8_t> opusPending;
    std::unique_ptr<rt::platform::media::AudioDecoder> aac;
    std::uint32_t aacConfig = 0;
    std::uint32_t aacFrequencyIndex = 0;
    std::uint32_t aacChannels = 0;
    std::uint32_t aacSampleRate = 0;
    std::uint32_t aacBitrate = 0;
    std::uint32_t aacFrameSamples = 0;
    std::uint32_t aacDelayFrames = 0;
    bool aacHeaac = false;
    Resampler resampler;

    ~Instance() {
        if (decoder) Atrac9ReleaseHandle(decoder);
        for (void* channelDecoder : channelDecoders) Atrac9ReleaseHandle(channelDecoder);
    }
};

std::mutex& g_lock = *new std::mutex();
std::map<std::uint32_t, std::unique_ptr<Instance>>& g_instances = *new std::map<std::uint32_t, std::unique_ptr<Instance>>();
std::atomic<std::uint32_t> g_nextContext{1};
std::atomic<std::uint32_t> g_nextInstance{1};
std::atomic<std::uint32_t> g_nextBatch{1};
std::mutex& g_batchLock = *new std::mutex();
std::set<std::uint32_t>& g_batches = *new std::set<std::uint32_t>();

enum class JobKind : std::uint32_t {
    Initialize = 1,
    ClearContext = 2,
    SetGaplessDecode = 3,
    Run = 4,
    GetStatistics = 5,
    Control = 6,
    SetResampleParameters = 7,
    GetResampleInfo = 8,
};

struct JobHeader {
    JobKind kind;
    std::uint32_t bytes;
    std::uint32_t instance;
    std::uint32_t reserved;
    std::uint64_t flags;
    void* sideband;
    std::uint64_t sidebandSize;
    std::uint64_t parameterSize;
    std::uint32_t inputCount;
    std::uint32_t outputCount;
    std::uint8_t parameters[16];
};

struct PackedJob {
    std::uint8_t kind;
    std::uint8_t inputCount;
    std::uint8_t outputCount;
    std::uint8_t parameterSize;
    std::uint32_t instance;
    std::uint64_t flags;
    void* sideband;
    std::uint32_t sidebandSize;
    std::uint32_t bytes;
};
static_assert(sizeof(PackedJob) == 32);

bool CheckedAdd(std::size_t left, std::size_t right, std::size_t& result) {
    if (right > std::numeric_limits<std::size_t>::max() - left) return false;
    result = left + right;
    return true;
}

bool CheckedMultiply(std::size_t left, std::size_t right, std::size_t& result) {
    if (left != 0 && right > std::numeric_limits<std::size_t>::max() / left) return false;
    result = left * right;
    return true;
}

bool CheckedBufferTotal(const AjmBuffer* buffers, std::size_t count, std::size_t& total) {
    total = 0;
    if (count != 0 && buffers == nullptr) return false;
    for (std::size_t index = 0; index < count; ++index) {
        if (buffers[index].size != 0 && buffers[index].ptr == nullptr) return false;
        if (!CheckedAdd(total, buffers[index].size, total)) return false;
    }
    // Stream sidebands report consumed/written byte counts as signed 32-bit values.
    // Bound the whole list before a span, joined-input allocation or output address is formed.
    return total <= static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());
}

bool ValidBufferList(const AjmBuffer* buffers, std::size_t count) {
    if (count > 0xffu) return false;
    std::size_t total = 0;
    return CheckedBufferTotal(buffers, count, total);
}

int Append(AjmBatchInfo* info, const JobHeader& header, const AjmBuffer* inputs, const AjmBuffer* outputs) {
    if (!info || !info->p_buffer) return SCE_AJM_ERROR_INVALID_PARAMETER;
    if (header.inputCount > 0xffu || header.outputCount > 0xffu || header.parameterSize > sizeof(header.parameters) ||
        header.sidebandSize > std::numeric_limits<std::uint32_t>::max() ||
        (header.sidebandSize != 0 && header.sideband == nullptr)) return SCE_AJM_ERROR_INVALID_PARAMETER;
    if (!ValidBufferList(inputs, header.inputCount) || !ValidBufferList(outputs, header.outputCount)) return SCE_AJM_ERROR_INVALID_PARAMETER;

    std::size_t bufferCount = 0;
    std::size_t buffersBytes = 0;
    std::size_t paddedParameterSize = 0;
    std::size_t payloadBytes = 0;
    std::size_t bytes = 0;
    if (!CheckedAdd(header.inputCount, header.outputCount, bufferCount) ||
        !CheckedMultiply(bufferCount, sizeof(AjmBuffer), buffersBytes) ||
        !CheckedAdd(header.parameterSize, 7u, paddedParameterSize)) return SCE_AJM_ERROR_INVALID_PARAMETER;
    paddedParameterSize &= ~std::size_t{7};
    if (!CheckedAdd(buffersBytes, paddedParameterSize, payloadBytes) ||
        !CheckedAdd(sizeof(PackedJob), payloadBytes, bytes) ||
        bytes > std::numeric_limits<std::uint32_t>::max()) return SCE_AJM_ERROR_INVALID_PARAMETER;
    if (info->offset > info->size || info->offset > std::numeric_limits<std::size_t>::max() ||
        static_cast<std::uint64_t>(bytes) > info->size - info->offset) return SCE_AJM_ERROR_OUT_OF_RESOURCES;

    auto* cursor = static_cast<std::uint8_t*>(info->p_buffer) + static_cast<std::size_t>(info->offset);
    const PackedJob record{static_cast<std::uint8_t>(header.kind), static_cast<std::uint8_t>(header.inputCount), static_cast<std::uint8_t>(header.outputCount), static_cast<std::uint8_t>(header.parameterSize), header.instance, header.flags, header.sideband, static_cast<std::uint32_t>(header.sidebandSize), static_cast<std::uint32_t>(bytes)};
    std::memcpy(cursor, &record, sizeof(record));
    cursor += sizeof(record);
    if (header.inputCount) std::memcpy(cursor, inputs, static_cast<std::size_t>(header.inputCount) * sizeof(AjmBuffer));
    cursor += static_cast<std::size_t>(header.inputCount) * sizeof(AjmBuffer);
    if (header.outputCount) std::memcpy(cursor, outputs, static_cast<std::size_t>(header.outputCount) * sizeof(AjmBuffer));
    cursor += static_cast<std::size_t>(header.outputCount) * sizeof(AjmBuffer);
    if (header.parameterSize) std::memcpy(cursor, header.parameters, header.parameterSize);
    info->offset += bytes;
    return 0;
}

JobHeader MakeHeader(JobKind kind, std::uint32_t instance, void* sideband, std::uint64_t sidebandSize) {
    JobHeader header{};
    header.kind = kind;
    header.instance = instance;
    header.sideband = sideband;
    header.sidebandSize = sidebandSize;
    return header;
}

// The SDK's speaker masks (SCE_AJM_CHANNELMASK_*) for a decoded channel count.
std::uint32_t ChannelMask(std::size_t channels) {
    switch (channels) {
    case 1: return 0x4;
    case 2: return 0x3;
    case 4: return 0x33;
    case 6: return 0x3F;
    case 8: return 0x63F;
    default: return 0;
    }
}

void WriteResult(void* sideband, std::uint64_t size, std::int32_t result) {
    if (!sideband || size < sizeof(SidebandResult)) return;
    const SidebandResult value{result, 0};
    std::memcpy(sideband, &value, sizeof(value));
}

Instance* Find(std::uint32_t id) {
    const auto found = g_instances.find(id);
    return found == g_instances.end() ? nullptr : found->second.get();
}

constexpr std::uint8_t AT9_MULTICHANNEL_HEADER = 0x30;

struct At9MultichannelConfig {
    std::uint32_t channels;
    std::uint32_t frameBytes;
    std::uint32_t framesInSuperframe;
    unsigned char monoConfig[ATRAC9_CONFIG_DATA_SIZE];
};

bool ParseMultichannelConfig(const std::uint8_t* config, At9MultichannelConfig& parsed) {
    if (config[0] != AT9_MULTICHANNEL_HEADER) return false;
    const std::uint32_t bits = (std::uint32_t{config[1]} << 16) | (std::uint32_t{config[2]} << 8) | config[3];
    if ((bits >> 13) & 1u) return false;
    const std::uint32_t sampleRateIndex = (bits >> 20) & 0xFu;
    const std::uint32_t superframeIndex = bits & 3u;
    parsed.channels = ((bits >> 14) & 0x3Fu) + 1;
    parsed.frameBytes = ((bits >> 2) & 0x7FFu) + 1;
    parsed.framesInSuperframe = 1u << superframeIndex;
    const std::uint32_t mono = (0xFEu << 24) | (sampleRateIndex << 20) | ((parsed.frameBytes - 1) << 5) | (superframeIndex << 3);
    for (std::size_t i = 0; i < ATRAC9_CONFIG_DATA_SIZE; ++i) parsed.monoConfig[i] = static_cast<unsigned char>(mono >> (24 - 8 * i));
    return true;
}

bool DescribeAt9Config(const std::uint8_t* configData, Atrac9CodecInfo& info) {
    At9MultichannelConfig multichannel{};
    const bool isMultichannel = ParseMultichannelConfig(configData, multichannel);
    unsigned char config[ATRAC9_CONFIG_DATA_SIZE];
    std::memcpy(config, isMultichannel ? multichannel.monoConfig : configData, sizeof(config));
    void* decoder = Atrac9GetHandle();
    const bool valid = Atrac9InitDecoder(decoder, config) == 0;
    if (valid) Atrac9GetCodecInfo(decoder, &info);
    Atrac9ReleaseHandle(decoder);
    if (!valid) return false;
    if (isMultichannel) {
        info.channels = static_cast<int>(multichannel.channels);
        info.channelConfigIndex = -1;
        info.superframeSize = static_cast<int>(multichannel.channels * multichannel.frameBytes * multichannel.framesInSuperframe);
    }
    std::memcpy(info.configData, configData, ATRAC9_CONFIG_DATA_SIZE);
    return true;
}

// decoder handle keeps its position within the superframe, which a re-initialization does not clear.
bool ResetDecoder(Instance& instance) {
    if (instance.decoder) Atrac9ReleaseHandle(instance.decoder);
    instance.decoder = nullptr;
    for (void* channelDecoder : instance.channelDecoders) Atrac9ReleaseHandle(channelDecoder);
    instance.channelDecoders.clear();
    instance.superframeRemaining = 0;
    instance.frameInSuperframe = 0;
    unsigned char config[ATRAC9_CONFIG_DATA_SIZE];
    std::memcpy(config, instance.info.configData, sizeof(config));
    At9MultichannelConfig multichannel{};
    if (!ParseMultichannelConfig(config, multichannel)) {
        instance.decoder = Atrac9GetHandle();
        return Atrac9InitDecoder(instance.decoder, config) == 0;
    }
    instance.channelBytes.assign(multichannel.channels, 0);
    for (std::uint32_t channel = 0; channel < multichannel.channels; ++channel) {
        instance.channelDecoders.push_back(Atrac9GetHandle());
        if (Atrac9InitDecoder(instance.channelDecoders.back(), multichannel.monoConfig) != 0) return false;
    }
    return true;
}

bool HasAt9Decoder(const Instance& instance) {
    return instance.decoder || !instance.channelDecoders.empty();
}

int DecodeAt9Block(void* decoder, std::uint32_t encoding, const std::uint8_t* data, int size, std::uint8_t* pcm, int* used) {
    switch (encoding) {
    case 0: return Atrac9Decode(decoder, data, size, reinterpret_cast<short*>(pcm), used, 0);
    case 1: return Atrac9DecodeS32(decoder, data, size, reinterpret_cast<int*>(pcm), used, 0);
    default: return Atrac9DecodeF32(decoder, data, size, reinterpret_cast<float*>(pcm), used, 0);
    }
}

constexpr int AT9_MULTICHANNEL_BLOCK_OVERRUN = 0x7F000001;

int DecodeAt9Frame(Instance& instance, const std::uint8_t* data, int size, std::uint8_t* pcm, std::uint32_t encoding, std::size_t sampleBytes, int* used) {
    if (instance.channelDecoders.empty()) return DecodeAt9Block(instance.decoder, encoding, data, size, pcm, used);
    const std::size_t channels = instance.channelDecoders.size();
    const auto frameSamples = static_cast<std::size_t>(instance.info.frameSamples);
    const auto framesInSuperframe = static_cast<std::uint32_t>(std::max(1, instance.info.framesInSuperframe));
    const auto budget = static_cast<std::uint32_t>(instance.info.superframeSize / static_cast<int>(channels));
    const bool lastFrame = instance.frameInSuperframe + 1 >= framesInSuperframe;
    if (instance.frameInSuperframe == 0) std::fill(instance.channelBytes.begin(), instance.channelBytes.end(), 0u);
    instance.blockPcm.resize(frameSamples * sampleBytes);
    int offset = 0;
    for (std::size_t channel = 0; channel < channels; ++channel) {
        const std::uint32_t left = budget - std::min(budget, instance.channelBytes[channel]);
        const int available = std::min(static_cast<int>(left), size - offset);
        if (available <= 0) return AT9_MULTICHANNEL_BLOCK_OVERRUN;
        int blockUsed = 0;
        const int status = DecodeAt9Block(instance.channelDecoders[channel], encoding, data + offset, available, instance.blockPcm.data(), &blockUsed);
        if (status != 0) return status;
        if (blockUsed <= 0 || blockUsed > available) return AT9_MULTICHANNEL_BLOCK_OVERRUN;
        const std::uint32_t blockBytes = lastFrame ? left : static_cast<std::uint32_t>(blockUsed);
        if (static_cast<int>(blockBytes) > size - offset) return AT9_MULTICHANNEL_BLOCK_OVERRUN;
        for (std::size_t sample = 0; sample < frameSamples; ++sample) {
            std::memcpy(pcm + (sample * channels + channel) * sampleBytes, instance.blockPcm.data() + sample * sampleBytes, sampleBytes);
        }
        instance.channelBytes[channel] += blockBytes;
        offset += static_cast<int>(blockBytes);
    }
    *used = offset;
    return 0;
}

void OpenOpus(Instance& instance);
std::int32_t InitializeAac(Instance& instance, const std::uint8_t* parameters, std::uint64_t size);

void ClearResampler(Instance& instance) {
    instance.resampler.frames.clear();
    instance.resampler.position = 1.0;
}

std::int32_t InitializeInstance(Instance& instance, const std::uint8_t* parameters, std::uint64_t size) {
    ClearResampler(instance);
    if (instance.codec == CODEC_OPUS) {
        if (size < 8) return AJM_RESULT_INVALID_PARAMETER;
        std::uint32_t channels = 0;
        std::uint32_t sampleRate = 0;
        std::memcpy(&channels, parameters, sizeof(channels));
        std::memcpy(&sampleRate, parameters + 4, sizeof(sampleRate));
        if (channels == 0 || channels > 8 || sampleRate == 0) return AJM_RESULT_INVALID_PARAMETER;
        std::uint32_t mappingFamily = 0;
        if (size >= 12) std::memcpy(&mappingFamily, parameters + 8, sizeof(mappingFamily));
        if (sampleRate != 48000) NotImplemented_nid_no_patch("sceAjmBatchJobInitialize (Opus sample rate other than 48000)");
        if (mappingFamily > 1 && (mappingFamily != 255 || channels != 1)) NotImplemented_nid_no_patch("sceAjmBatchJobInitialize (Opus mapping family other than 0, 1 or a mono stream's 255)");
        if (mappingFamily == 0 && channels > 2) return AJM_RESULT_INVALID_PARAMETER;
        instance.opusChannels = channels;
        instance.opusMappingFamily = mappingFamily;
        instance.opusSampleRate = sampleRate;
        OpenOpus(instance);
        instance.opusPending.clear();
        instance.initialized = true;
        instance.totalDecodedSamples = 0;
        instance.segmentSamples = 0;
        instance.gapless = {};
        return 0;
    }
    if (instance.codec == CODEC_M4AAC) return InitializeAac(instance, parameters, size);
    if (instance.codec != CODEC_AT9) {
        instance.initialized = true;
        return 0;
    }
    if (size < ATRAC9_CONFIG_DATA_SIZE) return AJM_RESULT_INVALID_PARAMETER;
    std::memcpy(instance.info.configData, parameters, ATRAC9_CONFIG_DATA_SIZE);
    std::uint8_t config[ATRAC9_CONFIG_DATA_SIZE];
    std::memcpy(config, parameters, sizeof(config));
    if (!ResetDecoder(instance) || !DescribeAt9Config(config, instance.info)) {
        instance.initialized = false;
        return AJM_RESULT_INVALID_PARAMETER;
    }
    instance.initialized = true;
    instance.totalDecodedSamples = 0;
    instance.segmentSamples = 0;
    instance.gapless = {};
    return 0;
}

// Titles may hand the decoder a whole .at9 file. Like the console's decoder, a RIFF/WAVE header at a
// frame boundary is skipped up to the data chunk's payload and counted as consumed input. Returns the
// payload offset, or 0 when the bytes do not start a complete RIFF header.
std::size_t RiffDataOffset(const std::uint8_t* data, std::size_t size) {
    if (size < 12 || std::memcmp(data, "RIFF", 4) != 0 || std::memcmp(data + 8, "WAVE", 4) != 0) return 0;
    std::size_t cursor = 12;
    while (cursor + 8 <= size) {
        std::uint32_t chunkBytes = 0;
        std::memcpy(&chunkBytes, data + cursor + 4, sizeof(chunkBytes));
        if (std::memcmp(data + cursor, "data", 4) == 0) return cursor + 8;
        cursor += 8 + static_cast<std::size_t>(chunkBytes) + (chunkBytes & 1u);
    }
    return 0;
}

// Whether this is the instance's first run since it was (re)initialized; used to report its flags once.
bool consumedFirstRun(Instance& instance) {
    if (instance.flagsReported) return false;
    instance.flagsReported = true;
    return true;
}

class JobInput {
public:
    JobInput(const JobHeader& job, const AjmBuffer* inputs) {
        std::size_t total = 0;
        if (!CheckedBufferTotal(inputs, job.inputCount, total)) return;
        if (job.inputCount == 1) {
            bytes = {static_cast<const std::uint8_t*>(inputs[0].ptr), static_cast<std::size_t>(inputs[0].size)};
            valid = true;
            return;
        }
        if (total > joined.max_size()) return;
        joined.reserve(total);
        for (std::uint32_t index = 0; index < job.inputCount; ++index) {
            const auto* data = static_cast<const std::uint8_t*>(inputs[index].ptr);
            if (inputs[index].size != 0) joined.insert(joined.end(), data, data + inputs[index].size);
        }
        bytes = joined;
        valid = true;
    }
    JobInput(const JobInput&) = delete;
    JobInput& operator=(const JobInput&) = delete;
    bool Valid() const { return valid; }
    std::size_t size() const { return bytes.size(); }
    bool empty() const { return bytes.empty(); }
    const std::uint8_t* data() const { return bytes.data(); }
    std::uint8_t operator[](std::size_t index) const { return bytes[index]; }

private:
    std::vector<std::uint8_t> joined;
    std::span<const std::uint8_t> bytes;
    bool valid = false;
};

struct PcmOutputs {
    const AjmBuffer* buffers;
    std::uint32_t count;
    std::size_t capacity = 0;
    std::size_t produced = 0;
    std::uint32_t index = 0;
    std::size_t offset = 0;
    bool valid = false;

    PcmOutputs(const AjmBuffer* buffers, std::uint32_t count) : buffers(buffers), count(count) {
        valid = CheckedBufferTotal(buffers, count, capacity);
    }
    bool Valid() const { return valid; }
    std::size_t Room() const { return capacity > produced ? capacity - produced : 0; }
    void Emit(const std::uint8_t* source, std::size_t bytes) {
        while (bytes > 0 && index < count) {
            const std::size_t chunk = std::min(buffers[index].size - offset, bytes);
            std::memcpy(static_cast<std::uint8_t*>(buffers[index].ptr) + offset, source, chunk);
            source += chunk;
            bytes -= chunk;
            produced += chunk;
            offset += chunk;
            if (offset == buffers[index].size) {
                ++index;
                offset = 0;
            }
        }
    }
};

std::uint32_t PcmEncoding(const Instance& instance) {
    return static_cast<std::uint32_t>((instance.flags >> 7u) & 7u);
}

double PcmValue(const std::uint8_t* at, std::uint32_t encoding) {
    if (encoding == 0) {
        std::int16_t value = 0;
        std::memcpy(&value, at, sizeof(value));
        return value / 32768.0;
    }
    if (encoding == 1) {
        std::int32_t value = 0;
        std::memcpy(&value, at, sizeof(value));
        return value / 2147483648.0;
    }
    float value = 0;
    std::memcpy(&value, at, sizeof(value));
    return value;
}

void StorePcm(double value, std::uint8_t* out, std::uint32_t encoding) {
    if (encoding == 0) {
        const auto converted = static_cast<std::int16_t>(std::clamp(std::lrint(value * 32768.0), -32768L, 32767L));
        std::memcpy(out, &converted, sizeof(converted));
    } else if (encoding == 1) {
        const auto converted = static_cast<std::int32_t>(std::clamp(std::llrint(value * 2147483648.0), -2147483648LL, 2147483647LL));
        std::memcpy(out, &converted, sizeof(converted));
    } else {
        const auto converted = static_cast<float>(value);
        std::memcpy(out, &converted, sizeof(converted));
    }
}

bool Resampling(const Instance& instance) {
    return instance.resampler.ratio != 1.0f || !instance.resampler.frames.empty();
}

std::size_t ResamplerHeld(const Instance& instance, std::size_t channels) {
    const auto& resampler = instance.resampler;
    if (resampler.frames.empty() || channels == 0) return 0;
    const std::size_t frames = resampler.frames.size() / channels;
    const auto next = static_cast<std::size_t>(resampler.position);
    return frames > next ? frames - next : 0;
}

void ResamplerPush(Instance& instance, const double* samples, std::size_t frames, std::size_t channels) {
    auto& stored = instance.resampler.frames;
    if (frames == 0) return;
    if (stored.empty()) stored.insert(stored.end(), samples, samples + channels);
    stored.insert(stored.end(), samples, samples + frames * channels);
}

void ResamplerProduce(Instance& instance, PcmOutputs& outputs, std::size_t channels, std::uint32_t encoding, std::size_t sampleBytes) {
    auto& resampler = instance.resampler;
    if (resampler.frames.empty() || channels == 0) return;
    const std::size_t frameBytes = channels * sampleBytes;
    const std::size_t available = resampler.frames.size() / channels;
    std::vector<std::uint8_t> frame(frameBytes);
    while (outputs.Room() >= frameBytes) {
        const auto index = static_cast<std::size_t>(resampler.position);
        if (index + 2 >= available) break;
        const double t = resampler.position - static_cast<double>(index);
        for (std::size_t channel = 0; channel < channels; ++channel) {
            const double p0 = resampler.frames[(index - 1) * channels + channel];
            const double p1 = resampler.frames[index * channels + channel];
            const double p2 = resampler.frames[(index + 1) * channels + channel];
            const double p3 = resampler.frames[(index + 2) * channels + channel];
            const double value = p1 + 0.5 * t * (p2 - p0 + t * (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3 + t * (3.0 * (p1 - p2) + p3 - p0)));
            StorePcm(value, frame.data() + channel * sampleBytes, encoding);
        }
        outputs.Emit(frame.data(), frameBytes);
        resampler.position += resampler.ratio;
    }
    const auto index = std::min(static_cast<std::size_t>(resampler.position), available);
    if (index > 1) {
        resampler.frames.erase(resampler.frames.begin(), resampler.frames.begin() + static_cast<std::ptrdiff_t>((index - 1) * channels));
        resampler.position -= static_cast<double>(index - 1);
    }
}

void EmitFrame(Instance& instance, PcmOutputs& outputs, const std::uint8_t* pcm, std::size_t samples, std::size_t channels, std::size_t sampleBytes) {
    std::size_t first = 0;
    std::size_t count = samples;
    if (instance.gapless.skippedSamples < instance.gapless.skipSamples) {
        const std::size_t skip = std::min<std::size_t>(count, instance.gapless.skipSamples - instance.gapless.skippedSamples);
        instance.gapless.skippedSamples = static_cast<std::uint16_t>(instance.gapless.skippedSamples + skip);
        first += skip;
        count -= skip;
    }
    if (instance.gapless.totalSamples != 0) {
        const std::uint64_t remaining = instance.gapless.totalSamples > instance.segmentSamples ? instance.gapless.totalSamples - instance.segmentSamples : 0;
        count = static_cast<std::size_t>(std::min<std::uint64_t>(count, remaining));
    }
    instance.segmentSamples += count;
    instance.totalDecodedSamples += count;
    if (!Resampling(instance)) {
        outputs.Emit(pcm + first * channels * sampleBytes, count * channels * sampleBytes);
        return;
    }
    const auto encoding = PcmEncoding(instance);
    std::vector<double> values(count * channels);
    for (std::size_t index = 0; index < values.size(); ++index) values[index] = PcmValue(pcm + (first * channels + index) * sampleBytes, encoding);
    ResamplerPush(instance, values.data(), count, channels);
    ResamplerProduce(instance, outputs, channels, encoding, sampleBytes);
}

SidebandFormat CurrentFormat(const Instance& instance) {
    switch (instance.codec) {
    case CODEC_AT9: return {static_cast<std::uint32_t>(instance.info.channels), ChannelMask(static_cast<std::size_t>(instance.info.channels)), static_cast<std::uint32_t>(instance.info.samplingRate), PcmEncoding(instance), 0, 0};
    case CODEC_MP3: return {instance.mp3Channels, ChannelMask(instance.mp3Channels), instance.mp3SampleRate, PcmEncoding(instance), instance.mp3Bitrate, 0};
    case CODEC_OPUS: return {instance.opusChannels, ChannelMask(instance.opusChannels), instance.opusSampleRate, PcmEncoding(instance), 0, 0};
    case CODEC_M4AAC: return {instance.aacChannels, ChannelMask(instance.aacChannels), instance.aacSampleRate, PcmEncoding(instance), instance.aacBitrate, 0};
    default: throw std::runtime_error("AJM: the format of codec " + std::to_string(instance.codec) + " is not implemented");
    }
}

SidebandAt9CodecInfo At9CodecInfo(const Instance& instance) {
    const auto superframeSize = static_cast<std::uint32_t>(instance.info.superframeSize);
    return {superframeSize, static_cast<std::uint32_t>(instance.info.framesInSuperframe), instance.superframeRemaining == 0 ? superframeSize : instance.superframeRemaining, static_cast<std::uint32_t>(instance.info.frameSamples)};
}

void WriteRunSideband(const JobHeader& job, const Instance& instance, std::int32_t result, std::size_t consumed, std::size_t produced, std::uint32_t frames, const SidebandFormat& format) {
    auto* sideband = static_cast<std::uint8_t*>(job.sideband);
    std::size_t offset = 0;
    const auto write = [&](const void* value, std::size_t size) {
        if (!sideband || offset + size > job.sidebandSize) return;
        std::memcpy(sideband + offset, value, size);
        offset += size;
    };
    const SidebandResult status{result, 0};
    write(&status, sizeof(status));
    if (job.flags & SIDEBAND_STREAM) {
        const SidebandStream stream{static_cast<std::int32_t>(consumed), static_cast<std::int32_t>(produced), instance.totalDecodedSamples};
        write(&stream, sizeof(stream));
    }
    if (job.flags & SIDEBAND_FORMAT) write(&format, sizeof(format));
    if (job.flags & SIDEBAND_GAPLESS_DECODE) write(&instance.gapless, sizeof(instance.gapless));
    if ((job.flags & RUN_GET_CODEC_INFO) && instance.codec == CODEC_M4AAC) {
        const SidebandM4aacCodecInfo codecInfo{instance.aacHeaac ? 1u : 0u, 0};
        write(&codecInfo, sizeof(codecInfo));
    } else if (job.flags & RUN_GET_CODEC_INFO) {
        const SidebandAt9CodecInfo codecInfo = At9CodecInfo(instance);
        write(&codecInfo, sizeof(codecInfo));
    }
    if (job.flags & RUN_MULTIPLE_FRAMES) {
        const SidebandMultipleFrames multiple{frames, 0};
        write(&multiple, sizeof(multiple));
    }
}

void RunAt9(Instance& instance, const JobHeader& job, const AjmBuffer* inputs, const AjmBuffer* outputs) {
    const JobInput input(job, inputs);
    PcmOutputs pcmOutputs(outputs, job.outputCount);
    if (!input.Valid() || !pcmOutputs.Valid()) {
        WriteRunSideband(job, instance, AJM_RESULT_INVALID_PARAMETER, 0, 0, 0, CurrentFormat(instance));
        return;
    }

    const auto channels = static_cast<std::size_t>(instance.info.channels);
    const auto frameSamples = static_cast<std::size_t>(instance.info.frameSamples);
    const auto encoding = PcmEncoding(instance);
    const std::size_t sampleBytes = encoding == 0 ? sizeof(std::int16_t) : sizeof(std::int32_t);
    const std::size_t frameBytes = frameSamples * channels * sampleBytes;
    std::vector<std::uint8_t> pcm(frameBytes);
    static const bool traceFlags = std::getenv("APS5_TRACE_AJM") != nullptr;
    if (traceFlags && instance.totalDecodedSamples == 0 && consumedFirstRun(instance)) std::fprintf(stderr, "[ajm] instance %u flags 0x%llx (encoding %u)\n", job.instance, static_cast<unsigned long long>(instance.flags), encoding);

    std::int32_t result = 0;
    int decodeStatus = 0;
    std::size_t consumed = 0;
    std::uint32_t frames = 0;

    // A superframe is a fixed superframeSize bytes holding framesInSuperframe frames packed back to back,
    // each byte aligned but of its own size (the encoder moves bits between the frames of a superframe),
    // with padding after the last one. The decoder reports each frame's size, so frames are walked with
    // it and the padding is skipped after the last frame. Like the console's decoder, a superframe is
    // decoded only once it is wholly present: a trailing partial superframe stays unconsumed and is
    // reported as partial input, and the title resubmits it from the consumed offset.
    const auto superframeSize = static_cast<std::size_t>(instance.info.superframeSize);
    const auto framesInSuperframe = static_cast<std::uint32_t>(std::max(1, instance.info.framesInSuperframe));
    if (Resampling(instance)) ResamplerProduce(instance, pcmOutputs, channels, encoding, sampleBytes);
    const auto segmentEnded = [&] { return instance.gapless.totalSamples != 0 && instance.segmentSamples >= instance.gapless.totalSamples; };
    for (;;) {
        if (segmentEnded()) break;
        if (instance.superframeRemaining == 0) consumed += RiffDataOffset(input.data() + consumed, input.size() - consumed);
        const std::size_t needed = instance.superframeRemaining == 0 ? superframeSize : instance.superframeRemaining;
        if (input.size() - consumed < needed) {
            if (input.size() != consumed) result |= AJM_RESULT_PARTIAL_INPUT;
            break;
        }
        if (Resampling(instance) ? pcmOutputs.Room() < channels * sampleBytes : pcmOutputs.Room() < frameBytes) {
            if (frames == 0 && pcmOutputs.produced == 0) result |= AJM_RESULT_NOT_ENOUGH_ROOM;
            break;
        }
        if (instance.superframeRemaining == 0) {
            instance.superframeRemaining = static_cast<std::uint32_t>(superframeSize);
            instance.frameInSuperframe = 0;
        }
        int used = 0;
        decodeStatus = DecodeAt9Frame(instance, input.data() + consumed, static_cast<int>(instance.superframeRemaining), pcm.data(), encoding, sampleBytes, &used);
        if (decodeStatus != 0 || used <= 0 || static_cast<std::uint32_t>(used) > instance.superframeRemaining) {
            result |= AJM_RESULT_INVALID_DATA;
            // The decoder tracks its position in the superframe; a fresh one starts the next superframe.
            ResetDecoder(instance);
            break;
        }
        consumed += static_cast<std::size_t>(used);
        instance.superframeRemaining -= static_cast<std::uint32_t>(used);
        if (++instance.frameInSuperframe == framesInSuperframe) {
            consumed += instance.superframeRemaining;
            instance.superframeRemaining = 0;
        }
        ++frames;

        EmitFrame(instance, pcmOutputs, pcm.data(), frameSamples, channels, sampleBytes);
    }
    if (segmentEnded()) instance.segmentSamples = 0;

    if (TraceEnabled()) {
        std::fprintf(stderr, "[ajm] instance %u run flags 0x%llx: %zu input bytes in %u buffers, %zu output bytes in %u buffers, sideband %llu bytes; superframe %d (%d frames), %d channels, %d samples/frame, %d Hz, config %02x %02x %02x %02x -> result 0x%x, decoder status 0x%x, %u frames, consumed %zu, produced %zu, total samples %llu, gapless total %u skip %u skipped %u, input",
                     job.instance, static_cast<unsigned long long>(job.flags), input.size(), job.inputCount, pcmOutputs.capacity, job.outputCount, static_cast<unsigned long long>(job.sidebandSize), instance.info.superframeSize, instance.info.framesInSuperframe, instance.info.channels, instance.info.frameSamples, instance.info.samplingRate,
                     instance.info.configData[0], instance.info.configData[1], instance.info.configData[2], instance.info.configData[3], static_cast<unsigned>(result), static_cast<unsigned>(decodeStatus), frames, consumed, pcmOutputs.produced, static_cast<unsigned long long>(instance.totalDecodedSamples), instance.gapless.totalSamples, instance.gapless.skipSamples, instance.gapless.skippedSamples);
        for (std::size_t i = 0; i < consumed && i < 16; ++i) std::fprintf(stderr, " %02x", input[i]);
        std::fprintf(stderr, "\n");
    }
    WriteRunSideband(job, instance, result, consumed, pcmOutputs.produced, frames, CurrentFormat(instance));
}

struct Mp3Frame {
    std::size_t bytes;
    std::uint32_t channels;
    std::uint32_t samples;
    std::uint32_t sampleRate;
    std::uint32_t bitrate;
};

bool ParseMp3Frame(const std::uint8_t* data, std::size_t size, Mp3Frame& frame) {
    if (size < 4) return false;
    const std::uint32_t header = (std::uint32_t{data[0]} << 24u) | (std::uint32_t{data[1]} << 16u) | (std::uint32_t{data[2]} << 8u) | data[3];
    const auto version = (header >> 19u) & 3u;
    const auto layer = (header >> 17u) & 3u;
    const auto bitrateIndex = (header >> 12u) & 15u;
    const auto rateIndex = (header >> 10u) & 3u;
    if ((header & 0xFFE00000u) != 0xFFE00000u || version == 1 || layer != 1 || bitrateIndex == 0 || bitrateIndex == 15 || rateIndex == 3) return false;
    static constexpr std::uint32_t rates[4][3] = {{11025, 12000, 8000}, {0, 0, 0}, {22050, 24000, 16000}, {44100, 48000, 32000}};
    static constexpr std::uint32_t mpeg1Kbps[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static constexpr std::uint32_t mpeg2Kbps[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    const bool mpeg1 = version == 3;
    frame.sampleRate = rates[version][rateIndex];
    frame.bitrate = (mpeg1 ? mpeg1Kbps : mpeg2Kbps)[bitrateIndex] * 1000u;
    frame.samples = mpeg1 ? 1152u : 576u;
    frame.channels = ((header >> 6u) & 3u) == 3u ? 1u : 2u;
    frame.bytes = (mpeg1 ? 144u : 72u) * frame.bitrate / frame.sampleRate + ((header >> 9u) & 1u);
    return true;
}

constexpr std::uint32_t MP3_OFL_NONE = 0;
constexpr std::uint32_t MP3_OFL_LAME = 1;
constexpr std::uint32_t MP3_OFL_VBRI = 2;
constexpr std::uint32_t MP3_OFL_FGH = 3;
constexpr std::uint32_t MP3_OFL_VBRI_AND_FGH = 4;

std::uint32_t ReadBigEndian(const std::uint8_t* data, std::size_t bytes) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < bytes; ++i) value = (value << 8u) | data[i];
    return value;
}

int ParseMp3Header(const std::uint8_t* stream, std::uint32_t streamSize, int parseOfl, AjmDecMp3ParseFrame* frame);

void ParseMp3Ofl(const std::uint8_t* stream, std::uint32_t streamSize, std::uint32_t header, AjmDecMp3ParseFrame* frame) {
    const std::size_t end = std::min<std::size_t>(streamSize, frame->frame_size);
    if (end <= 4) return;
    const std::size_t available = end - 4;
    std::size_t bit = 0;
    const auto readBits = [&](std::uint32_t count) {
        std::uint32_t value = 0;
        for (std::uint32_t i = 0; i < count; ++i, ++bit) value = (value << 1u) | (bit / 8 < available ? (stream[4 + bit / 8] >> (7 - bit % 8)) & 1u : 0u);
        return value;
    };
    const bool mpeg1 = ((header >> 19u) & 3u) == 3u;
    const bool mono = ((header >> 6u) & 3u) == 3u;
    bit += mpeg1 ? (mono ? 18 : 20) : (mono ? 9 : 10);
    std::uint32_t mainDataBits = 0;
    for (std::uint32_t granule = 0; granule < (mpeg1 ? 2u : 1u); ++granule) {
        for (std::uint32_t channel = 0; channel < frame->num_channels; ++channel) {
            mainDataBits += readBits(12);
            bit += mpeg1 ? 47 : 51;
        }
    }
    bit += mainDataBits;
    std::size_t at = 4 + std::min<std::size_t>((bit + 7) / 8, available);

    if (at + 8 <= end && (std::memcmp(stream + at, "Xing", 4) == 0 || std::memcmp(stream + at, "Info", 4) == 0)) {
        const std::uint8_t flags = stream[at + 7];
        std::size_t field = at + 8;
        std::uint32_t frames = 0;
        if (flags & 0x01u) {
            if (field + 4 > end) return;
            frames = ReadBigEndian(stream + field, 4);
            frame->num_frames = frames;
            field += 4;
        }
        if (flags & 0x02u) {
            field += 4;
            if (field > end) return;
        }
        if (flags & 0x04u) {
            field += 100;
            if (field > end) return;
        }
        if (flags & 0x08u) {
            field += 4;
            if (field > end) return;
        }
        if (field + 0x18 <= end && std::memcmp(stream + field, "LAME", 4) == 0) {
            const std::uint32_t delay = (std::uint32_t{stream[field + 0x15]} << 4u) | (stream[field + 0x16] >> 4u);
            const std::uint32_t padding = ((std::uint32_t{stream[field + 0x16]} & 0x0Fu) << 8u) | stream[field + 0x17];
            if ((flags & 0x01u) && frames > 0) frame->total_samples = frames * frame->samples_per_channel - (delay + padding);
            frame->encoder_delay = frame->samples_per_channel + delay + 529;
            frame->ofl_type = MP3_OFL_LAME;
        }
    } else if (at != 36 && end >= 40 && std::memcmp(stream + 36, "VBRI", 4) == 0) {
        NotImplemented_nid_no_patch("sceAjmDecMp3ParseFrame (VBRI header outside MPEG-1 stereo)");
    } else if (at + 26 <= end && std::memcmp(stream + at, "VBRI", 4) == 0) {
        frame->encoder_delay = ReadBigEndian(stream + at + 6, 2);
        frame->ofl_type = MP3_OFL_VBRI;
        if (frame->frame_size <= streamSize) {
            AjmDecMp3ParseFrame next{};
            if (ParseMp3Header(stream + frame->frame_size, streamSize - static_cast<std::uint32_t>(frame->frame_size), 1, &next) == 0 && next.ofl_type == MP3_OFL_FGH) {
                frame->encoder_delay += next.encoder_delay;
                frame->total_samples = next.total_samples;
                frame->ofl_type = MP3_OFL_VBRI_AND_FGH;
            }
        }
    } else if (at + 10 <= end) {
        while (at + 9 < end && stream[at] != 0xB4u) ++at;
        if (at + 9 >= end) return;
        std::uint8_t crc = 0xFF;
        for (std::size_t i = 0; i < 9; ++i) {
            for (int shift = 7; shift >= 0; --shift) {
                const bool same = ((crc >> 7u) & 1u) == ((stream[at + i] >> shift) & 1u);
                crc = static_cast<std::uint8_t>(same ? (crc << 1u) ^ 0x45u : crc << 1u);
            }
        }
        if (stream[at + 9] != crc) return;
        frame->encoder_delay = ReadBigEndian(stream + at + 1, 2);
        frame->total_samples = ReadBigEndian(stream + at + 3, 4);
        frame->ofl_type = MP3_OFL_FGH;
    }
}

int ParseMp3Header(const std::uint8_t* stream, std::uint32_t streamSize, int parseOfl, AjmDecMp3ParseFrame* frame) {
    if (!stream || streamSize < 4 || !frame) return SCE_AJM_ERROR_INVALID_PARAMETER;
    static constexpr std::uint32_t sampleRates[4][4] = {{11025, 12000, 8000, 0}, {0, 0, 0, 0}, {22050, 24000, 16000, 0}, {44100, 48000, 32000, 0}};
    static constexpr std::uint32_t kbps[4][16] = {
        {0, 8, 16, 24, 32, 40, 48, 56, 64, 0, 0, 0, 0, 0, 0, 0},
        {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0},
        {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0},
    };
    const std::uint32_t header = (std::uint32_t{stream[0]} << 24u) | (std::uint32_t{stream[1]} << 16u) | (std::uint32_t{stream[2]} << 8u) | stream[3];
    const std::uint32_t version = (header >> 19u) & 3u;
    const std::uint32_t sampleRate = sampleRates[version][(header >> 10u) & 3u];
    const std::uint32_t bitrate = kbps[version][(header >> 12u) & 15u] * 1000u;
    const bool valid = (header >> 21u) == 0x7FFu && sampleRate != 0 && bitrate != 0;
    AJM_TRACE("[ajm] parse mp3 frame %02x %02x %02x %02x (%u bytes, parse ofl %d) -> %s, %u Hz, %u bps\n", stream[0], stream[1], stream[2], stream[3], streamSize, parseOfl, valid ? "ok" : "invalid", sampleRate, bitrate);
    if (!valid) return SCE_AJM_ERROR_INVALID_PARAMETER;
    if (parseOfl && ((header >> 17u) & 3u) != 1u) NotImplemented_nid_no_patch("sceAjmDecMp3ParseFrame (original file length lookup outside layer III)");
    if (parseOfl && ((header >> 16u) & 1u) == 0) NotImplemented_nid_no_patch("sceAjmDecMp3ParseFrame (original file length lookup in a CRC-protected frame)");
    const bool mpeg1 = version == 3;
    frame->frame_size = (mpeg1 ? 144u : 72u) * bitrate / sampleRate + ((header >> 9u) & 1u);
    frame->num_channels = ((header >> 6u) & 3u) == 3u ? 1u : 2u;
    frame->samples_per_channel = mpeg1 ? 1152u : 576u;
    frame->bitrate = bitrate;
    frame->sample_rate = sampleRate;
    frame->encoder_delay = 0;
    frame->num_frames = 0;
    frame->total_samples = 0;
    frame->ofl_type = MP3_OFL_NONE;
    if (parseOfl) ParseMp3Ofl(stream, streamSize, header, frame);
    return 0;
}

// MP3, Opus and AAC decode on the host's codecs (platform/media.hpp: AudioToolbox on the Mac); AnyPS5 used
// FFmpeg's libavcodec. The decoders hand back interleaved float PCM in WAVE channel order.
namespace media = rt::platform::media;

std::unique_ptr<media::AudioDecoder> OpenHostDecoder(const media::AudioDecoderConfig& config, const char* what) {
    std::unique_ptr<media::AudioDecoder> decoder;
    const auto status = media::CreateAudioDecoder(config, &decoder);
    if (!status) throw std::runtime_error(std::string("AJM: cannot open the host ") + what + " decoder (" + rt::platform::ErrName(status.err) + ")");
    return decoder;
}

void OpenMp3(Instance& instance) {
    instance.mp3 = OpenHostDecoder({media::AudioCodec::Mp3, 0, 0, {}}, "MP3");
}

void RunMp3(Instance& instance, const JobHeader& job, const AjmBuffer* inputs, const AjmBuffer* outputs) {
    const JobInput input(job, inputs);
    PcmOutputs pcmOutputs(outputs, job.outputCount);
    if (!input.Valid() || !pcmOutputs.Valid()) {
        WriteRunSideband(job, instance, AJM_RESULT_INVALID_PARAMETER, 0, 0, 0, CurrentFormat(instance));
        return;
    }
    const auto encoding = PcmEncoding(instance);
    if (encoding > 2) throw std::runtime_error("AJM MP3: PCM encoding " + std::to_string(encoding) + " is not implemented");
    const std::size_t sampleBytes = encoding == 0 ? sizeof(std::int16_t) : sizeof(std::int32_t);
    std::vector<media::AudioFrame> decoded;
    std::vector<std::uint8_t> pcm;

    std::int32_t result = 0;
    std::size_t consumed = 0;
    std::uint32_t frames = 0;
    if (Resampling(instance)) ResamplerProduce(instance, pcmOutputs, instance.mp3Channels, encoding, sampleBytes);
    while (consumed < input.size()) {
        Mp3Frame frame{};
        if (!ParseMp3Frame(input.data() + consumed, input.size() - consumed, frame)) {
            result |= AJM_RESULT_INVALID_DATA;
            break;
        }
        if (input.size() - consumed < frame.bytes) {
            result |= AJM_RESULT_PARTIAL_INPUT;
            break;
        }
        if (pcmOutputs.Room() < (Resampling(instance) ? 1 : frame.samples) * frame.channels * sampleBytes) {
            if (frames == 0 && pcmOutputs.produced == 0) result |= AJM_RESULT_NOT_ENOUGH_ROOM;
            break;
        }
        decoded.clear();
        if (!instance.mp3->Decode(input.data() + consumed, frame.bytes, decoded)) {
            result |= AJM_RESULT_INVALID_DATA;
            break;
        }
        consumed += frame.bytes;
        ++frames;
        instance.mp3Channels = frame.channels;
        instance.mp3SampleRate = frame.sampleRate;
        instance.mp3Bitrate = frame.bitrate;
        for (const auto& out : decoded) {
            const std::size_t channels = out.channels;
            const std::size_t samples = out.frames;
            pcm.resize(samples * channels * sampleBytes);
            for (std::size_t i = 0; i < samples * channels; ++i) StorePcm(out.pcm[i], pcm.data() + i * sampleBytes, encoding);
            EmitFrame(instance, pcmOutputs, pcm.data(), samples, channels, sampleBytes);
        }
        if ((job.flags & RUN_MULTIPLE_FRAMES) == 0) break;
    }
    if (consumed == input.size() && frames == 0 && pcmOutputs.produced == 0 && result == 0) result |= AJM_RESULT_PARTIAL_INPUT;

    AJM_TRACE("[ajm] instance %u mp3 run flags 0x%llx: %zu input bytes, %zu output bytes -> result 0x%x, %u frames, consumed %zu, produced %zu, %u channels, %u Hz, %u bps, total samples %llu\n", job.instance, static_cast<unsigned long long>(job.flags), input.size(), pcmOutputs.capacity, static_cast<unsigned>(result), frames, consumed, pcmOutputs.produced,
              instance.mp3Channels, instance.mp3SampleRate, instance.mp3Bitrate, static_cast<unsigned long long>(instance.totalDecodedSamples));
    WriteRunSideband(job, instance, result, consumed, pcmOutputs.produced, frames, CurrentFormat(instance));
}
void OpenOpus(Instance& instance) {
    std::vector<std::uint8_t> head;
    if (instance.opusMappingFamily == 1) {
        // RFC 7845 OpusHead with the Vorbis channel mapping (family 1) for 1..8 channels.
        static constexpr std::uint8_t streams[8] = {1, 1, 2, 2, 3, 4, 4, 5};
        static constexpr std::uint8_t coupled[8] = {0, 1, 1, 2, 2, 2, 3, 3};
        static constexpr std::uint8_t mapping[8][8] = {
            {0}, {0, 1}, {0, 2, 1}, {0, 1, 2, 3},
            {0, 4, 1, 2, 3}, {0, 4, 1, 2, 3, 5},
            {0, 4, 1, 2, 3, 5, 6}, {0, 6, 1, 2, 3, 4, 5, 7}
        };
        const std::size_t index = instance.opusChannels - 1;
        head.assign(21 + instance.opusChannels, 0);
        std::memcpy(head.data(), "OpusHead", 8);
        head[8] = 1;
        head[9] = static_cast<std::uint8_t>(instance.opusChannels);
        head[12] = 0x80;
        head[13] = 0xbb;
        head[18] = 1;
        head[19] = streams[index];
        head[20] = coupled[index];
        std::memcpy(head.data() + 21, mapping[index], instance.opusChannels);
    }
    instance.opus = OpenHostDecoder({media::AudioCodec::Opus, 48000, instance.opusChannels, head}, "Opus");
}

std::size_t OpusPacketSamples(const std::uint8_t* packet, std::size_t size) {
    if (size < 1) return 0;
    const std::uint32_t config = packet[0] >> 3u;
    std::size_t frameSamples = 0;
    if (config < 12) frameSamples = (config & 3u) == 0 ? 480 : (config & 3u) == 1 ? 960 : (config & 3u) == 2 ? 1920 : 2880;
    else if (config < 16) frameSamples = (config & 1u) == 0 ? 480 : 960;
    else frameSamples = std::size_t{120} << (config & 3u);
    std::size_t frames = 0;
    switch (packet[0] & 3u) {
    case 0: frames = 1; break;
    case 1:
    case 2: frames = 2; break;
    default:
        if (size < 2) return 0;
        frames = packet[1] & 0x3fu;
        break;
    }
    return frames * frameSamples;
}

void RunOpus(Instance& instance, const JobHeader& job, const AjmBuffer* inputs, const AjmBuffer* outputs) {
    const JobInput input(job, inputs);
    PcmOutputs pcmOutputs(outputs, job.outputCount);
    if (!input.Valid() || !pcmOutputs.Valid()) {
        WriteRunSideband(job, instance, AJM_RESULT_INVALID_PARAMETER, 0, 0, 0, CurrentFormat(instance));
        return;
    }
    const auto encoding = PcmEncoding(instance);
    if (encoding > 2) throw std::runtime_error("AJM Opus: PCM encoding " + std::to_string(encoding) + " is not implemented");
    const std::size_t sampleBytes = encoding == 0 ? sizeof(std::int16_t) : sizeof(std::int32_t);
    std::vector<media::AudioFrame> decodedFrames;
    std::vector<std::uint8_t> pcm;
    const std::size_t channels = instance.opusChannels;

    std::int32_t result = 0;
    std::size_t consumed = 0;
    std::uint32_t frames = 0;
    const std::size_t frameBytes = channels * sampleBytes;
    if (Resampling(instance) && !instance.opusPending.empty()) {
        std::vector<double> values(instance.opusPending.size() / sampleBytes);
        for (std::size_t index = 0; index < values.size(); ++index) values[index] = PcmValue(instance.opusPending.data() + index * sampleBytes, encoding);
        ResamplerPush(instance, values.data(), values.size() / channels, channels);
        instance.opusPending.clear();
    }
    if (Resampling(instance)) ResamplerProduce(instance, pcmOutputs, channels, encoding, sampleBytes);
    if (!instance.opusPending.empty()) {
        const std::size_t bytes = std::min(instance.opusPending.size(), pcmOutputs.Room());
        pcmOutputs.Emit(instance.opusPending.data(), bytes);
        instance.opusPending.erase(instance.opusPending.begin(), instance.opusPending.begin() + static_cast<std::ptrdiff_t>(bytes));
    }
    while (consumed < input.size() && instance.opusPending.empty()) {
        if (frames != 0 && pcmOutputs.Room() < frameBytes) break;
        if (input.size() - consumed < 2) {
            result |= AJM_RESULT_PARTIAL_INPUT;
            break;
        }
        const std::size_t bytes = input[consumed] | (std::size_t{input[consumed + 1]} << 8u);
        if (input.size() - consumed - 2 < bytes) {
            result |= AJM_RESULT_PARTIAL_INPUT;
            break;
        }
        const auto* data = input.data() + consumed + 2;
        const std::size_t samples = OpusPacketSamples(data, bytes);
        if (bytes == 0 || samples == 0) {
            result |= AJM_RESULT_INVALID_DATA;
            break;
        }
        if (pcmOutputs.Room() < frameBytes) {
            if (frames == 0 && pcmOutputs.produced == 0) result |= AJM_RESULT_NOT_ENOUGH_ROOM;
            break;
        }
        decodedFrames.clear();
        if (!instance.opus->Decode(data, bytes, decodedFrames)) {
            result |= AJM_RESULT_INVALID_DATA;
            break;
        }
        consumed += 2 + bytes;
        ++frames;
        for (const auto& decoded : decodedFrames) {
            const auto frameChannels = static_cast<std::size_t>(decoded.channels);
            const auto frameSamples = static_cast<std::size_t>(decoded.frames);
            const auto value = [&](std::size_t sample, std::size_t channel) {
                const std::size_t sourceChannel = std::min(channel, frameChannels - 1);
                return decoded.pcm[sample * frameChannels + sourceChannel];
            };
            std::size_t first = 0;
            std::size_t count = frameSamples;
            if (instance.gapless.skippedSamples < instance.gapless.skipSamples) {
                const std::size_t skip = std::min<std::size_t>(count, instance.gapless.skipSamples - instance.gapless.skippedSamples);
                instance.gapless.skippedSamples = static_cast<std::uint16_t>(instance.gapless.skippedSamples + skip);
                first += skip;
                count -= skip;
            }
            if (instance.gapless.totalSamples != 0) {
                const std::uint64_t remaining = instance.gapless.totalSamples > instance.totalDecodedSamples ? instance.gapless.totalSamples - instance.totalDecodedSamples : 0;
                count = static_cast<std::size_t>(std::min<std::uint64_t>(count, remaining));
            }
            instance.totalDecodedSamples += count;
            if (Resampling(instance)) {
                std::vector<double> values(count * channels);
                for (std::size_t sample = 0; sample < count; ++sample) {
                    for (std::size_t channel = 0; channel < channels; ++channel) values[sample * channels + channel] = value(first + sample, channel);
                }
                ResamplerPush(instance, values.data(), count, channels);
                ResamplerProduce(instance, pcmOutputs, channels, encoding, sampleBytes);
            } else {
                pcm.assign(count * frameBytes, 0);
                for (std::size_t sample = 0; sample < count; ++sample) {
                    for (std::size_t channel = 0; channel < channels; ++channel) StorePcm(value(first + sample, channel), pcm.data() + (sample * channels + channel) * sampleBytes, encoding);
                }
                const std::size_t fits = std::min(pcm.size(), pcmOutputs.Room() / frameBytes * frameBytes);
                pcmOutputs.Emit(pcm.data(), fits);
                instance.opusPending.insert(instance.opusPending.end(), pcm.begin() + static_cast<std::ptrdiff_t>(fits), pcm.end());
            }
        }
        if ((job.flags & RUN_MULTIPLE_FRAMES) == 0) break;
    }
    if (consumed == input.size() && frames == 0 && pcmOutputs.produced == 0 && result == 0) result |= AJM_RESULT_PARTIAL_INPUT;

    AJM_TRACE("[ajm] instance %u opus run flags 0x%llx: %zu input bytes, %zu output bytes -> result 0x%x, %u frames, consumed %zu, produced %zu, total samples %llu\n", job.instance, static_cast<unsigned long long>(job.flags), input.size(), pcmOutputs.capacity, static_cast<unsigned>(result), frames, consumed, pcmOutputs.produced, static_cast<unsigned long long>(instance.totalDecodedSamples));
    WriteRunSideband(job, instance, result, consumed, pcmOutputs.produced, frames, CurrentFormat(instance));
}

std::uint32_t InstanceChannels(const Instance& instance) {
    return static_cast<std::uint32_t>((instance.flags >> 3u) & 0xFu);
}

std::uint32_t AacRawChannels(const Instance& instance) {
    const std::uint32_t channels = InstanceChannels(instance);
    return channels == 0 ? 2 : channels;
}

std::uint32_t AacDelayFrames(const Instance& instance) {
    return (instance.flags & M4AAC_ENABLE_NONDELAY_OUTPUT) ? 0 : M4AAC_DELAY_FRAMES;
}

void OpenAac(Instance& instance) {
    // Raw access units carry no header: the decoder gets the AudioSpecificConfig (AAC LC, the configured
    // frequency index and channel count). ADTS input configures itself from each frame's header.
    std::vector<std::uint8_t> config;
    if (instance.aacConfig == M4AAC_CONFIG_RAW) config = media::AacAudioSpecificConfig(2, instance.aacFrequencyIndex, AacRawChannels(instance));
    instance.aac = OpenHostDecoder({media::AudioCodec::Aac, instance.aacConfig == M4AAC_CONFIG_RAW ? media::AacSampleRate(instance.aacFrequencyIndex) : 0,
                                    AacRawChannels(instance), config}, "AAC");
}

std::int32_t InitializeAac(Instance& instance, const std::uint8_t* parameters, std::uint64_t size) {
    if (size < 8) return AJM_RESULT_INVALID_PARAMETER;
    std::uint32_t config = 0;
    std::uint32_t frequencyIndex = 0;
    std::memcpy(&config, parameters, sizeof(config));
    std::memcpy(&frequencyIndex, parameters + 4, sizeof(frequencyIndex));
    if (config != M4AAC_CONFIG_ADTS && config != M4AAC_CONFIG_RAW) return AJM_RESULT_INVALID_PARAMETER;
    if (config == M4AAC_CONFIG_RAW && frequencyIndex >= 12) return AJM_RESULT_INVALID_PARAMETER;
    const std::uint32_t rawChannels = AacRawChannels(instance);
    if (config == M4AAC_CONFIG_RAW && rawChannels != 1 && rawChannels != 2 && rawChannels != 6) throw std::runtime_error("AJM M4AAC: raw initialization of an instance created for " + std::to_string(rawChannels) + " channels is not implemented (only 1, 2 and 6)");
    instance.aacConfig = config;
    instance.aacFrequencyIndex = frequencyIndex;
    OpenAac(instance);
    instance.aacChannels = 0;
    instance.aacSampleRate = 0;
    instance.aacBitrate = 0;
    instance.aacFrameSamples = 0;
    instance.aacHeaac = false;
    instance.aacDelayFrames = AacDelayFrames(instance);
    instance.initialized = true;
    instance.totalDecodedSamples = 0;
    instance.segmentSamples = 0;
    instance.gapless = {};
    return 0;
}

struct AdtsHeader {
    std::size_t frameBytes;
    std::uint32_t profile;
    std::uint32_t frequencyIndex;
    std::uint32_t channelConfig;
    std::uint32_t rawBlocks;
};

constexpr std::size_t ADTS_HEADER_BYTES = 7;

bool ParseAdtsHeader(const std::uint8_t* data, AdtsHeader& header) {
    if (data[0] != 0xFFu || (data[1] & 0xF6u) != 0xF0u) return false;
    header.profile = data[2] >> 6u;
    header.frequencyIndex = (data[2] >> 2u) & 0xFu;
    header.channelConfig = ((data[2] & 1u) << 2u) | (data[3] >> 6u);
    header.frameBytes = ((std::size_t{data[3]} & 3u) << 11u) | (std::size_t{data[4]} << 3u) | (data[5] >> 5u);
    header.rawBlocks = data[6] & 3u;
    return header.frameBytes >= ((data[1] & 1u) ? ADTS_HEADER_BYTES : ADTS_HEADER_BYTES + 2);
}

std::size_t EmittedSamples(const Instance& instance, std::size_t samples) {
    if (instance.gapless.skippedSamples < instance.gapless.skipSamples) samples -= std::min<std::size_t>(samples, instance.gapless.skipSamples - instance.gapless.skippedSamples);
    if (instance.gapless.totalSamples != 0) {
        const std::uint64_t remaining = instance.gapless.totalSamples > instance.segmentSamples ? instance.gapless.totalSamples - instance.segmentSamples : 0;
        samples = static_cast<std::size_t>(std::min<std::uint64_t>(samples, remaining));
    }
    return samples;
}

// Mono, stereo and 5.1 (the host decoders deliver 5.1 in WAVE order L R C LFE Ls Rs, the SDK's order).
bool AacLayoutImplemented(std::uint32_t channels) {
    return channels == 1 || channels == 2 || channels == 6;
}

std::size_t AdtsFrameBytes(const Instance& instance, const std::uint8_t* data) {
    AdtsHeader header{};
    if (!ParseAdtsHeader(data, header)) throw std::runtime_error("AJM M4AAC: the input at the consumed offset is not an ADTS frame header (resynchronization is not implemented)");
    if (header.profile != 1) throw std::runtime_error("AJM M4AAC: ADTS profile " + std::to_string(header.profile) + " is not implemented (only AAC LC)");
    if (header.rawBlocks != 0) throw std::runtime_error("AJM M4AAC: ADTS frames with more than one raw data block are not implemented");
    if (header.frequencyIndex >= 12) throw std::runtime_error("AJM M4AAC: ADTS sampling frequency index " + std::to_string(header.frequencyIndex) + " is not implemented");
    if (header.channelConfig != 1 && header.channelConfig != 2 && header.channelConfig != 6) throw std::runtime_error("AJM M4AAC: ADTS channel configuration " + std::to_string(header.channelConfig) + " is not implemented (only 1, 2 and 6)");
    const std::uint32_t limit = InstanceChannels(instance);
    if (limit != 0 && header.channelConfig > limit) throw std::runtime_error("AJM M4AAC: an ADTS stream of " + std::to_string(header.channelConfig) + " channels on an instance created for " + std::to_string(limit) + " is not implemented");
    return header.frameBytes;
}

void RunAac(Instance& instance, const JobHeader& job, const AjmBuffer* inputs, const AjmBuffer* outputs) {
    const bool raw = instance.aacConfig == M4AAC_CONFIG_RAW;
    if (raw && (job.flags & RUN_MULTIPLE_FRAMES)) throw std::runtime_error("AJM M4AAC: RUN_MULTIPLE_FRAMES on raw input is not implemented (a raw access unit carries no length)");
    const JobInput input(job, inputs);
    PcmOutputs pcmOutputs(outputs, job.outputCount);
    if (!input.Valid() || !pcmOutputs.Valid()) {
        WriteRunSideband(job, instance, AJM_RESULT_INVALID_PARAMETER, 0, 0, 0, CurrentFormat(instance));
        return;
    }
    const auto encoding = PcmEncoding(instance);
    if (encoding > 2) throw std::runtime_error("AJM M4AAC: PCM encoding " + std::to_string(encoding) + " is not implemented");
    const std::size_t sampleBytes = encoding == 0 ? sizeof(std::int16_t) : sizeof(std::int32_t);
    std::vector<media::AudioFrame> decodedFrames;
    std::vector<std::uint8_t> pcm;

    std::int32_t result = 0;
    std::size_t consumed = 0;
    std::uint32_t frames = 0;
    if (Resampling(instance)) ResamplerProduce(instance, pcmOutputs, instance.aacChannels, encoding, sampleBytes);
    while (consumed < input.size()) {
        const std::uint8_t* data = input.data() + consumed;
        const std::size_t available = input.size() - consumed;
        if (!raw && available < ADTS_HEADER_BYTES) {
            result |= AJM_RESULT_PARTIAL_INPUT;
            break;
        }
        const std::size_t frameBytes = raw ? available : AdtsFrameBytes(instance, data);
        if (available < frameBytes) {
            result |= AJM_RESULT_PARTIAL_INPUT;
            break;
        }
        const std::size_t frameChannelBytes = instance.aacChannels * sampleBytes;
        if (pcmOutputs.Room() < (Resampling(instance) ? frameChannelBytes : EmittedSamples(instance, instance.aacFrameSamples) * frameChannelBytes)) {
            if (frames == 0 && pcmOutputs.produced == 0) result |= AJM_RESULT_NOT_ENOUGH_ROOM;
            break;
        }
        decodedFrames.clear();
        if (!instance.aac->Decode(data, frameBytes, decodedFrames)) {
            instance.aac->Reset();
            result |= AJM_RESULT_CODEC_ERROR | AJM_RESULT_FATAL;
            break;
        }
        // One access unit decodes to one frame; a host decoder may hold one back for its delay, so the
        // pieces it returns are handled in order.
        for (const auto& decoded : decodedFrames) {
            if (!AacLayoutImplemented(decoded.channels)) throw std::runtime_error("AJM M4AAC: a decoded layout of " + std::to_string(decoded.channels) + " channels is not implemented (only mono, stereo and 5.1)");
            const bool heaac = decoded.aac_object_type == 5 || decoded.aac_object_type == 29;
            if (heaac && (instance.flags & M4AAC_ENABLE_SBR_DECODE) == 0) throw std::runtime_error("AJM M4AAC: an HE-AAC (SBR or PS) stream on an instance without ENABLE_SBR_DECODE is not implemented");
            const auto channels = static_cast<std::size_t>(decoded.channels);
            const auto samples = static_cast<std::size_t>(decoded.frames);
            instance.aacChannels = static_cast<std::uint32_t>(channels);
            instance.aacSampleRate = decoded.sample_rate;
            instance.aacFrameSamples = static_cast<std::uint32_t>(samples);
            instance.aacHeaac = heaac;
            instance.aacBitrate = samples == 0 ? 0 : static_cast<std::uint32_t>(std::uint64_t{frameBytes} * 8u * instance.aacSampleRate / samples);
            if (instance.aacDelayFrames == 0) {
                pcm.resize(samples * channels * sampleBytes);
                for (std::size_t i = 0; i < samples * channels; ++i) StorePcm(decoded.pcm[i], pcm.data() + i * sampleBytes, encoding);
                if (!Resampling(instance) && EmittedSamples(instance, samples) * channels * sampleBytes > pcmOutputs.Room()) throw std::runtime_error("AJM M4AAC: a decoded frame of " + std::to_string(samples) + " samples does not fit the " + std::to_string(pcmOutputs.Room()) + " output bytes left (a change of the frame length is not implemented)");
                EmitFrame(instance, pcmOutputs, pcm.data(), samples, channels, sampleBytes);
            }
        }
        if (instance.aacDelayFrames > 0) --instance.aacDelayFrames;
        consumed += frameBytes;
        ++frames;
        if ((job.flags & RUN_MULTIPLE_FRAMES) == 0) break;
    }
    if (consumed == input.size() && frames == 0 && pcmOutputs.produced == 0 && result == 0) result |= AJM_RESULT_PARTIAL_INPUT;

    AJM_TRACE("[ajm] instance %u m4aac run flags 0x%llx: %zu input bytes, %zu output bytes -> result 0x%x, %u frames, consumed %zu, produced %zu, %u channels, %u Hz, %u bps, heaac %d, total samples %llu\n", job.instance, static_cast<unsigned long long>(job.flags), input.size(), pcmOutputs.capacity, static_cast<unsigned>(result), frames, consumed, pcmOutputs.produced,
              instance.aacChannels, instance.aacSampleRate, instance.aacBitrate, instance.aacHeaac ? 1 : 0, static_cast<unsigned long long>(instance.totalDecodedSamples));
    WriteRunSideband(job, instance, result, consumed, pcmOutputs.produced, frames, CurrentFormat(instance));
}

void ClearContext(Instance& instance) {
    instance.totalDecodedSamples = 0;
    instance.segmentSamples = 0;
    instance.gapless.skippedSamples = 0;
    if (HasAt9Decoder(instance) && instance.initialized) ResetDecoder(instance);
    if (instance.mp3) instance.mp3->Reset();
    if (instance.opus) instance.opus->Reset();
    if (instance.aac) {
        instance.aac->Reset();
        instance.aacDelayFrames = AacDelayFrames(instance);
    }
    instance.opusPending.clear();
    ClearResampler(instance);
}

void CheckAacFlags(std::uint64_t flags) {
    if ((flags >> 32u) & ~((M4AAC_ENABLE_SBR_DECODE | M4AAC_ENABLE_NONDELAY_OUTPUT | M4AAC_SURROUND_INTERLEAVE_ORDERS) >> 32u)) NotImplemented_nid_no_patch("sceAjmInstanceCreate (M4AAC codec flags other than ENABLE_SBR_DECODE, ENABLE_NONDELAY_OUTPUT and the surround interleave orders)");
}

std::size_t ControlInitializeSize(std::uint32_t codec) {
    switch (codec) {
    case CODEC_MP3: return 0;
    case CODEC_AT9: return 8;
    case CODEC_M4AAC: return 8;
    case CODEC_OPUS: return 12;
    default: NotImplemented_nid_no_patch("sceAjmBatchJobControl (INITIALIZE for a codec other than MP3, ATRAC9, M4AAC and Opus)"); return 0;
    }
}

void Control(Instance& instance, const JobHeader& job, const AjmBuffer* inputs) {
    const auto* input = job.inputCount ? static_cast<const std::uint8_t*>(inputs[0].ptr) : nullptr;
    const std::size_t inputSize = job.inputCount ? inputs[0].size : 0;
    const std::size_t gaplessSize = (job.flags & SIDEBAND_GAPLESS_DECODE) ? sizeof(SidebandGaplessDecode) : 0;
    const std::size_t initializeSize = (job.flags & CONTROL_INITIALIZE) ? ControlInitializeSize(instance.codec) : 0;
    if (inputSize != gaplessSize + initializeSize) NotImplemented_nid_no_patch("sceAjmBatchJobControl (sideband input size other than the gapless decode and the codec's initialize parameters)");
    std::int32_t result = 0;
    if (job.flags & CONTROL_RESET) ClearContext(instance);
    if (job.flags & CONTROL_INITIALIZE) result = InitializeInstance(instance, input + gaplessSize, initializeSize);
    if (gaplessSize) {
        SidebandGaplessDecode gapless{};
        std::memcpy(&gapless, input, sizeof(gapless));
        instance.gapless.totalSamples = gapless.totalSamples;
        instance.gapless.skipSamples = gapless.skipSamples;
    }
    AJM_TRACE("[ajm] instance %u control flags 0x%llx: %zu sideband input bytes -> result 0x%x, gapless total %u skip %u skipped %u\n", job.instance, static_cast<unsigned long long>(job.flags), inputSize, static_cast<unsigned>(result), instance.gapless.totalSamples, instance.gapless.skipSamples, instance.gapless.skippedSamples);
    WriteResult(job.sideband, job.sidebandSize, result);
}

std::size_t HeldSamples(const Instance& instance) {
    const std::size_t channels = instance.codec == CODEC_OPUS ? instance.opusChannels : instance.codec == CODEC_MP3 ? instance.mp3Channels : instance.codec == CODEC_M4AAC ? instance.aacChannels : static_cast<std::size_t>(std::max(0, instance.info.channels));
    if (Resampling(instance)) return ResamplerHeld(instance, channels);
    const std::size_t sampleBytes = PcmEncoding(instance) == 0 ? sizeof(std::int16_t) : sizeof(std::int32_t);
    return channels == 0 ? 0 : instance.opusPending.size() / (channels * sampleBytes);
}

void Execute(const JobHeader& job, const AjmBuffer* inputs, const AjmBuffer* outputs) {
    if (job.kind == JobKind::GetStatistics) {
        AJM_TRACE("[ajm] statistics job: sideband %llu bytes\n", static_cast<unsigned long long>(job.sidebandSize));
        // There is no ACP device behind the native host backend.  Keep the
        // documented placeholder behavior until real engine statistics are
        // grounded by an implementation or title evidence.
        if (job.sideband && job.sidebandSize) std::memset(job.sideband, 0, std::min<std::uint64_t>(job.sidebandSize, 24));
        return;
    }
    std::lock_guard lock(g_lock);
    auto* instance = Find(job.instance);
    if (!instance) {
        AJM_TRACE("[ajm] job kind %u on unknown instance %u\n", static_cast<unsigned>(job.kind), job.instance);
        WriteResult(job.sideband, job.sidebandSize, AJM_RESULT_INVALID_PARAMETER);
        return;
    }
    switch (job.kind) {
    case JobKind::Initialize: {
        const std::int32_t result = InitializeInstance(*instance, job.parameters, job.parameterSize);
        AJM_TRACE("[ajm] instance %u initialize: %llu parameter bytes (%02x %02x %02x %02x %02x %02x %02x %02x), sideband %llu bytes -> result 0x%x, %d channels, %d Hz, superframe %d bytes (%d frames of %d samples)\n", job.instance, static_cast<unsigned long long>(job.parameterSize), job.parameters[0], job.parameters[1], job.parameters[2], job.parameters[3], job.parameters[4], job.parameters[5], job.parameters[6], job.parameters[7], static_cast<unsigned long long>(job.sidebandSize), static_cast<unsigned>(result), instance->info.channels, instance->info.samplingRate, instance->info.superframeSize, instance->info.framesInSuperframe, instance->info.frameSamples);
        WriteResult(job.sideband, job.sidebandSize, result);
        break;
    }
    case JobKind::ClearContext:
        AJM_TRACE("[ajm] instance %u clear context (sideband %llu bytes)\n", job.instance, static_cast<unsigned long long>(job.sidebandSize));
        ClearContext(*instance);
        WriteResult(job.sideband, job.sidebandSize, 0);
        break;
    case JobKind::SetGaplessDecode: {
        SidebandGaplessDecode gapless{};
        std::memcpy(&gapless, job.parameters, sizeof(gapless));
        AJM_TRACE("[ajm] instance %u set gapless decode: total %u, skip %u, reset %llu (sideband %llu bytes)\n", job.instance, gapless.totalSamples, gapless.skipSamples, static_cast<unsigned long long>(job.flags), static_cast<unsigned long long>(job.sidebandSize));
        instance->gapless.totalSamples = gapless.totalSamples;
        instance->gapless.skipSamples = gapless.skipSamples;
        if (job.flags) {
            instance->gapless.skippedSamples = 0;
            instance->segmentSamples = 0;
        }
        WriteResult(job.sideband, job.sidebandSize, 0);
        break;
    }
    case JobKind::Control:
        Control(*instance, job, inputs);
        break;
    case JobKind::SetResampleParameters:
        std::memcpy(&instance->resampler.ratio, job.parameters, sizeof(instance->resampler.ratio));
        AJM_TRACE("[ajm] instance %u set resample ratio %f\n", job.instance, static_cast<double>(instance->resampler.ratio));
        WriteResult(job.sideband, job.sidebandSize, 0);
        break;
    case JobKind::GetResampleInfo: {
        const SidebandResampleInfo resample{instance->resampler.ratio, static_cast<std::int32_t>(HeldSamples(*instance)), {}};
        WriteResult(job.sideband, job.sidebandSize, 0);
        if (job.sideband && job.sidebandSize >= sizeof(SidebandResult) + sizeof(resample)) std::memcpy(static_cast<std::uint8_t*>(job.sideband) + sizeof(SidebandResult), &resample, sizeof(resample));
        break;
    }
    case JobKind::Run:
        if (!instance->initialized) {
            AJM_TRACE("[ajm] instance %u run before initialize\n", job.instance);
            WriteResult(job.sideband, job.sidebandSize, AJM_RESULT_NOT_INITIALIZED);
        } else if (instance->codec != CODEC_AT9 && instance->codec != CODEC_MP3 && instance->codec != CODEC_M4AAC && instance->codec != CODEC_OPUS) {
            throw std::runtime_error("AJM: decoding codec " + std::to_string(instance->codec) + " is not implemented");
        } else if ((job.flags & RUN_GET_CODEC_INFO) && (job.flags & RUN_MULTIPLE_FRAMES)) {
            NotImplemented_nid_no_patch("AJM run job with both RUN_GET_CODEC_INFO and RUN_MULTIPLE_FRAMES (sideband order)");
        } else if ((job.flags & RUN_GET_CODEC_INFO) && instance->codec != CODEC_AT9 && instance->codec != CODEC_M4AAC) {
            NotImplemented_nid_no_patch("AJM RUN_GET_CODEC_INFO for a codec other than ATRAC9 and M4AAC");
        } else if (job.inputCount == 0 && job.outputCount == 0) {
            AJM_TRACE("[ajm] instance %u run flags 0x%llx without buffers, sideband %llu bytes\n", job.instance, static_cast<unsigned long long>(job.flags), static_cast<unsigned long long>(job.sidebandSize));
            WriteRunSideband(job, *instance, 0, 0, 0, 0, CurrentFormat(*instance));
        } else if (instance->codec == CODEC_AT9) {
            RunAt9(*instance, job, inputs, outputs);
        } else if (instance->codec == CODEC_MP3) {
            RunMp3(*instance, job, inputs, outputs);
        } else if (instance->codec == CODEC_M4AAC) {
            RunAac(*instance, job, inputs, outputs);
        } else {
            RunOpus(*instance, job, inputs, outputs);
        }
        break;
    default:
        AJM_TRACE("[ajm] instance %u unknown job kind %u\n", job.instance, static_cast<unsigned>(job.kind));
        WriteResult(job.sideband, job.sidebandSize, AJM_RESULT_INVALID_PARAMETER);
        break;
    }
}

}

extern "C" {

int APS5_VABI sceAjmInitialize(int64_t reserved, uint32_t* context) {
    (void)reserved;
    if (!context) return SCE_AJM_ERROR_INVALID_PARAMETER;
    *context = g_nextContext.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

int APS5_VABI sceAjmFinalize(uint32_t context) {
    (void)context;
    return 0;
}

int APS5_VABI sceAjmModuleRegister(uint32_t context, uint32_t codec, int64_t reserved) {
    (void)context;
    (void)codec;
    (void)reserved;
    return 0;
}

int APS5_VABI sceAjmModuleUnregister(uint32_t context, uint32_t codec) {
    (void)context;
    (void)codec;
    return 0;
}

int APS5_VABI sceAjmMemoryRegister(uint32_t context, void* ptr, size_t pages) {
    (void)context;
    (void)ptr;
    (void)pages;
    return 0;
}

int APS5_VABI sceAjmMemoryUnregister(uint32_t context, void* ptr) {
    (void)context;
    (void)ptr;
    return 0;
}

int APS5_VABI sceAjmInstanceCreate(uint32_t context, uint32_t codec, uint64_t flags, uint32_t* instance) {
    (void)context;
    if (!instance) return SCE_AJM_ERROR_INVALID_PARAMETER;
    auto created = std::make_unique<Instance>();
    created->codec = codec;
    created->flags = flags;
    if (codec == CODEC_MP3) {
        OpenMp3(*created);
        created->initialized = true;
    }
    if (codec == CODEC_M4AAC) CheckAacFlags(flags);
    const std::uint32_t id = (codec << 14) | (g_nextInstance.fetch_add(1, std::memory_order_relaxed) & 0x3FFF);
    std::lock_guard lock(g_lock);
    g_instances[id] = std::move(created);
    *instance = id;
    AJM_TRACE("[ajm] instance create: context %u, codec %u, flags 0x%llx -> instance %u\n", context, codec, static_cast<unsigned long long>(flags), id);
    return 0;
}

int APS5_VABI sceAjmInstanceDestroy(uint32_t context, uint32_t instance) {
    (void)context;
    AJM_TRACE("[ajm] instance %u destroy\n", instance);
    std::lock_guard lock(g_lock);
    return g_instances.erase(instance) ? 0 : SCE_AJM_ERROR_INVALID_INSTANCE;
}

int APS5_VABI sceAjmDecAt9ParseConfigData(const void* config_data, AjmDecAt9ConfigDataInfo* config_info) {
    if (!config_data || !config_info) return SCE_AJM_ERROR_INVALID_PARAMETER;
    std::uint8_t config[ATRAC9_CONFIG_DATA_SIZE];
    std::memcpy(config, config_data, sizeof(config));
    Atrac9CodecInfo info{};
    const bool valid = DescribeAt9Config(config, info);
    AJM_TRACE("[ajm] parse config %02x %02x %02x %02x -> %s, %d channels, %d Hz, superframe %d bytes (%d frames of %d samples)\n", config[0], config[1], config[2], config[3], valid ? "ok" : "invalid", info.channels, info.samplingRate, info.superframeSize, info.framesInSuperframe, info.frameSamples);
    if (!valid) return SCE_AJM_ERROR_INVALID_PARAMETER;
    config_info->channels = static_cast<std::uint32_t>(info.channels);
    config_info->sample_rate = static_cast<std::uint32_t>(info.samplingRate);
    config_info->frame_samples_per_channel = static_cast<std::uint32_t>(info.frameSamples);
    config_info->superframe_samples_per_channel = static_cast<std::uint32_t>(info.frameSamples * info.framesInSuperframe);
    config_info->superframe_size = static_cast<std::uint32_t>(info.superframeSize);
    return 0;
}

int APS5_VABI sceAjmDecMp3ParseFrame(const uint8_t* stream, uint32_t streamSize, int parseOfl, AjmDecMp3ParseFrame* frame) {
    return ParseMp3Header(stream, streamSize, parseOfl, frame);
}

int APS5_VABI sceAjmBatchInitialize(void* buffer, size_t size, AjmBatchInfo* info) {
    if (!buffer || !info) return SCE_AJM_ERROR_INVALID_PARAMETER;
    info->p_buffer = buffer;
    info->offset = 0;
    info->size = size;
    return 0;
}

int APS5_VABI sceAjmBatchJobInitialize(AjmBatchInfo* info, uint32_t instance, const void* codec_parameters, size_t codec_parameters_size, void* result) {
    if (codec_parameters_size > sizeof(JobHeader::parameters) || (codec_parameters_size != 0 && codec_parameters == nullptr)) return SCE_AJM_ERROR_INVALID_PARAMETER;
    auto header = MakeHeader(JobKind::Initialize, instance, result, sizeof(SidebandResult));
    header.parameterSize = codec_parameters_size;
    if (header.parameterSize) std::memcpy(header.parameters, codec_parameters, header.parameterSize);
    return Append(info, header, nullptr, nullptr);
}

int APS5_VABI sceAjmBatchJobClearContext(AjmBatchInfo* info, uint32_t instance, void* result) {
    return Append(info, MakeHeader(JobKind::ClearContext, instance, result, sizeof(SidebandResult)), nullptr, nullptr);
}

int APS5_VABI sceAjmBatchJobSetGaplessDecode(AjmBatchInfo* info, uint32_t instance, const void* gapless_decode, int reset, void* result) {
    if (gapless_decode == nullptr) return SCE_AJM_ERROR_INVALID_PARAMETER;
    auto header = MakeHeader(JobKind::SetGaplessDecode, instance, result, sizeof(SidebandResult));
    std::memcpy(header.parameters, gapless_decode, sizeof(SidebandGaplessDecode));
    header.parameterSize = sizeof(SidebandGaplessDecode);
    header.flags = reset ? 1 : 0;
    return Append(info, header, nullptr, nullptr);
}

int APS5_VABI sceAjmBatchJobControl(AjmBatchInfo* info, uint32_t instance, uint64_t flags, const void* sideband_input, size_t sideband_input_size, void* sideband_output, size_t sideband_output_size) {
    constexpr std::uint64_t supported = CONTROL_RESET | CONTROL_INITIALIZE | SIDEBAND_GAPLESS_DECODE;
    if (flags == 0 || (flags & ~supported) != 0) NotImplemented_nid_no_patch("sceAjmBatchJobControl (flags other than a combination of RESET, INITIALIZE and SIDEBAND_GAPLESS_DECODE)");
    if ((flags & SIDEBAND_GAPLESS_DECODE) != 0 && (flags & CONTROL_RESET) == 0) NotImplemented_nid_no_patch("sceAjmBatchJobControl (SIDEBAND_GAPLESS_DECODE without RESET)");
    if (sideband_output_size != sizeof(SidebandResult)) NotImplemented_nid_no_patch("sceAjmBatchJobControl (sideband output other than the 8-byte result)");
    if (sideband_input_size != 0 && !sideband_input) NotImplemented_nid_no_patch("sceAjmBatchJobControl (null sideband input)");
    auto header = MakeHeader(JobKind::Control, instance, sideband_output, sideband_output_size);
    header.flags = flags;
    header.inputCount = sideband_input_size != 0 ? 1 : 0;
    const AjmBuffer input{const_cast<void*>(sideband_input), sideband_input_size};
    return Append(info, header, &input, nullptr);
}

int APS5_VABI sceAjmBatchJobRunSplit(AjmBatchInfo* info, uint32_t instance, uint64_t flags, const AjmBuffer* input_buffers, size_t input_buffers_num, const AjmBuffer* output_buffers, size_t output_buffers_num, void* sideband_output, size_t sideband_output_size) {
    if (!ValidBufferList(input_buffers, input_buffers_num) || !ValidBufferList(output_buffers, output_buffers_num) ||
        input_buffers_num > std::numeric_limits<std::uint32_t>::max() || output_buffers_num > std::numeric_limits<std::uint32_t>::max()) return SCE_AJM_ERROR_INVALID_PARAMETER;
    auto header = MakeHeader(JobKind::Run, instance, sideband_output, sideband_output_size);
    header.flags = flags;
    header.inputCount = static_cast<std::uint32_t>(input_buffers_num);
    header.outputCount = static_cast<std::uint32_t>(output_buffers_num);
    return Append(info, header, input_buffers, output_buffers);
}

int APS5_VABI sceAjmBatchJobRun(AjmBatchInfo* info, uint32_t instance, uint64_t flags, const void* data_input, size_t data_input_size, void* data_output, size_t data_output_size, void* sideband_output, size_t sideband_output_size) {
    const AjmBuffer input{const_cast<void*>(data_input), data_input_size};
    const AjmBuffer output{data_output, data_output_size};
    return sceAjmBatchJobRunSplit(info, instance, flags, &input, 1, &output, 1, sideband_output, sideband_output_size);
}

int APS5_VABI sceAjmBatchJobSetResampleParameters(AjmBatchInfo* info, uint32_t instance, float ratio, uint32_t flags, void* result) {
    (void)flags;
    if (!std::isfinite(ratio) || ratio <= 0.0f) return SCE_AJM_ERROR_INVALID_PARAMETER;
    auto header = MakeHeader(JobKind::SetResampleParameters, instance, result, sizeof(SidebandResult));
    std::memcpy(header.parameters, &ratio, sizeof(ratio));
    header.parameterSize = sizeof(ratio);
    return Append(info, header, nullptr, nullptr);
}

int APS5_VABI sceAjmBatchJobSetResampleParametersEx(AjmBatchInfo* info, uint32_t instance, float ratio_start, float ratio_change_per_sample, uint32_t flags, void* result) {
    if (ratio_change_per_sample != 0.0f) throw std::runtime_error("sceAjmBatchJobSetResampleParametersEx: a ratio change per sample is unsupported");
    return sceAjmBatchJobSetResampleParameters(info, instance, ratio_start, flags, result);
}

int APS5_VABI sceAjmBatchJobGetResampleInfo(AjmBatchInfo* info, uint32_t instance, void* result) {
    return Append(info, MakeHeader(JobKind::GetResampleInfo, instance, result, sizeof(SidebandResult) + sizeof(SidebandResampleInfo)), nullptr, nullptr);
}

int APS5_VABI sceAjmBatchJobDecode(AjmBatchInfo* info, uint32_t instance, const void* bitstream_input, size_t bitstream_input_size, void* pcm_output, size_t pcm_output_size, void* result) {
    return sceAjmBatchJobRun(info, instance, SIDEBAND_STREAM, bitstream_input, bitstream_input_size, pcm_output, pcm_output_size, result, sizeof(SidebandResult) + sizeof(SidebandStream));
}

int APS5_VABI sceAjmBatchJobDecodeSplit(AjmBatchInfo* info, uint32_t instance, const AjmBuffer* input_buffers, size_t input_buffers_num, const AjmBuffer* output_buffers, size_t output_buffers_num, void* result) {
    return sceAjmBatchJobRunSplit(info, instance, SIDEBAND_STREAM, input_buffers, input_buffers_num, output_buffers, output_buffers_num, result, sizeof(SidebandResult) + sizeof(SidebandStream));
}

int APS5_VABI sceAjmBatchJobDecodeSingle(AjmBatchInfo* info, uint32_t instance, const void* bitstream_input, size_t bitstream_input_size, void* pcm_output, size_t pcm_output_size, void* result) {
    return sceAjmBatchJobRun(info, instance, SIDEBAND_STREAM, bitstream_input, bitstream_input_size, pcm_output, pcm_output_size, result, sizeof(SidebandResult) + sizeof(SidebandStream));
}

int APS5_VABI sceAjmBatchJobGetGaplessDecode(AjmBatchInfo* info, uint32_t instance, void* result) {
    return sceAjmBatchJobRunSplit(info, instance, SIDEBAND_GAPLESS_DECODE, nullptr, 0, nullptr, 0, result, sizeof(SidebandResult) + sizeof(SidebandGaplessDecode));
}

int APS5_VABI sceAjmBatchJobGetInfo(AjmBatchInfo* info, uint32_t instance, void* result) {
    return sceAjmBatchJobRunSplit(info, instance, SIDEBAND_FORMAT, nullptr, 0, nullptr, 0, result, sizeof(SidebandResult) + sizeof(SidebandFormat));
}

int APS5_VABI sceAjmBatchJobGetCodecInfo(AjmBatchInfo* info, uint32_t instance, void* result, size_t result_size) {
    return sceAjmBatchJobRunSplit(info, instance, RUN_GET_CODEC_INFO, nullptr, 0, nullptr, 0, result, result_size);
}

int APS5_VABI sceAjmBatchJobGetStatistics(AjmBatchInfo* info, float interval, void* result) {
    (void)interval;
    return Append(info, MakeHeader(JobKind::GetStatistics, 0, result, 24), nullptr, nullptr);
}

int APS5_VABI sceAjmBatchStart(uint32_t context, const AjmBatchInfo* info, int priority, AjmBatchError* error, uint32_t* batch) {
    (void)context;
    (void)priority;
    if (!info || !batch) return SCE_AJM_ERROR_INVALID_PARAMETER;
    if (error) std::memset(error, 0, sizeof(*error));
    AJM_TRACE("[ajm] batch start: context %u, priority %d, %llu of %llu buffer bytes used\n", context, priority, static_cast<unsigned long long>(info->offset), static_cast<unsigned long long>(info->size));
    const auto malformed = [](AjmBatchError* batchError, const void* jobAddress, std::uint64_t commandOffset) {
        if (batchError) {
            std::memset(batchError, 0, sizeof(*batchError));
            batchError->error_code = SCE_AJM_ERROR_MALFORMED_BATCH;
            batchError->job_addr = jobAddress;
            batchError->cmd_offset = commandOffset > std::numeric_limits<std::uint32_t>::max() ? std::numeric_limits<std::uint32_t>::max() : static_cast<std::uint32_t>(commandOffset);
        }
        return SCE_AJM_ERROR_MALFORMED_BATCH;
    };
    if (info->offset > info->size || (info->offset != 0 && info->p_buffer == nullptr)) return malformed(error, info->p_buffer, 0);
    if (info->offset > std::numeric_limits<std::uint32_t>::max()) return malformed(error, info->p_buffer, std::numeric_limits<std::uint32_t>::max());
    const auto* cursor = static_cast<const std::uint8_t*>(info->p_buffer);
    std::uint64_t remaining = info->offset;
    std::uint64_t commandOffset = 0;
    std::vector<AjmBuffer> buffers;
    while (remaining != 0) {
        if (remaining < sizeof(PackedJob)) return malformed(error, cursor, commandOffset);
        PackedJob record;
        std::memcpy(&record, cursor, sizeof(record));
        if (record.bytes < sizeof(record) || record.bytes > remaining) return malformed(error, cursor, commandOffset);
        std::size_t bufferCount = 0;
        std::size_t buffersBytes = 0;
        std::size_t paddedParameterSize = 0;
        if (!CheckedAdd(record.inputCount, record.outputCount, bufferCount) ||
            !CheckedMultiply(bufferCount, sizeof(AjmBuffer), buffersBytes) ||
            !CheckedAdd(record.parameterSize, 7u, paddedParameterSize)) return malformed(error, cursor, commandOffset);
        paddedParameterSize &= ~std::size_t{7};
        const std::size_t payloadBytes = static_cast<std::size_t>(record.bytes) - sizeof(record);
        std::size_t requiredPayload = 0;
        if (!CheckedAdd(buffersBytes, paddedParameterSize, requiredPayload) || record.parameterSize > sizeof(JobHeader::parameters) || requiredPayload > payloadBytes ||
            sizeof(record) + requiredPayload != record.bytes || (record.sidebandSize != 0 && record.sideband == nullptr)) return malformed(error, cursor, commandOffset);
        JobHeader job{};
        job.kind = static_cast<JobKind>(record.kind);
        job.bytes = record.bytes;
        job.instance = record.instance;
        job.flags = record.flags;
        job.sideband = record.sideband;
        job.sidebandSize = record.sidebandSize;
        job.inputCount = record.inputCount;
        job.outputCount = record.outputCount;
        job.parameterSize = record.parameterSize;
        buffers.resize(bufferCount);
        if (!buffers.empty()) std::memcpy(buffers.data(), cursor + sizeof(record), buffersBytes);
        std::size_t inputBytes = 0;
        std::size_t outputBytes = 0;
        const AjmBuffer* outputBuffers = record.outputCount ? buffers.data() + record.inputCount : nullptr;
        if (!CheckedBufferTotal(buffers.data(), record.inputCount, inputBytes) ||
            !CheckedBufferTotal(outputBuffers, record.outputCount, outputBytes)) return malformed(error, cursor, commandOffset);
        if (record.parameterSize) std::memcpy(job.parameters, cursor + sizeof(record) + buffersBytes, record.parameterSize);
        const AjmBuffer* inputs = job.inputCount ? buffers.data() : nullptr;
        const AjmBuffer* outputs = job.outputCount ? buffers.data() + job.inputCount : nullptr;
        Execute(job, inputs, outputs);
        cursor += record.bytes;
        remaining -= record.bytes;
        commandOffset += record.bytes;
    }
    const auto id = g_nextBatch.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard lock(g_batchLock);
        g_batches.insert(id);
    }
    *batch = id;
    return 0;
}

int APS5_VABI sceAjmBatchWait(uint32_t context, uint32_t batch, uint32_t timeout, AjmBatchError* error) {
    (void)context;
    (void)timeout;
    {
        std::lock_guard lock(g_batchLock);
        if (g_batches.erase(batch) == 0) return SCE_AJM_ERROR_INVALID_BATCH;
    }
    if (error) std::memset(error, 0, sizeof(*error));
    return 0;
}

int APS5_VABI sceAjmBatchCancel(uint32_t context, uint32_t batch) {
    if (context == 0 || context >= g_nextContext.load(std::memory_order_relaxed)) return SCE_AJM_ERROR_INVALID_CONTEXT;
    std::lock_guard lock(g_batchLock);
    return g_batches.contains(batch) ? 0 : SCE_AJM_ERROR_INVALID_BATCH;
}

int APS5_VABI sceAjmBatchErrorDump(const AjmBatchInfo* info, AjmBatchError* error) {
    (void)info;
    if (error) std::memset(error, 0, sizeof(*error));
    return 0;
}

const char* APS5_VABI sceAjmStrError(int error) {
    static constexpr const char* names[] = {
        "SCE_AJM_ERROR_UNKNOWN", "SCE_AJM_ERROR_INVALID_CONTEXT", "SCE_AJM_ERROR_INVALID_INSTANCE", "SCE_AJM_ERROR_INVALID_BATCH",
        "SCE_AJM_ERROR_INVALID_PARAMETER", "SCE_AJM_ERROR_OUT_OF_MEMORY", "SCE_AJM_ERROR_OUT_OF_RESOURCES", "SCE_AJM_ERROR_CODEC_NOT_SUPPORTED",
        "SCE_AJM_ERROR_CODEC_ALREADY_REGISTERED", "SCE_AJM_ERROR_CODEC_NOT_REGISTERED", "SCE_AJM_ERROR_WRONG_REVISION_FLAG",
        "SCE_AJM_ERROR_FLAG_NOT_SUPPORTED", "SCE_AJM_ERROR_BUSY", "SCE_AJM_ERROR_BAD_PRIORITY", "SCE_AJM_ERROR_IN_PROGRESS",
        "SCE_AJM_ERROR_RETRY", "SCE_AJM_ERROR_MALFORMED_BATCH", "SCE_AJM_ERROR_JOB_CREATION", "SCE_AJM_ERROR_INVALID_OPCODE",
        "SCE_AJM_ERROR_PRIORITY_VIOLATION", "SCE_AJM_ERROR_BUFFER_TOO_BIG", "SCE_AJM_ERROR_INVALID_ADDRESS", "SCE_AJM_ERROR_CANCELLED",
    };
    if (error == 0) return "SCE_OK";
    const auto code = static_cast<std::uint32_t>(error);
    if (code >= 0x80930001u && code <= 0x80930017u) return names[code - 0x80930001u];
    return "SCE_AJM_ERROR_UNKNOWN";
}

}

// Guest exports under their NIDs (evidence/tools/nid.py of the SDK name).
APS5_EXPORT("NVDXiUesSbA", sceAjmBatchCancel);
APS5_EXPORT("WfAiBW8Wcek", sceAjmBatchErrorDump);
APS5_EXPORT("MmpF1XsQiHw", sceAjmBatchInitialize);
APS5_EXPORT("uJ3m8INuikg", sceAjmBatchJobClearContext);
APS5_EXPORT("7FZsbyVRM4U", sceAjmBatchJobControl);
APS5_EXPORT("39WxhR-ePew", sceAjmBatchJobDecode);
APS5_EXPORT("5LLWbpP5xi8", sceAjmBatchJobDecodeSingle);
APS5_EXPORT("SJ3i0DXP8vg", sceAjmBatchJobDecodeSplit);
APS5_EXPORT("uSrXaxT+oPQ", sceAjmBatchJobGetCodecInfo);
APS5_EXPORT("Esr9db8S1S0", sceAjmBatchJobGetGaplessDecode);
APS5_EXPORT("TBWW4aPfWcA", sceAjmBatchJobGetInfo);
APS5_EXPORT("JkdNCocpu1M", sceAjmBatchJobGetResampleInfo);
APS5_EXPORT("3cAg7xN995U", sceAjmBatchJobGetStatistics);
APS5_EXPORT("ezM2OhNxzck", sceAjmBatchJobInitialize);
APS5_EXPORT("jVCWcthifr8", sceAjmBatchJobRun);
APS5_EXPORT("Z9NVCesiP0Q", sceAjmBatchJobRunSplit);
APS5_EXPORT("SkEwpiu3tZg", sceAjmBatchJobSetGaplessDecode);
APS5_EXPORT("81HsnXFbWS4", sceAjmBatchJobSetResampleParameters);
APS5_EXPORT("5ldnD16rYZw", sceAjmBatchJobSetResampleParametersEx);
APS5_EXPORT("5tOfnaClcqM", sceAjmBatchStart);
APS5_EXPORT("-qLsfDAywIY", sceAjmBatchWait);
APS5_EXPORT("1t3ixYNXyuc", sceAjmDecAt9ParseConfigData);
APS5_EXPORT("eDFeTyi+G3Y", sceAjmDecMp3ParseFrame);
APS5_EXPORT("MHur6qCsUus", sceAjmFinalize);
APS5_EXPORT("dl+4eHSzUu4", sceAjmInitialize);
APS5_EXPORT("AxoDrINp4J8", sceAjmInstanceCreate);
APS5_EXPORT("RbLbuKv8zho", sceAjmInstanceDestroy);
APS5_EXPORT("bkRHEYG6lEM", sceAjmMemoryRegister);
APS5_EXPORT("pIpGiaYkHkM", sceAjmMemoryUnregister);
APS5_EXPORT("Q3dyFuwGn64", sceAjmModuleRegister);
APS5_EXPORT("Wi7DtlLV+KI", sceAjmModuleUnregister);
APS5_EXPORT("AxhcqVv5AYU", sceAjmStrError);
