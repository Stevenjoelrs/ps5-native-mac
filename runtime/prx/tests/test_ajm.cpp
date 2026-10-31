// libSceAjm (prx/libSceAjm/Ajm.cpp): batches of decode jobs for ATRAC9 (LibAtrac9), MP3 and AAC (host
// decoders, platform/media.hpp; FFmpeg on the Linux test host). Fixtures: prx/tests/data (see test_media.cpp);
// the ATRAC9 superframe is the one AnyPS5's Ngs2 tests use (prx/tests/ngs2/Ngs2Atrac9.cpp: config FE 70 07 F0,
// mono, 4 frames of 256 samples in 256 bytes).
#include "minitest.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

#include "SceTypes.hpp"
#include "prx/libc/include/general/VabiMacros.hpp"
#include "third_party/LibAtrac9/src/libatrac9.h"

extern "C" {
int APS5_VABI sceAjmInitialize(int64_t reserved, uint32_t* context);
int APS5_VABI sceAjmFinalize(uint32_t context);
int APS5_VABI sceAjmModuleRegister(uint32_t context, uint32_t codec, int64_t reserved);
int APS5_VABI sceAjmModuleUnregister(uint32_t context, uint32_t codec);
int APS5_VABI sceAjmInstanceCreate(uint32_t context, uint32_t codec, uint64_t flags, uint32_t* instance);
int APS5_VABI sceAjmInstanceDestroy(uint32_t context, uint32_t instance);
int APS5_VABI sceAjmBatchInitialize(void* buffer, size_t size, AjmBatchInfo* info);
int APS5_VABI sceAjmBatchJobInitialize(AjmBatchInfo* info, uint32_t instance, const void* params, size_t size, void* result);
int APS5_VABI sceAjmBatchJobDecode(AjmBatchInfo* info, uint32_t instance, const void* in, size_t inSize, void* out, size_t outSize, void* result);
int APS5_VABI sceAjmBatchJobClearContext(AjmBatchInfo* info, uint32_t instance, void* result);
int APS5_VABI sceAjmBatchJobRunSplit(AjmBatchInfo* info, uint32_t instance, uint64_t flags, const AjmBuffer* inputs, size_t inputCount, const AjmBuffer* outputs, size_t outputCount, void* result, size_t resultSize);
int APS5_VABI sceAjmBatchJobSetGaplessDecode(AjmBatchInfo* info, uint32_t instance, const void* gapless, int reset, void* result);
int APS5_VABI sceAjmBatchStart(uint32_t context, const AjmBatchInfo* info, int priority, AjmBatchError* error, uint32_t* batch);
int APS5_VABI sceAjmBatchWait(uint32_t context, uint32_t batch, uint32_t timeout, AjmBatchError* error);
int APS5_VABI sceAjmDecAt9ParseConfigData(const void* config, AjmDecAt9ConfigDataInfo* info);
const char* APS5_VABI sceAjmStrError(int error);
}

