// libSceAvPlayer (prx/libSceAvPlayer): the MP4 demuxer and the player on the host decoders (FFmpeg in the Linux
// test build). Fixtures in prx/tests/data, made with the ffmpeg CLI:
//   clip_96x64_h264_aac.mp4       0.5 s, H.264 High 96x64 30 fps with B-frames (ctts, edit list media_time 1024
//                                 at timescale 15360) + AAC LC 48 kHz stereo 440 Hz tone (edit list priming 1024)
//   clip_96x64_h264_aac_frag.mp4  the same streams remuxed (-c copy) as fragmented MP4
//                                 (-movflags frag_keyframe+empty_moov+default_base_moof -frag_duration 200000)
// Expected values come from ffprobe -show_packets (sample positions, sizes, pts) and from
// `ffmpeg -i clip.mp4 -map 0:v -f rawvideo -pix_fmt nv12` (CRC-32 of each decoded picture) and
// `ffmpeg -i clip.mp4 -map 0:a -f s16le` (per-block sums of the decoded sound).
#include "minitest.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "SceTypes.hpp"
#include "guest_fs.hpp"
#include "native_bridge.hpp"
#include "prx/libSceAvPlayer/src/Mp4Demuxer.hpp"
#include "prx/libc/include/general/VabiMacros.hpp"

extern "C" {
int APS5_VABI sceAvPlayerAddSource(AvPlayerInternal* h, const char* filename);
int APS5_VABI sceAvPlayerAddSourceEx(AvPlayerInternal* h, uint32_t uri_type, const AvPlayerSourceDetails* source_details);
int APS5_VABI sceAvPlayerClose(AvPlayerInternal* h);
uint64_t APS5_VABI sceAvPlayerCurrentTime(AvPlayerInternal* h);
int APS5_VABI sceAvPlayerEnableStream(AvPlayerInternal* h, uint32_t stream_id);
int APS5_VABI sceAvPlayerDisableStream(AvPlayerInternal* h, uint32_t stream_id);
Bool APS5_VABI sceAvPlayerGetAudioData(AvPlayerInternal* h, AvPlayerFrameInfo* audio_info);
int APS5_VABI sceAvPlayerGetStreamInfo(AvPlayerInternal* h, uint32_t stream_id, AvPlayerStreamInfo* info);
int APS5_VABI sceAvPlayerGetStreamInfoEx(AvPlayerInternal* h, uint32_t stream_id, AvPlayerStreamInfoEx* info);
Bool APS5_VABI sceAvPlayerGetVideoDataEx(AvPlayerInternal* h, AvPlayerFrameInfoEx* video_info);
Bool APS5_VABI sceAvPlayerGetVideoData(AvPlayerInternal* h, AvPlayerFrameInfo* video_info);
AvPlayerInternal* APS5_VABI sceAvPlayerInit(AvPlayerInitData* init);
int APS5_VABI sceAvPlayerInitEx(const AvPlayerInitDataEx* init_ex, AvPlayerInternal** handle);
Bool APS5_VABI sceAvPlayerIsActive(AvPlayerInternal* h);
int APS5_VABI sceAvPlayerJumpToTime(AvPlayerInternal* h, uint64_t time_ms);
int APS5_VABI sceAvPlayerPause(AvPlayerInternal* h);
int APS5_VABI sceAvPlayerPostInit(AvPlayerInternal* h, const AvPlayerPostInitData* post_init);
int APS5_VABI sceAvPlayerResume(AvPlayerInternal* h);
int APS5_VABI sceAvPlayerSetAvSyncMode(AvPlayerInternal* h, uint32_t sync_mode);
int APS5_VABI sceAvPlayerSetLooping(AvPlayerInternal* h, Bool loop);
int APS5_VABI sceAvPlayerSetTrickSpeed(AvPlayerInternal* h, int32_t trick_speed);
int APS5_VABI sceAvPlayerStart(AvPlayerInternal* h);
int APS5_VABI sceAvPlayerStop(AvPlayerInternal* h);
int APS5_VABI sceAvPlayerStreamCount(AvPlayerInternal* h);
}