namespace {

constexpr std::uint32_t kMp3 = 0, kAt9 = 1, kAac = 2;
constexpr std::uint64_t kChannels2 = 2ull << 3;   // instance flags: maximum channels (bits 3..6)
constexpr std::uint64_t kFloat = 2ull << 7;       // instance flags: PCM encoding (bits 7..9): 0 s16, 1 s32, 2 float

struct DecodeResult {
    std::int32_t result;
    std::int32_t internalResult;
    std::int32_t inputConsumed;
    std::int32_t outputWritten;
    std::uint64_t totalDecodedSamples;
};

std::vector<std::uint8_t> Fixture(const char* name) {
    const auto path = std::filesystem::path(__FILE__).parent_path() / "data" / name;
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// One batch: optional initialize job, then one decode job; returns the decode sideband.
DecodeResult RunJob(std::uint32_t context, std::uint32_t instance, const void* in, std::size_t inSize, void* out, std::size_t outSize,
                    const void* init = nullptr, std::size_t initSize = 0) {
    alignas(16) static std::uint8_t buffer[4096];
    AjmBatchInfo info{};
    CHECK(sceAjmBatchInitialize(buffer, sizeof(buffer), &info) == 0);
    std::int32_t initResult[2] = {-1, -1};
    if (init != nullptr) CHECK(sceAjmBatchJobInitialize(&info, instance, init, initSize, initResult) == 0);
    DecodeResult result{-1, -1, -1, -1, 0};
    CHECK(sceAjmBatchJobDecode(&info, instance, in, inSize, out, outSize, &result) == 0);
    AjmBatchError error{};
    std::uint32_t batch = 0;
    CHECK(sceAjmBatchStart(context, &info, 0, &error, &batch) == 0);
    CHECK(sceAjmBatchWait(context, batch, 0xFFFFFFFFu, &error) == 0);
    if (init != nullptr) CHECK(initResult[0] == 0);
    return result;
}

double ToneHz(const std::vector<float>& left, std::uint32_t rate, double* peak) {
    *peak = 0;
    for (float v : left) *peak = std::max(*peak, static_cast<double>(std::fabs(v)));
    std::size_t first = 0, last = 0, crossings = 0;
    for (std::size_t i = 1; i < left.size(); ++i) {
        if ((left[i - 1] < 0) != (left[i] < 0) && std::fabs(left[i - 1] - left[i]) > *peak * 0.05) {
            if (crossings++ == 0) first = i;
            last = i;
        }
    }
    return last > first ? (crossings - 1) / 2.0 / (static_cast<double>(last - first) / rate) : 0;
}

const std::uint8_t kSuperframe[256] = {
    0x21, 0xf0, 0x08, 0x42, 0x03, 0x1b, 0x99, 0x5f, 0x30, 0xf4, 0x30, 0xf5, 0xf9, 0xca, 0x41, 0x69, 0x19, 0x6b, 0x98, 0x7d, 0x97, 0x04,
    0xe0, 0x36, 0xd6, 0x2a, 0x0c, 0x98, 0x48, 0x95, 0xca, 0xa9, 0x85, 0xd2, 0xeb, 0x88, 0xee, 0x84, 0xe7, 0x1e, 0x78, 0x17, 0x13, 0x72,
    0xe1, 0x55, 0xdb, 0xfb, 0xc0, 0x73, 0x78, 0x57, 0x78, 0x58, 0x8d, 0x4e, 0x82, 0x99, 0xe6, 0xca, 0x2e, 0xb1, 0x73, 0xb3, 0x83, 0x5e,
    0x3c, 0x71, 0xe3, 0x23, 0x8f, 0x5b, 0x3b, 0xa3, 0xcd, 0x1c, 0xf8, 0xa9, 0x17, 0xb8, 0x1c, 0x8f, 0x0f, 0x94, 0xe8, 0x9c, 0xe2, 0x6a,
    0x35, 0xc9, 0x35, 0x63, 0x7a, 0xa8, 0x16, 0xfd, 0x07, 0x52, 0x6f, 0xea, 0x76, 0xfe, 0x45, 0xb1, 0xa1, 0x13, 0xcd, 0x99, 0xbc, 0xe5,
    0x51, 0xd8, 0x74, 0x60, 0x6d, 0x5c, 0xfc, 0x4f, 0xc7, 0x31, 0x18, 0xfc, 0x94, 0x92, 0xa4, 0xab, 0x90, 0xab, 0xbd, 0xff, 0x95, 0x73,
    0xfd, 0xdb, 0x24, 0x9f, 0xee, 0xf2, 0x38, 0xaa, 0xd7, 0x8a, 0x82, 0x4b, 0xea, 0xef, 0xa8, 0xe7, 0x3f, 0x6f, 0x18, 0x57, 0x6b, 0xad,
    0xea, 0x0f, 0x58, 0x7a, 0xbb, 0x55, 0x79, 0x50, 0xc9, 0x76, 0x2b, 0xed, 0x15, 0x19, 0xdf, 0x4e, 0xc3, 0xb6, 0xd8, 0x46, 0x02, 0xc2,
    0x35, 0xaa, 0xa9, 0x74, 0x19, 0xc2, 0xcc, 0x84, 0x6f, 0xb6, 0x93, 0xc7, 0x30, 0x4e, 0x1c, 0xa9, 0x9f, 0xe5, 0x1f, 0xca, 0xd3, 0x35,
    0xe4, 0xb2, 0x83, 0xa7, 0x69, 0x5b, 0xed, 0x6b, 0x1d, 0x23, 0x15, 0xc7, 0x97, 0x2e, 0x89, 0x63, 0xb2, 0xf8, 0x19, 0x45, 0xbf, 0x49,
    0x94, 0xdb, 0xf2, 0x33, 0xc1, 0x12, 0xfd, 0x94, 0x47, 0xe1, 0x46, 0xca, 0x89, 0xaf, 0x25, 0x76, 0x1a, 0x42, 0x99, 0x2f, 0x09, 0x31,
    0x5d, 0x92, 0x94, 0x0f, 0x8a, 0xae, 0x55, 0x49, 0xf7, 0xe9, 0x25, 0xea, 0x1c, 0xe6};
const std::uint8_t kAt9Config[4] = {0xFE, 0x70, 0x07, 0xF0};

struct PackedJobFixture {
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
static_assert(sizeof(PackedJobFixture) == 32);

}  // namespace

TEST(ajm_at9_matches_libatrac9) {
    AjmDecAt9ConfigDataInfo config{};
    CHECK(sceAjmDecAt9ParseConfigData(kAt9Config, &config) == 0);
    CHECK(config.channels == 1 && config.frame_samples_per_channel == 256 && config.superframe_size == 256);
    CHECK(config.superframe_samples_per_channel == 1024);

    // Reference: LibAtrac9 directly, float output.
    std::vector<float> reference(1024);
    void* decoder = Atrac9GetHandle();
    std::uint8_t configCopy[4];
    std::memcpy(configCopy, kAt9Config, 4);
    CHECK(Atrac9InitDecoder(decoder, configCopy) == 0);
    int offset = 0;
    for (int frame = 0; frame < 4; ++frame) {
        int used = 0;
        CHECK(Atrac9DecodeF32(decoder, kSuperframe + offset, 256 - offset, reference.data() + frame * 256, &used, 0) == 0);
        offset += used;
    }
    Atrac9ReleaseHandle(decoder);

    std::uint32_t context = 0, instance = 0;
    CHECK(sceAjmInitialize(0, &context) == 0);
    CHECK(sceAjmModuleRegister(context, kAt9, 0) == 0);
    CHECK(sceAjmInstanceCreate(context, kAt9, kFloat | (1ull << 3), &instance) == 0);
    // AnyPS5's AT9 run decodes as many frames as the output holds (no RUN_MULTIPLE_FRAMES needed): an output
    // of one frame walks the superframe frame by frame (the instance keeps its place in the superframe).
    std::vector<float> pcm(1024, 99.0f);
    std::size_t consumed = 0, produced = 0;
    for (int job = 0; job < 4 && consumed < sizeof(kSuperframe); ++job) {
        const auto r = RunJob(context, instance, kSuperframe + consumed, sizeof(kSuperframe) - consumed, pcm.data() + produced / 4, 256 * 4,
                              job == 0 ? kAt9Config : nullptr, job == 0 ? sizeof(kAt9Config) : 0);
        CHECK(r.result == 0 && r.inputConsumed > 0 && r.outputWritten == 256 * 4);
        consumed += static_cast<std::size_t>(r.inputConsumed);
        produced += static_cast<std::size_t>(r.outputWritten);
        CHECK(r.totalDecodedSamples == static_cast<std::uint64_t>(256 * (job + 1)));
    }
    CHECK(consumed == sizeof(kSuperframe) && produced == 1024 * 4);
    double maxDiff = 0;
    for (std::size_t i = 0; i < 1024; ++i) maxDiff = std::max(maxDiff, static_cast<double>(std::fabs(pcm[i] - reference[i])));
    CHECK(maxDiff < 1e-6);
    // The same superframe in one job with room for all of it: four frames, identical samples.
    std::vector<float> whole(1024, 99.0f);
    const auto all = RunJob(context, instance, kSuperframe, sizeof(kSuperframe), whole.data(), whole.size() * 4, kAt9Config, sizeof(kAt9Config));
    CHECK(all.result == 0 && all.inputConsumed == 256 && all.outputWritten == 1024 * 4 && all.totalDecodedSamples == 1024);
    CHECK(std::memcmp(whole.data(), pcm.data(), 1024 * 4) == 0);
    // A partial superframe is left unconsumed and reported as partial input.
    const auto partial = RunJob(context, instance, kSuperframe, 100, whole.data(), whole.size() * 4, kAt9Config, sizeof(kAt9Config));
    CHECK((partial.result & 0x8) != 0 && partial.inputConsumed == 0 && partial.outputWritten == 0);
    CHECK(sceAjmInstanceDestroy(context, instance) == 0);
    CHECK(sceAjmModuleUnregister(context, kAt9) == 0);
    CHECK(sceAjmFinalize(context) == 0);
}

TEST(ajm_mp3_decodes_tone) {
    const auto stream = Fixture("tone_1k_48k_stereo.mp3");
    std::uint32_t context = 0, instance = 0;
    CHECK(sceAjmInitialize(0, &context) == 0);
    CHECK(sceAjmModuleRegister(context, kMp3, 0) == 0);
    CHECK(sceAjmInstanceCreate(context, kMp3, kChannels2, &instance) == 0);  // s16 output
    std::vector<std::int16_t> out(1152 * 2);
    std::vector<float> left;
    std::size_t at = 0;
    int frames = 0;
    while (at < stream.size()) {
        const auto r = RunJob(context, instance, stream.data() + at, stream.size() - at, out.data(), out.size() * 2);
        CHECK(r.result == 0);
        if (r.result != 0 || r.inputConsumed <= 0) break;
        CHECK(r.outputWritten == 1152 * 2 * 2);
        for (int i = 0; i < r.outputWritten / 4; ++i) left.push_back(out[static_cast<std::size_t>(i) * 2] / 32768.0f);
        at += static_cast<std::size_t>(r.inputConsumed);
        ++frames;
    }
    CHECK(at == stream.size() && frames > 5);
    double peak = 0;
    const double hz = ToneHz({left.begin() + 2000, left.end()}, 48000, &peak);
    CHECK(peak > 0.05 && hz > 950 && hz < 1050);
    // A frame too large for the output: NOT_ENOUGH_ROOM, nothing consumed.
    const auto small = RunJob(context, instance, stream.data(), stream.size(), out.data(), 100);
    CHECK((small.result & 0x10) != 0 && small.inputConsumed == 0);
    CHECK(sceAjmInstanceDestroy(context, instance) == 0);
    CHECK(sceAjmFinalize(context) == 0);
}

TEST(ajm_aac_adts_decodes_tone) {
    const auto stream = Fixture("tone_1k_48k_stereo.aac");
    std::uint32_t context = 0, instance = 0;
    CHECK(sceAjmInitialize(0, &context) == 0);
    CHECK(sceAjmModuleRegister(context, kAac, 0) == 0);
    CHECK(sceAjmInstanceCreate(context, kAac, kChannels2 | kFloat, &instance) == 0);
    const std::uint32_t init[2] = {1 /* ADTS */, 0};
    std::vector<float> out(1024 * 2);
    std::vector<float> left;
    std::size_t at = 0;
    bool first = true;
    while (at < stream.size()) {
        const auto r = RunJob(context, instance, stream.data() + at, stream.size() - at, out.data(), out.size() * 4, first ? init : nullptr, first ? sizeof(init) : 0);
        first = false;
        CHECK(r.result == 0);
        if (r.result != 0 || r.inputConsumed <= 0) break;
        for (int i = 0; i < r.outputWritten / 8; ++i) left.push_back(out[static_cast<std::size_t>(i) * 2]);
        at += static_cast<std::size_t>(r.inputConsumed);
    }
    CHECK(at == stream.size() && left.size() > 4096);
    double peak = 0;
    const double hz = ToneHz({left.begin() + 1024, left.end()}, 48000, &peak);
    CHECK(peak > 0.05 && hz > 950 && hz < 1050);
    CHECK(sceAjmInstanceDestroy(context, instance) == 0);
    CHECK(sceAjmFinalize(context) == 0);
}

TEST(ajm_rejects_malformed_batch) {
    constexpr int kMalformedBatch = static_cast<int>(0x80930011u);
    // A truncated command must not make the parser read a full PackedJob past the guest batch.
    std::uint8_t truncated[8]{};
    AjmBatchInfo info{truncated, sizeof(truncated), sizeof(truncated)};
    AjmBatchError error{};
    std::uint32_t batch = 0;
    CHECK(sceAjmBatchStart(1, &info, 0, &error, &batch) == kMalformedBatch);
    CHECK(error.error_code == kMalformedBatch && error.job_addr == truncated && error.cmd_offset == 0 && error.job_ra == nullptr);

    // A complete-looking header with a zero byte count must not spin forever or advance backwards.
    std::uint8_t zeroLength[32]{};
    info = AjmBatchInfo{zeroLength, sizeof(zeroLength), sizeof(zeroLength)};
    error = {};
    CHECK(sceAjmBatchStart(1, &info, 0, &error, &batch) == kMalformedBatch);
    CHECK(error.error_code == kMalformedBatch && error.job_addr == zeroLength && error.cmd_offset == 0 && error.job_ra == nullptr);

    // Count/payload mismatch, a null sideband, and a null non-empty buffer are all rejected before Execute.
    PackedJobFixture record{};
    record.bytes = sizeof(record);
    record.inputCount = 1;
    std::uint8_t countMismatch[sizeof(record)]{};
    std::memcpy(countMismatch, &record, sizeof(record));
    info = AjmBatchInfo{countMismatch, sizeof(countMismatch), sizeof(countMismatch)};
    error = {};
    CHECK(sceAjmBatchStart(1, &info, 0, &error, &batch) == kMalformedBatch);
    CHECK(error.job_addr == countMismatch && error.cmd_offset == 0);

    record = {};
    record.bytes = sizeof(record);
    record.sidebandSize = sizeof(std::int32_t) * 2;
    std::uint8_t nullSideband[sizeof(record)]{};
    std::memcpy(nullSideband, &record, sizeof(record));
    info = AjmBatchInfo{nullSideband, sizeof(nullSideband), sizeof(nullSideband)};
    error = {};
    CHECK(sceAjmBatchStart(1, &info, 0, &error, &batch) == kMalformedBatch);
    CHECK(error.job_addr == nullSideband && error.cmd_offset == 0);

    record = {};
    record.bytes = sizeof(record) + sizeof(AjmBuffer);
    record.inputCount = 1;
    std::uint8_t nullBuffer[sizeof(record) + sizeof(AjmBuffer)]{};
    std::memcpy(nullBuffer, &record, sizeof(record));
    const AjmBuffer emptyGuestBuffer{nullptr, 1};
    std::memcpy(nullBuffer + sizeof(record), &emptyGuestBuffer, sizeof(emptyGuestBuffer));
    info = AjmBatchInfo{nullBuffer, sizeof(nullBuffer), sizeof(nullBuffer)};
    error = {};
    CHECK(sceAjmBatchStart(1, &info, 0, &error, &batch) == kMalformedBatch);
    CHECK(error.job_addr == nullBuffer && error.cmd_offset == 0);

    // The second command reports its own address and byte offset consistently.
    PackedJobFixture first{};
    first.bytes = sizeof(first);
    PackedJobFixture second{};
    std::uint8_t twoCommands[sizeof(first) + sizeof(second)]{};
    std::memcpy(twoCommands, &first, sizeof(first));
    std::memcpy(twoCommands + sizeof(first), &second, sizeof(second));
    info = AjmBatchInfo{twoCommands, sizeof(twoCommands), sizeof(twoCommands)};
    error = {};
    CHECK(sceAjmBatchStart(1, &info, 0, &error, &batch) == kMalformedBatch);
    CHECK(error.error_code == kMalformedBatch && error.job_addr == twoCommands + sizeof(first) && error.cmd_offset == sizeof(first) && error.job_ra == nullptr);

    info = AjmBatchInfo{zeroLength, sizeof(zeroLength), sizeof(zeroLength) - 1};
    error = {};
    CHECK(sceAjmBatchStart(1, &info, 0, &error, &batch) == kMalformedBatch);
    CHECK(error.job_addr == zeroLength && error.cmd_offset == 0);

    info = AjmBatchInfo{nullptr, 1, 1};
    error = {};
    CHECK(sceAjmBatchStart(1, &info, 0, &error, &batch) == kMalformedBatch);
    CHECK(error.job_addr == nullptr && error.cmd_offset == 0);

    info = AjmBatchInfo{zeroLength, static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) + 1, static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) + 1};
    error = {};
    CHECK(sceAjmBatchStart(1, &info, 0, &error, &batch) == kMalformedBatch);
    CHECK(error.job_addr == zeroLength && error.cmd_offset == std::numeric_limits<std::uint32_t>::max());
}