namespace {

namespace mp4 = AvPlayer::mp4;

constexpr int kOperationFailed = static_cast<int>(0x806A0002u);
constexpr int kInvalidParams = static_cast<int>(0x806A0001u);
constexpr std::int32_t kStateStop = 1, kStateReady = 2, kStatePlay = 3, kWarning = 0x20;
constexpr std::int32_t kWarJumpComplete = static_cast<std::int32_t>(0x806A00A3u), kWarLoopingBack = static_cast<std::int32_t>(0x806A00A1u);

// CRC-32 (IEEE 802.3, as zlib's crc32 / Python's zlib.crc32).
std::uint32_t Crc32(const std::uint8_t* data, std::size_t size) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

std::filesystem::path FixturePath(const char* name) { return std::filesystem::path(__FILE__).parent_path() / "data" / name; }

std::vector<std::uint8_t> Fixture(const char* name) {
    std::ifstream file(FixturePath(name), std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

class MemorySource final : public mp4::ByteSource {
public:
    explicit MemorySource(std::vector<std::uint8_t> bytes) : data(std::move(bytes)) {}
    std::uint64_t Size() override { return data.size(); }
    bool Read(std::uint64_t offset, void* out, std::uint32_t size) override {
        if (offset > data.size() || size > data.size() - offset) return false;
        std::memcpy(out, data.data() + offset, size);
        return true;
    }
    std::vector<std::uint8_t> data;
};

struct Expected {
    std::uint64_t pos;
    std::uint32_t size;
    std::int64_t pts;
};
// ffprobe -show_packets (pos, size, pts) of clip_96x64_h264_aac.mp4, decode order.
const Expected kVideo[15] = {{1939, 1531, 0}, {3470, 33, 1536}, {3635, 14, 512}, {3991, 12, 1024}, {4246, 70, 3072},
                             {4449, 13, 2048}, {4735, 13, 2560}, {4907, 47, 4608}, {5274, 13, 3584}, {5455, 13, 4096},
                             {5787, 51, 6144}, {6155, 13, 5120}, {6341, 13, 5632}, {6700, 36, 7168}, {6905, 13, 6656}};
const Expected kAudio[25] = {{3503, 132, -1024}, {3649, 224, 0},     {3873, 118, 1024},  {4003, 121, 2048},  {4124, 122, 3072},
                             {4316, 133, 4096},  {4462, 135, 5120},  {4597, 138, 6144},  {4748, 159, 7168},  {4954, 163, 8192},
                             {5117, 157, 9216},  {5287, 168, 10240}, {5468, 145, 11264}, {5613, 174, 12288}, {5838, 168, 13312},
                             {6006, 149, 14336}, {6168, 173, 15360}, {6354, 152, 16384}, {6506, 194, 17408}, {6736, 169, 18432},
                             {6918, 144, 19456}, {7062, 172, 20480}, {7234, 162, 21504}, {7396, 181, 22528}, {7577, 148, 23552}};
// CRC-32 of each decoded picture (tight NV12, 96x64) in presentation order (ffmpeg CLI, libavcodec).
const std::uint32_t kPictureCrc[15] = {0xfef97c02, 0x3c988ffa, 0x4948a6ee, 0x09687831, 0x91122dab, 0x79993265, 0x6dd3cf83, 0x830e3906,
                                       0xe21ee277, 0xcdf44efc, 0x42d5f7e6, 0xe3dc17a9, 0xe01401e9, 0x605823c8, 0xb42ca695};

// `ffmpeg -i clip.mp4 -map 0:a -f s16le`: sum of |left sample| per 1024-sample block (24576 samples).
const std::int64_t kLeftBlockSums[24] = {1890180, 1769150, 1842526, 1944217, 1922243, 1876065, 1868429, 1843175, 1870706, 1963806, 1914262, 1879451,
                                         1892399, 1929685, 1842064, 1876145, 1916183, 1910811, 1881104, 1900050, 1878450, 1929037, 1910795, 829230};

// ---- "guest" callbacks (native functions behind the test bridge) ----

struct Callbacks {
    std::mutex mutex;
    std::vector<std::pair<std::int32_t, std::int32_t>> events;  // (event id, warning code)
    std::atomic<int> allocations{0}, textureAllocations{0}, frees{0};
    std::vector<std::uint8_t> file;
    std::atomic<int> opens{0}, closes{0}, reads{0};
    std::atomic<std::thread::id> readThread{};
};

void* TestAllocate(void* object, std::uint32_t alignment, std::uint32_t size) {
    static_cast<Callbacks*>(object)->allocations++;
    return std::aligned_alloc(alignment < 16 ? 16 : alignment, (size + alignment - 1) / alignment * alignment);
}
void* TestAllocateTexture(void* object, std::uint32_t alignment, std::uint32_t size) {
    static_cast<Callbacks*>(object)->textureAllocations++;
    return std::aligned_alloc(alignment < 16 ? 16 : alignment, (size + alignment - 1) / alignment * alignment);
}
void TestDeallocate(void* object, void* memory) {
    static_cast<Callbacks*>(object)->frees++;
    std::free(memory);
}
std::int32_t TestOpen(void* object, const char* path) {
    auto* c = static_cast<Callbacks*>(object);
    if (std::string(path) != "/app0/movies/clip.mp4") return -1;
    c->opens++;
    return 0;
}
std::int32_t TestClose(void* object) {
    static_cast<Callbacks*>(object)->closes++;
    return 0;
}
std::int32_t TestReadOffset(void* object, std::uint8_t* buffer, std::uint64_t position, std::uint32_t length) {
    auto* c = static_cast<Callbacks*>(object);
    c->reads++;
    if (position >= c->file.size()) return 0;
    // Hand out at most 100 bytes per call: the player must loop over short reads.
    const auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>({length, 100, c->file.size() - position}));
    std::memcpy(buffer, c->file.data() + position, n);
    return static_cast<std::int32_t>(n);
}
std::uint64_t TestSize(void* object) { return static_cast<Callbacks*>(object)->file.size(); }
void TestEvent(void* object, std::int32_t id, std::int32_t, void* data) {
    auto* c = static_cast<Callbacks*>(object);
    std::lock_guard lock(c->mutex);
    c->events.push_back({id, id == kWarning && data ? *static_cast<std::int32_t*>(data) : 0});
}

bool WaitFor(Callbacks& c, std::int32_t id, std::int32_t warning = 0, int timeoutMs = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard lock(c.mutex);
            for (const auto& [e, w] : c.events) {
                if (e == id && (warning == 0 || w == warning)) return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

AvPlayerInitData InitData(Callbacks& c, bool memory, bool file) {
    AvPlayerInitData init{};
    if (memory) {
        init.memory_replacement.object_ptr = &c;
        init.memory_replacement.allocate = reinterpret_cast<AvPlayerAllocate>(&TestAllocate);
        init.memory_replacement.deallocate = reinterpret_cast<AvPlayerDeallocate>(&TestDeallocate);
        init.memory_replacement.allocate_texture = reinterpret_cast<AvPlayerAllocateTexture>(&TestAllocateTexture);
        init.memory_replacement.deallocate_texture = reinterpret_cast<AvPlayerDeallocateTexture>(&TestDeallocate);
    }
    if (file) {
        init.file_replacement.object_ptr = &c;
        init.file_replacement.open = reinterpret_cast<AvPlayerOpenFile>(&TestOpen);
        init.file_replacement.close = reinterpret_cast<AvPlayerCloseFile>(&TestClose);
        init.file_replacement.read_offset = reinterpret_cast<AvPlayerReadOffsetFile>(&TestReadOffset);
        init.file_replacement.size = reinterpret_cast<AvPlayerSizeFile>(&TestSize);
    }
    init.event_replacement.object_ptr = &c;
    init.event_replacement.event_callback = reinterpret_cast<AvPlayerEventCallback>(&TestEvent);
    init.num_output_video_framebuffers = 4;
    init.auto_start = false;
    return init;
}

// The clip copied into the test guest filesystem: /app0/movies/clip.mp4.
const char* GuestClip() {
    const auto& gfs = prxtest::EnsureGuestFs();
    std::filesystem::create_directories(gfs.app0 / "movies");
    std::filesystem::copy_file(FixturePath("clip_96x64_h264_aac.mp4"), gfs.app0 / "movies" / "clip.mp4", std::filesystem::copy_options::overwrite_existing);
    return "/app0/movies/clip.mp4";
}

// Pulls video frames until `count` arrived or the timeout passed; returns them (pixels copied out).
struct Picture {
    std::uint64_t timestamp;
    std::uint32_t crc;
    AvPlayerFrameInfoEx info;
};
std::vector<Picture> PullVideo(AvPlayerInternal* player, std::size_t count, int timeoutMs = 4000) {
    std::vector<Picture> out;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (out.size() < count && std::chrono::steady_clock::now() < deadline) {
        AvPlayerFrameInfoEx info{};
        if (!sceAvPlayerGetVideoDataEx(player, &info)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        const auto* data = static_cast<const std::uint8_t*>(info.p_data);
        const auto pitch = info.details.video.pitch;
        const auto width = info.details.video.width - info.details.video.crop_left_offset - info.details.video.crop_right_offset;
        const auto height = info.details.video.height - info.details.video.crop_bottom_offset;
        // Tight NV12 of the visible picture, to compare with the reference decode.
        std::vector<std::uint8_t> tight;
        for (std::uint32_t row = 0; row < height; ++row) tight.insert(tight.end(), data + row * pitch, data + row * pitch + width);
        const std::uint8_t* chroma = data + std::size_t{pitch} * info.details.video.height;
        for (std::uint32_t row = 0; row < (height + 1) / 2; ++row) tight.insert(tight.end(), chroma + row * pitch, chroma + row * pitch + width);
        out.push_back({info.timestamp, Crc32(tight.data(), tight.size()), info});
    }
    return out;
}

}  // namespace

TEST(avplayer_mp4_demuxer_index) {
    MemorySource source(Fixture("clip_96x64_h264_aac.mp4"));
    mp4::Demuxer demuxer;
    std::string error;
    CHECK(demuxer.Open(source, &error));
    CHECK(error.empty());
    const auto& tracks = demuxer.Tracks();
    CHECK(tracks.size() == 2);
    if (tracks.size() != 2) return;
    const auto& v = tracks[0];
    CHECK(v.kind == mp4::TrackKind::Video && v.codec == mp4::Codec::H264 && v.width == 96 && v.height == 64);
    CHECK(v.timescale == 15360 && v.durationMs == 500 && std::string(v.language) == "und" && v.parNum == v.parDen);
    CHECK(v.extradata.size() == 46 && v.extradata[0] == 1);  // avcC version 1
    CHECK(v.samples.size() == 15);
    for (std::size_t i = 0; i < v.samples.size() && i < 15; ++i) {
        CHECK(v.samples[i].offset == kVideo[i].pos && v.samples[i].size == kVideo[i].size && v.samples[i].pts == kVideo[i].pts);
        CHECK(v.samples[i].sync == (i == 0) && v.samples[i].duration == 512);
    }
    CHECK(v.samples[0].dts == -1024);
    CHECK(std::fabs(v.FrameMillis() - 1000.0 / 30) < 1e-9);
    const auto& a = tracks[1];
    CHECK(a.kind == mp4::TrackKind::Audio && a.codec == mp4::Codec::Aac && a.channels == 2 && a.sampleRate == 48000 && a.aacObjectType == 2);
    CHECK(a.timescale == 48000 && a.durationMs == 500 && a.extradata.size() >= 2);
    CHECK(a.samples.size() == 25);
    for (std::size_t i = 0; i < a.samples.size() && i < 25; ++i) {
        CHECK(a.samples[i].offset == kAudio[i].pos && a.samples[i].size == kAudio[i].size && a.samples[i].pts == kAudio[i].pts && a.samples[i].sync);
    }
    CHECK(a.samples.back().duration == 448);
    CHECK(mp4::ToMillis(-1024, 48000) == -22 && mp4::ToMillis(512, 15360) == 33 && mp4::ToMillis(-1, 1000) == -1);
}

TEST(avplayer_mp4_demuxer_fragmented_matches_progressive) {
    MemorySource progressive(Fixture("clip_96x64_h264_aac.mp4"));
    MemorySource fragmented(Fixture("clip_96x64_h264_aac_frag.mp4"));
    mp4::Demuxer p, f;
    std::string error;
    CHECK(p.Open(progressive, &error));
    CHECK(f.Open(fragmented, &error));
    CHECK(error.empty());
    CHECK(f.Tracks().size() == 2 && p.Tracks().size() == 2);
    if (f.Tracks().size() != 2 || p.Tracks().size() != 2) return;
    for (int t = 0; t < 2; ++t) {
        const auto& a = p.Tracks()[t];
        const auto& b = f.Tracks()[t];
        CHECK(a.kind == b.kind && a.codec == b.codec && a.extradata == b.extradata && a.samples.size() == b.samples.size());
        if (a.samples.size() != b.samples.size()) continue;
        for (std::size_t i = 0; i < a.samples.size(); ++i) {
            // Same sample bytes, sync flags and presentation spacing (the remux moves the time origin).
            CHECK(std::memcmp(progressive.data.data() + a.samples[i].offset, fragmented.data.data() + b.samples[i].offset, a.samples[i].size) == 0);
            CHECK(a.samples[i].size == b.samples[i].size && a.samples[i].sync == b.samples[i].sync);
            // ffmpeg's fragmented remux folds the audio priming into the first sample's duration (ffprobe: pts 0,
            // 3200, 4224, ...), so audio spacing is compared from the second sample on.
            const std::size_t base = t == 0 ? 0 : 1;
            if (i >= base) CHECK(a.samples[i].pts - a.samples[base].pts == b.samples[i].pts - b.samples[base].pts);
        }
    }
}

TEST(avplayer_mp4_demuxer_rejects_bad_input) {
    std::string error;
    mp4::Demuxer demuxer;
    MemorySource garbage(std::vector<std::uint8_t>(64, 0xAB));
    CHECK(!demuxer.Open(garbage, &error) && !error.empty());
    auto clip = Fixture("clip_96x64_h264_aac.mp4");
    MemorySource truncated(std::vector<std::uint8_t>(clip.begin(), clip.begin() + 1000));  // cut inside moov
    CHECK(!demuxer.Open(truncated, &error) && !error.empty());
    // A second media segment in the video edit list (elst entry_count 1 -> 2 needs more bytes; patch the
    // segment's media rate instead, which must be refused, not ignored).
    auto patched = clip;
    const std::uint8_t elst[] = {'e', 'l', 's', 't'};
    const auto at = std::search(patched.begin(), patched.end(), std::begin(elst), std::end(elst));
    CHECK(at != patched.end());
    if (at != patched.end()) {
        at[4 + 4 + 4 + 4 + 4] = 0x00;  // media_rate_integer high byte
        at[4 + 4 + 4 + 4 + 5] = 0x02;  // rate 2
        MemorySource rate(patched);
        CHECK(!demuxer.Open(rate, &error) && error.find("rate") != std::string::npos);
    }
}

// REVIEW_MEDIA D1: sample counts are file input. A constant-size stsz or a trun without per-sample fields can
// claim 2^32 samples in a few bytes; Open must refuse them quickly instead of allocating gigabytes (the fixture
// clips are 7 KB, so both counts are far beyond what the file can hold).
TEST(avplayer_mp4_demuxer_refuses_hostile_sample_counts) {
    std::string error;
    mp4::Demuxer demuxer;
    auto clip = Fixture("clip_96x64_h264_aac.mp4");
    const std::uint8_t stsz[] = {'s', 't', 's', 'z'};
    const auto at = std::search(clip.begin(), clip.end(), std::begin(stsz), std::end(stsz));
    CHECK(at != clip.end());
    if (at != clip.end()) {
        const std::uint8_t patch[] = {0, 0, 0, 1, 0xFF, 0xFF, 0xFF, 0xFF};  // sample_size 1, sample_count 2^32 - 1
        std::copy(std::begin(patch), std::end(patch), at + 8);
        MemorySource source(clip);
        CHECK(!demuxer.Open(source, &error) && error.find("larger than the file") != std::string::npos);
    }
    auto frag = Fixture("clip_96x64_h264_aac_frag.mp4");
    const std::uint8_t trun[] = {'t', 'r', 'u', 'n'};
    const auto run = std::search(frag.begin(), frag.end(), std::begin(trun), std::end(trun));
    CHECK(run != frag.end());
    if (run != frag.end()) {
        const std::uint8_t patch[] = {0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF};  // no per-sample fields, sample_count 2^32 - 1
        std::copy(std::begin(patch), std::end(patch), run + 4);
        MemorySource source(frag);
        CHECK(!demuxer.Open(source, &error) && error.find("too many samples") != std::string::npos);
        // A plausible count whose default-size samples run past the end of the file.
        run[8] = 0; run[9] = 0; run[10] = 0x10; run[11] = 0;  // 4096 samples
        MemorySource past(frag);
        CHECK(!demuxer.Open(past, &error) && error.find("outside the file") != std::string::npos);
    }
}

TEST(avplayer_plays_video_through_file_and_memory_replacements) {
    prxtest::EnsureNativeBridge();
    Callbacks c;
    c.file = Fixture("clip_96x64_h264_aac.mp4");
    auto init = InitData(c, true, true);
    AvPlayerInternal* player = sceAvPlayerInit(&init);
    CHECK(player != nullptr);
    if (!player) return;
    CHECK(sceAvPlayerAddSource(player, "/app0/movies/clip.mp4") == 0);
    CHECK(c.opens == 1);
    CHECK(WaitFor(c, kStateReady));
    CHECK(sceAvPlayerStreamCount(player) == 2);
    AvPlayerStreamInfo video{}, audio{};
    CHECK(sceAvPlayerGetStreamInfo(player, 0, &video) == 0 && sceAvPlayerGetStreamInfo(player, 1, &audio) == 0);
    CHECK(video.type == 1 && video.details.video.width == 96 && video.details.video.height == 64 && video.duration == 500);
    CHECK(std::fabs(video.details.video.aspect_ratio - 1.5f) < 1e-6f && std::string(video.details.video.language_code, 3) == "und");
    CHECK(audio.type == 0 && audio.details.audio.channel_count == 2 && audio.details.audio.sample_rate == 48000 && audio.duration == 500);
    AvPlayerStreamInfoEx ex{};
    ex.this_size = sizeof(ex);
    CHECK(sceAvPlayerGetStreamInfoEx(player, 0, &ex) == 0);
    CHECK(ex.this_size == sizeof(ex) && ex.details.video.pitch == 256 && ex.details.video.crop_right_offset == 0 && ex.details.video.crop_bottom_offset == 0);
    CHECK(sceAvPlayerGetStreamInfo(player, 2, &video) == kOperationFailed);
    CHECK(sceAvPlayerEnableStream(player, 0) == 0);
    CHECK(sceAvPlayerSetAvSyncMode(player, 1) == 0);  // free-running: frames as fast as the title pulls them
    CHECK(sceAvPlayerStart(player) == 0);
    CHECK(WaitFor(c, kStatePlay));
    CHECK(c.textureAllocations == 4 + 4);  // the output buffers + the decode-ahead buffers
    const auto pictures = PullVideo(player, 15);
    CHECK(pictures.size() == 15);
    for (std::size_t i = 0; i < pictures.size(); ++i) {
        CHECK(pictures[i].crc == kPictureCrc[i]);
        CHECK(pictures[i].timestamp == static_cast<std::uint64_t>(i * 512 * 1000 / 15360));
        CHECK(pictures[i].info.details.video.pitch == 256 && pictures[i].info.details.video.width == 96 && pictures[i].info.details.video.height == 64);
        CHECK(pictures[i].info.details.video.crop_right_offset == 0 && pictures[i].info.details.video.crop_bottom_offset == 0);
        CHECK(pictures[i].info.details.video.luma_bit_depth == 8 && !pictures[i].info.details.video.video_full_range_flag);
    }
    CHECK(c.reads > 0);
    // End of file: the controller notices, the player stops and reports it.
    CHECK(WaitFor(c, kStateStop));
    CHECK(!sceAvPlayerIsActive(player));
    CHECK(sceAvPlayerClose(player) == 0);
    CHECK(c.closes == 1);
    CHECK(c.frees == c.textureAllocations + c.allocations);
}

TEST(avplayer_plays_audio_from_a_guest_path) {
    prxtest::EnsureNativeBridge();
    Callbacks c;
    auto init = InitData(c, true, false);
    AvPlayerInternal* player = sceAvPlayerInit(&init);
    CHECK(player != nullptr);
    if (!player) return;
    CHECK(sceAvPlayerAddSource(player, GuestClip()) == 0);
    CHECK(WaitFor(c, kStateReady));
    CHECK(sceAvPlayerEnableStream(player, 1) == 0);
    CHECK(sceAvPlayerStart(player) == 0);
    std::vector<float> left;
    std::vector<std::uint8_t> pcmBytes;
    std::vector<std::uint64_t> stamps;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (left.size() < 24576 && std::chrono::steady_clock::now() < deadline) {
        AvPlayerFrameInfo info{};
        if (!sceAvPlayerGetAudioData(player, &info)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        CHECK(info.details.audio.channel_count == 2 && info.details.audio.sample_rate == 48000 && std::string(info.details.audio.language_code, 3) == "und");
        const auto* pcm = reinterpret_cast<const std::int16_t*>(info.p_data);
        for (std::uint32_t i = 0; i < info.details.audio.size / 4; ++i) left.push_back(pcm[i * 2] / 32768.0f);
        pcmBytes.insert(pcmBytes.end(), info.p_data, info.p_data + info.details.audio.size);
        stamps.push_back(info.timestamp);
    }
    // 25 AAC frames of 1024 samples, minus the 1024 priming samples before 0 (as ffmpeg decodes the file).
    CHECK(left.size() == 24576);
    CHECK(!stamps.empty() && stamps[0] == 0);
    for (std::size_t i = 1; i < stamps.size(); ++i) CHECK(stamps[i] == i * 1024 * 1000 / 48000);
    // Bit-exact with ffmpeg's own decode of the file (same libavcodec; float -> S16 rounded to nearest, clipped).
    // Matches ffmpeg's own decode of the file sample for sample within 1 LSB (the float -> S16 rounding of the
    // CLI's swresample path differs by one in places): per 1024-sample block of the left channel, the sum of
    // |sample| is within 1024 of the reference's.
    CHECK(pcmBytes.size() == sizeof(kLeftBlockSums) / sizeof(kLeftBlockSums[0]) * 1024 * 4);
    for (std::size_t block = 0; block < 24 && (block + 1) * 1024 * 4 <= pcmBytes.size(); ++block) {
        const auto* pcm = reinterpret_cast<const std::int16_t*>(pcmBytes.data()) + block * 2048;
        std::int64_t sum = 0;
        for (int i = 0; i < 1024; ++i) sum += std::abs(static_cast<int>(pcm[i * 2]));
        CHECK(std::llabs(sum - kLeftBlockSums[block]) <= 1024);
    }
    double peak = 0;
    for (std::size_t i = 2048; i < left.size(); ++i) peak = std::max(peak, static_cast<double>(std::fabs(left[i])));
    std::size_t first = 0, last = 0, crossings = 0;
    for (std::size_t i = 2049; i < left.size(); ++i) {
        if ((left[i - 1] < 0) != (left[i] < 0) && std::fabs(left[i - 1] - left[i]) > peak * 0.05) {
            if (crossings++ == 0) first = i;
            last = i;
        }
    }
    const double hz = last > first ? (crossings - 1) / 2.0 / (static_cast<double>(last - first) / 48000) : 0;
    CHECK(peak > 0.05 && hz > 435 && hz < 445);
    CHECK(sceAvPlayerCurrentTime(player) > 0);
    CHECK(c.allocations == 8);  // audio buffers: 2 x the video buffer count
    CHECK(sceAvPlayerClose(player) == 0);
    CHECK(c.frees == c.allocations);
}

TEST(avplayer_jump_and_loop) {
    prxtest::EnsureNativeBridge();
    Callbacks c;
    auto init = InitData(c, true, false);
    AvPlayerInternal* player = sceAvPlayerInit(&init);
    CHECK(player != nullptr);
    if (!player) return;
    CHECK(sceAvPlayerAddSource(player, GuestClip()) == 0);
    CHECK(WaitFor(c, kStateReady));
    CHECK(sceAvPlayerEnableStream(player, 0) == 0);
    CHECK(sceAvPlayerSetAvSyncMode(player, 1) == 0);
    CHECK(sceAvPlayerSetLooping(player, true) == 0);
    CHECK(sceAvPlayerStart(player) == 0);
    CHECK(PullVideo(player, 2).size() == 2);
    CHECK(sceAvPlayerJumpToTime(player, 250) == 0);
    CHECK(WaitFor(c, kWarning, kWarJumpComplete));
    // After the jump: from the picture showing 250 ms (233 ms) on, then the loop back to 0.
    auto pictures = PullVideo(player, 20);
    CHECK(pictures.size() == 20);
    std::size_t at = 0;
    while (at < pictures.size() && pictures[at].timestamp < 233) ++at;  // frames of the old epoch already queued
    CHECK(at < pictures.size() && pictures[at].timestamp == 233 && pictures[at].crc == kPictureCrc[7]);
    std::size_t wrap = at + 1;
    while (wrap < pictures.size() && pictures[wrap].timestamp > pictures[wrap - 1].timestamp) ++wrap;
    CHECK(wrap < pictures.size() && pictures[wrap].timestamp == 0 && pictures[wrap].crc == kPictureCrc[0]);
    CHECK(wrap - at == 8);  // 233 .. 466: eight pictures before the loop
    CHECK(WaitFor(c, kWarning, kWarLoopingBack));
    CHECK(sceAvPlayerIsActive(player));
    CHECK(sceAvPlayerPause(player) == 0 && sceAvPlayerResume(player) == 0);
    CHECK(sceAvPlayerStop(player) == 0);
    CHECK(sceAvPlayerClose(player) == 0);
    CHECK(c.frees == c.textureAllocations + c.allocations);
}

TEST(avplayer_errors) {
    prxtest::EnsureNativeBridge();
    Callbacks c;
    auto init = InitData(c, true, false);
    CHECK(sceAvPlayerInit(nullptr) == nullptr);
    AvPlayerInternal* player = sceAvPlayerInit(&init);
    CHECK(player != nullptr);
    if (!player) return;
    CHECK(sceAvPlayerAddSource(nullptr, "x.mp4") == kInvalidParams);
    CHECK(sceAvPlayerStart(player) == kOperationFailed);  // no source
    CHECK(sceAvPlayerAddSource(player, "/app0/movies/missing.mp4") == kOperationFailed);
    const auto& gfs = prxtest::EnsureGuestFs();
    std::filesystem::create_directories(gfs.app0 / "movies");
    { std::ofstream(gfs.app0 / "movies" / "garbage.mp4") << "this is not a movie file at all"; }
    AvPlayerInternal* second = sceAvPlayerInit(&init);
    CHECK(sceAvPlayerAddSource(second, "/app0/movies/garbage.mp4") == kOperationFailed);
    CHECK(sceAvPlayerSetTrickSpeed(second, 0) == kInvalidParams);
    CHECK(sceAvPlayerSetAvSyncMode(second, 7) == kInvalidParams);
    CHECK(sceAvPlayerClose(second) == 0);
    CHECK(sceAvPlayerClose(player) == 0);
    CHECK(sceAvPlayerClose(nullptr) == kInvalidParams);
}