TEST(ajm_rejects_oversized_and_null_job_inputs) {
    constexpr int kInvalidParameter = static_cast<int>(0x80930005u);
    alignas(16) std::uint8_t storage[512]{};
    AjmBatchInfo info{};
    CHECK(sceAjmBatchInitialize(storage, sizeof(storage), &info) == 0);
    std::int32_t result[2]{};
    const std::uint8_t init[17]{};
    CHECK(sceAjmBatchJobInitialize(&info, 1, init, sizeof(init), result) == kInvalidParameter);
    CHECK(sceAjmBatchJobInitialize(&info, 1, nullptr, 1, result) == kInvalidParameter);
    CHECK(sceAjmBatchJobClearContext(&info, 1, nullptr) == kInvalidParameter);
    CHECK(sceAjmBatchJobSetGaplessDecode(&info, 1, nullptr, 0, result) == kInvalidParameter);

    const AjmBuffer nullInput{nullptr, 1};
    const AjmBuffer nullOutput{nullptr, 1};
    CHECK(sceAjmBatchJobRunSplit(&info, 1, 0, &nullInput, 1, &nullOutput, 1, result, sizeof(result)) == kInvalidParameter);
    CHECK(sceAjmBatchJobRunSplit(&info, 1, 0, nullptr, 256, nullptr, 0, result, sizeof(result)) == kInvalidParameter);
}

TEST(ajm_rejects_aggregate_buffer_sizes) {
    constexpr int kInvalidParameter = static_cast<int>(0x80930005u);
    constexpr int kMalformedBatch = static_cast<int>(0x80930011u);
    alignas(16) std::uint8_t storage[512]{};
    AjmBatchInfo info{};
    REQUIRE(sceAjmBatchInitialize(storage, sizeof(storage), &info) == 0);
    std::int32_t result[2] = {-1, -1};
    std::uint8_t byte = 0;
    const auto limit = static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());
    const AjmBuffer cases[][2] = {
        // size_t overflow, single oversized descriptor, and aggregate-only oversize.
        {{&byte, std::numeric_limits<std::size_t>::max()}, {&byte, 1}},
        {{&byte, limit + 1}, {nullptr, 0}},
        {{&byte, limit}, {&byte, 1}},
    };
    for (const auto& buffers : cases) {
        CHECK(sceAjmBatchJobRunSplit(&info, 1, 0, buffers, 2, nullptr, 0, result, sizeof(result)) == kInvalidParameter);
        CHECK(sceAjmBatchJobRunSplit(&info, 1, 0, nullptr, 0, buffers, 2, result, sizeof(result)) == kInvalidParameter);
        CHECK(info.offset == 0 && result[0] == -1 && result[1] == -1);

        // Bypass Append: guest-written records must be validated again at BatchStart.
        for (bool output : {false, true}) {
            PackedJobFixture record{};
            record.kind = 4; // Run
            record.inputCount = output ? 0 : 2;
            record.outputCount = output ? 2 : 0;
            record.sideband = result;
            record.sidebandSize = sizeof(result);
            record.bytes = sizeof(record) + sizeof(buffers);
            std::memcpy(storage, &record, sizeof(record));
            std::memcpy(storage + sizeof(record), buffers, sizeof(buffers));
            info.offset = record.bytes;
            AjmBatchError error{};
            std::uint32_t batch = 0;
            CHECK(sceAjmBatchStart(1, &info, 0, &error, &batch) == kMalformedBatch);
            CHECK(error.error_code == kMalformedBatch && error.job_addr == storage && error.cmd_offset == 0 && error.job_ra == nullptr);
            CHECK(batch == 0 && result[0] == -1 && result[1] == -1);
            info.offset = 0;
        }
    }

    // Exactly representable totals are accepted without touching the advertised data.
    const AjmBuffer atLimit{&byte, limit};
    CHECK(sceAjmBatchJobRunSplit(&info, 1, 0, &atLimit, 1, &atLimit, 1, result, sizeof(result)) == 0);
}

TEST(ajm_str_error) {
    CHECK(std::string(sceAjmStrError(0)) == "SCE_OK");
    CHECK(std::string(sceAjmStrError(static_cast<int>(0x80930005u))) == "SCE_AJM_ERROR_INVALID_PARAMETER");
    CHECK(std::string(sceAjmStrError(static_cast<int>(0x80930011u))) == "SCE_AJM_ERROR_MALFORMED_BATCH");
    CHECK(std::string(sceAjmStrError(static_cast<int>(0x80930017u))) == "SCE_AJM_ERROR_CANCELLED");
    CHECK(std::string(sceAjmStrError(-1)) == "SCE_AJM_ERROR_UNKNOWN");
}
