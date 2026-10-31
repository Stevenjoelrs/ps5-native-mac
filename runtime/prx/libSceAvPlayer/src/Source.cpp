// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported from AnyPS5 core/libs/prx/libSceAvPlayer/src/Source.cpp (GPL-2.0, commit 5507642). The player logic is
// AnyPS5's (demuxer thread, one decoder thread per stream, epochs for jumps / loops / stream changes, the
// presentation clock and its audio-driven / free-running rules, output buffer recycling, decode-ahead buffers).
// Port changes:
//  * Container: AnyPS5 opened the source with libavformat; here Mp4Demuxer.cpp parses the ISO media file (the
//    sources AvPlayer plays: SourceTypeFileMp4; HLS aborts in Player::AddSource as in AnyPS5) and the demuxer
//    thread hands out samples in decode-time order across the enabled tracks. Seeking goes to the last sync
//    sample at or before the target (avformat_seek_file's behaviour for the default stream); audio samples
//    before the target are dropped by the same skip rule as in AnyPS5.
//  * Decoding: platform/media.hpp (VideoToolbox / AudioToolbox on the Mac, FFmpeg only in the Linux test
//    build) instead of libavcodec. Video arrives as tight NV12 and is copied into the title's buffers with
//    AnyPS5's pitch (256) and height (16) alignment and edge replication; audio arrives as float in WAVE
//    order and is converted to the interleaved S16 AnyPS5 produced with swresample (round to nearest, clip).
//  * Audio timestamps: the host decoder carries none, so the first packet after a start / jump / loop sets the
//    timeline and the decoded sample count advances it. The edit list's priming (AAC encoder delay) lands
//    before 0 and is cut, as FFmpeg's skip-samples side data did for AnyPS5.
//  * File access: the title's file replacement through guest calls (GuestFile), otherwise the host file of the
//    resolved guest path. The demuxer thread is a GuestThread because it calls the file replacement.
#include "prx/libSceAvPlayer/include/AvPlayer.hpp"
#include "prx/libSceAvPlayer/src/Mp4Demuxer.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/FilesystemError.hpp"
#include "platform/media.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <vector>

namespace AvPlayer {

namespace {

namespace media = rt::platform::media;

constexpr std::uint32_t VideoPitchAlignment = 256;
constexpr std::uint32_t VideoHeightAlignment = 16;
constexpr std::uint32_t VideoBufferAlignment = 0x100;
constexpr std::uint32_t AudioBufferAlignment = 0x10;
constexpr std::uint32_t AudioChunkSamples = 1024;
constexpr std::uint32_t AudioMaxChannels = 8;
constexpr std::uint32_t VideoDecodeAheadFrames = 4;
constexpr std::size_t VideoPacketLimit = 30;
constexpr std::size_t AudioPacketLimit = 8;
constexpr std::size_t AudioOnlyPacketLimit = 30;
constexpr std::uint32_t ReadChunkBytes = 1u << 20;

std::uint32_t AlignUp(std::uint32_t value, std::uint32_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

// AnyPS5's ToMillis: non-positive timestamps read as 0.
std::uint64_t ToMillisClamped(std::int64_t timestamp, std::uint32_t timescale) {
    const auto millis = mp4::ToMillis(timestamp, timescale);
    return millis > 0 ? static_cast<std::uint64_t>(millis) : 0;
}

bool IsTrackSupported(const mp4::Track& track) {
    return track.codec == mp4::Codec::H264 || track.codec == mp4::Codec::Hevc || track.codec == mp4::Codec::Aac;
}

// crop_right_offset of a video frame / stream. The consumer's visible width is width - crop_left - crop_right with
// width the 16-aligned picture width, so the crop is the alignment padding only; the extra pitch columns (pitch is
// 256-aligned) are not "cropped" from the picture. APS5_AVPLAYER_LEGACY_CROP=1 restores pitch - width.
std::uint32_t CropRightOffset(std::uint32_t width, std::uint32_t pitch) {
    return LegacyCrop() ? pitch - width : AlignUp(width, VideoHeightAlignment) - width;
}

// The SceAvPlayerVideoEx fields past the PS4 layout (all inside our 37 reserved bytes): see APS5_AVPLAYER_NO_VIDEOEX_EXT.
void FillVideoExtension(AvPlayerVideoEx& video, double frameMillis) {
    if (NoVideoExExt()) return;
    const double fps = frameMillis > 0 ? 1000.0 / frameMillis : 0.0;
    video.framerate = static_cast<std::uint32_t>(std::llround(fps));
    auto* bytes = reinterpret_cast<std::uint8_t*>(&video);
    constexpr std::uint32_t Unspecified = 2;
    std::memcpy(bytes + 48, &fps, sizeof(fps));
    std::memcpy(bytes + 56, &Unspecified, sizeof(Unspecified));
    std::memcpy(bytes + 60, &Unspecified, sizeof(Unspecified));
}

float DisplayAspect(std::uint32_t width, std::uint32_t height, std::uint32_t parNum, std::uint32_t parDen) {
    if (width == 0 || height == 0) return 0.0f;
    const double pixel = parNum > 0 && parDen > 0 ? static_cast<double>(parNum) / parDen : 1.0;
    return static_cast<float>(width * pixel / height);
}

// The host file of a guest path.
class HostFileSource final : public mp4::ByteSource {
public:
    ~HostFileSource() override {
        if (descriptor >= 0) ::close(descriptor);
    }
    bool Open(const std::string& guestPath) {
        std::filesystem::path hostPath;
        if (ResolvePathError_nid_no_patch(guestPath.c_str(), hostPath) != 0) return false;
        descriptor = ::open(hostPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (descriptor < 0) return false;
        const off_t end = ::lseek(descriptor, 0, SEEK_END);
        if (end < 0) return false;
        size = static_cast<std::uint64_t>(end);
        return true;
    }
    std::uint64_t Size() override { return size; }
    bool Read(std::uint64_t offset, void* data, std::uint32_t length) override {
        auto* out = static_cast<std::uint8_t*>(data);
        while (length > 0) {
            const ssize_t got = ::pread(descriptor, out, length, static_cast<off_t>(offset));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            out += got;
            offset += static_cast<std::uint64_t>(got);
            length -= static_cast<std::uint32_t>(got);
        }
        return true;
    }

private:
    int descriptor = -1;
    std::uint64_t size = 0;
};

// The title's file replacement (AnyPS5 FileReplacementStream): open / size / readOffset / close callbacks.
class GuestFileSource final : public mp4::ByteSource {
public:
    explicit GuestFileSource(const GuestFile& callbacks) : file(callbacks) {}
    ~GuestFileSource() override {
        if (opened) file.Close();
    }
    GuestFileSource(const GuestFileSource&) = delete;
    GuestFileSource& operator=(const GuestFileSource&) = delete;

    bool Open(const std::string& path) {
        if (file.Open(path.c_str()) < 0) return false;
        opened = true;
        size = file.Size();
        return true;
    }
    std::uint64_t Size() override { return size; }
    bool Read(std::uint64_t offset, void* data, std::uint32_t length) override {
        auto* out = static_cast<std::uint8_t*>(data);
        if (offset > size || length > size - offset) return false;
        while (length > 0) {
            const std::uint32_t request = std::min(length, ReadChunkBytes);
            const std::int32_t got = file.ReadOffset(out, offset, request);
            if (got <= 0 || static_cast<std::uint32_t>(got) > request) return false;
            out += got;
            offset += static_cast<std::uint64_t>(got);
            length -= static_cast<std::uint32_t>(got);
        }
        return true;
    }

private:
    const GuestFile& file;
    bool opened = false;
    std::uint64_t size = 0;
};

class Clock {
public:
    double Now() const {
        if (!running || paused) return base;
        const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - wall;
        return std::max(0.0, base + elapsed.count() * speed / NormalSpeed);
    }

    void Rebase(double milliseconds) {
        base = milliseconds;
        wall = std::chrono::steady_clock::now();
        running = true;
    }

    void Reset(double milliseconds) {
        base = milliseconds;
        running = false;
        paused = false;
    }

    void Pause() {
        base = Now();
        paused = true;
    }

    void Resume() {
        wall = std::chrono::steady_clock::now();
        paused = false;
    }

    void SetSpeed(std::int32_t percent) {
        base = Now();
        wall = std::chrono::steady_clock::now();
        speed = percent;
    }

private:
    double base = 0.0;
    std::chrono::steady_clock::time_point wall{};
    std::int32_t speed = NormalSpeed;
    bool running = false;
    bool paused = false;
};

enum class PacketKind { Data, Flush, Drain, End, Reopen };

struct PacketItem {
    PacketKind kind = PacketKind::Data;
    std::vector<std::uint8_t> data;
    std::int64_t pts = 0;  // track timescale
    std::uint64_t epoch = 0;
    std::uint64_t skipBefore = 0;
    int stream = -1;
};

struct Frame {
    std::uint8_t* buffer = nullptr;
    AvPlayerFrameInfoEx info{};
    std::uint64_t epoch = 0;
    bool seamless = false;
};

struct Decoder {
    std::atomic<int> stream = -1;  // demuxer track index
    int switchTo = -1;
    bool video = false;
    std::unique_ptr<media::VideoDecoder> videoCodec;
    std::unique_ptr<media::AudioDecoder> audioCodec;
    int codecTrack = -1;  // the track the open codec decodes
    std::deque<PacketItem> packets;
    std::uint64_t queuedBytes = 0;
    std::deque<Frame> frames;
    std::vector<std::uint8_t*> free;
    std::vector<std::uint8_t*> allocated;
    std::optional<Frame> current;
    std::deque<std::uint8_t*> handedOut;
    std::size_t retained = 0;
    std::uint32_t bufferSize = 0;
    std::uint64_t epoch = 0;
    std::uint64_t skipBefore = 0;
    bool seamless = false;
    bool ended = false;
    // Audio timeline (decoder thread only), set by the first packet after a start / flush / drain: the next
    // decoded sample plays at basePts / baseScale seconds + produced / rate (exact, no drift).
    bool timelineSet = false;
    std::int64_t basePts = 0;
    std::uint64_t baseScale = 1;
    std::uint64_t produced = 0;
    std::uint32_t rate = 0;
    std::thread thread;
};

class Mp4Source final : public ISource {
public:
    Mp4Source(const SourceSettings& sourceSettings, ISourceEvents& sourceEvents) : settings(sourceSettings), events(sourceEvents) {
        video.video = true;
    }

    ~Mp4Source() override {
        Stop();
        input.reset();
    }

    Mp4Source(const Mp4Source&) = delete;
    Mp4Source& operator=(const Mp4Source&) = delete;

    bool Open(const std::string& path) {
        if (settings.file->Present()) {
            auto replacement = std::make_unique<GuestFileSource>(*settings.file);
            if (!replacement->Open(path)) return false;
            input = std::move(replacement);
        } else {
            auto host = std::make_unique<HostFileSource>();
            if (!host->Open(path)) return false;
            input = std::move(host);
        }
        std::string error;
        if (!demuxer.Open(*input, &error)) {
            APS5_LOG_ERR("Could not open %s: %s", path.c_str(), error.c_str());
            return false;
        }
        const auto& tracks = demuxer.Tracks();
        for (std::size_t index = 0; index < tracks.size(); ++index) {
            if (!IsTrackSupported(tracks[index]) || tracks[index].samples.empty()) continue;
            streams.push_back({static_cast<int>(index), createStreamInfo(tracks[index]), createStreamInfoEx(tracks[index])});
        }
        for (const auto& stream : streams) duration = std::max(duration, stream.info.duration);
        next.assign(tracks.size(), 0);
        return true;
    }

    std::uint32_t StreamCount() const override { return static_cast<std::uint32_t>(streams.size()); }

    bool GetStreamInfo(std::uint32_t index, AvPlayerStreamInfo& info) const override {
        if (index >= streams.size()) return false;
        info = streams[index].info;
        return true;
    }

    bool GetStreamInfoEx(std::uint32_t index, AvPlayerStreamInfoEx& info) const override {
        if (index >= streams.size()) return false;
        info = streams[index].infoEx;
        return true;
    }

    bool EnableStream(std::uint32_t index) override {
        if (index >= streams.size() || started) return false;
        const auto type = streams[index].info.type;
        if (type == StreamTypeVideo) video.stream = streams[index].stream;
        if (type == StreamTypeAudio) audio.stream = streams[index].stream;
        return true;
    }

    bool DisableStream(std::uint32_t index) override {
        if (index >= streams.size() || started) return false;
        const auto stream = streams[index].stream;
        if (video.stream == stream) video.stream = -1;
        if (audio.stream == stream) audio.stream = -1;
        return true;
    }

    bool ChangeStream(std::uint32_t from, std::uint32_t to) override {
        if (from >= streams.size() || to >= streams.size()) return false;
        const auto& current = streams[from];
        const auto& target = streams[to];
        if (current.info.type != target.info.type) return false;
        auto& decoder = current.info.type == StreamTypeVideo ? video : audio;
        const auto& track = demuxer.Tracks()[static_cast<std::size_t>(target.stream)];
        {
            std::lock_guard lock(mutex);
            const int active = decoder.switchTo >= 0 ? decoder.switchTo : decoder.stream.load();
            if (active != current.stream) return false;
            if (current.stream == target.stream) return true;
            if (!started) {
                decoder.stream = target.stream;
                return true;
            }
            if (decoder.video && (AlignUp(track.width, VideoPitchAlignment) > pitch || AlignUp(track.height, VideoHeightAlignment) > bufferHeight)) return false;
            if (!decoder.video && (track.channels == 0 || track.channels > AudioMaxChannels)) return false;
            decoder.switchTo = target.stream;
            if (!reposition) reposition = Reposition{clockMillis(), false};
        }
        condition.notify_all();
        return true;
    }

    int Start() override {
        if (video.stream < 0 && audio.stream < 0) return SCE_AVPLAYER_ERROR_OPERATION_FAILED;
        for (auto* decoder : {&video, &audio}) {
            if (decoder->stream < 0) continue;
            const int result = openDecoder(*decoder);
            if (result != SCE_OK) {
                releaseDecoders();
                return result;
            }
        }
        addVideoDecodeAheadBuffers();
        const auto start = startOffset;
        startOffset = 0;
        seek(start);
        {
            std::lock_guard lock(mutex);
            stopping = false;
            reposition.reset();
            demuxEnded = false;
            demuxEpoch = 1;
            minEpoch = 1;
            clockEpoch = 0;
            audioDriving = false;
            presented = false;
            lastPresented = 0;
            presentationClock.Reset(static_cast<double>(start));
            for (auto* decoder : {&video, &audio}) {
                decoder->switchTo = -1;
                decoder->epoch = 1;
                decoder->skipBefore = start;
                decoder->seamless = false;
                decoder->ended = decoder->stream < 0;
                decoder->timelineSet = false;
            }
        }
        started = true;
        for (auto* decoder : {&video, &audio}) {
            if (decoder->stream >= 0) decoder->thread = std::thread([this, decoder] { decodeLoop(*decoder); });
        }
        demuxThread = GuestThread("libSceAvPlayer demuxer", [this] { demuxLoop(); });
        return SCE_OK;
    }

    void Stop() override {
        if (!started) return;
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        condition.notify_all();
        demuxThread.Join();
        for (auto* decoder : {&video, &audio}) {
            if (decoder->thread.joinable()) decoder->thread.join();
        }
        releaseDecoders();
        for (auto* decoder : {&video, &audio}) {
            if (decoder->switchTo >= 0) decoder->stream = decoder->switchTo;
            decoder->switchTo = -1;
        }
        started = false;
        paused = false;
    }

    void Pause() override {
        std::lock_guard lock(mutex);
        paused = true;
        presentationClock.Pause();
    }

    void Resume() override {
        std::lock_guard lock(mutex);
        paused = false;
        presentationClock.Resume();
    }

    void Jump(std::uint64_t milliseconds) override {
        {
            std::lock_guard lock(mutex);
            if (!started) {
                startOffset = milliseconds;
                return;
            }
            reposition = Reposition{milliseconds, true};
        }
        condition.notify_all();
    }

    void SetLooping(bool enabled) override { looping = enabled; }

    void SetSpeed(std::int32_t percent) override {
        {
            std::lock_guard lock(mutex);
            const bool forwardAgain = speed < 0 && percent > 0;
            speed = percent;
            presentationClock.SetSpeed(percent);
            if (percent != NormalSpeed) audioDriving = false;
            if (forwardAgain && started && !reposition) reposition = Reposition{clockMillis(), false};
        }
        condition.notify_all();
    }

    void SetSyncMode(std::uint32_t mode) override { syncMode = mode; }

    void SetDemuxVideoBufferSize(std::uint32_t bytes) override {
        {
            std::lock_guard lock(mutex);
            demuxVideoBytes = bytes;
        }
        condition.notify_all();
    }

    bool GetVideoData(AvPlayerFrameInfoEx& info) override {
        bool taken = false;
        {
            std::lock_guard lock(mutex);
            taken = takeVideo(info);
        }
        condition.notify_all();
        return taken;
    }

    bool GetAudioData(AvPlayerFrameInfo& info) override {
        AvPlayerFrameInfoEx extended{};
        bool taken = false;
        {
            std::lock_guard lock(mutex);
            taken = takeAudio(extended);
        }
        condition.notify_all();
        if (!taken) return false;
        info = {};
        info.p_data = static_cast<std::uint8_t*>(extended.p_data);
        info.timestamp = extended.timestamp;
        info.details.audio.channel_count = extended.details.audio.channel_count;
        info.details.audio.sample_rate = extended.details.audio.sample_rate;
        info.details.audio.size = extended.details.audio.size;
        std::memcpy(info.details.audio.language_code, extended.details.audio.language_code, sizeof(info.details.audio.language_code));
        return true;
    }

    std::uint64_t CurrentTime() override {
        std::lock_guard lock(mutex);
        return clockMillis();
    }

    bool Finished() override {
        std::lock_guard lock(mutex);
        if (!started || !demuxEnded || reposition) return false;
        for (const auto* decoder : {&video, &audio}) {
            if (decoder->stream < 0) continue;
            if (!decoder->ended || !decoder->packets.empty()) return false;
            for (const auto& frame : decoder->frames) {
                if (frame.epoch >= minEpoch) return false;
            }
        }
        return true;
    }

private:
    struct StreamEntry {
        int stream;
        AvPlayerStreamInfo info;
        AvPlayerStreamInfoEx infoEx;
    };

    struct Reposition {
        std::uint64_t target;
        bool announce;
        bool operator==(const Reposition&) const = default;
    };

    const mp4::Track& trackOf(int index) const { return demuxer.Tracks()[static_cast<std::size_t>(index)]; }

    std::uint64_t clockMillis() const {
        if (!started) return 0;
        const auto milliseconds = static_cast<std::uint64_t>(presentationClock.Now());
        return duration != 0 ? std::min(milliseconds, duration) : milliseconds;
    }

    bool takeVideo(AvPlayerFrameInfoEx& info) {
        if (!started || video.stream < 0 || speed < 0) return false;
        if (speed != NormalSpeed) dropLateAudio();
        auto& frames = video.frames;
        const bool synced = syncMode == SyncModeDefault;
        const auto stale = synced ? std::max(minEpoch, clockEpoch) : minEpoch;
        while (!frames.empty() && frames.front().epoch < stale) recycleFront(video);
        if (frames.empty()) return false;
        const auto& front = frames.front();
        if (paused && front.epoch <= clockEpoch) return false;
        // Sync mode NONE (the title calls sceAvPlayerSetAvSyncMode(h, 1) right after PostInit) drops no frames and
        // needs no audio, but a frame is still only handed out once the player's clock reaches it, as on the
        // console: the title's fetch loop (eboot fn 0xe63a40) runs "while (frame ts <= its player time)", and
        // its player time is a running maximum of sceAvPlayerCurrentTime. When a looping movie wraps, the
        // timestamps restart at 0 but that maximum does not, so a player that hands out every decoded frame at
        // once keeps that loop spinning at decode speed and every frame becomes new GPU textures (guest OOM).
        const bool gated = synced || !LegacyMode();
        if (front.epoch > clockEpoch) {
            if (synced && audioDriving && speed == NormalSpeed) return false;
            if (gated && front.seamless && presented && presentationClock.Now() < static_cast<double>(lastPresented + frameDuration())) return false;
            presentationClock.Rebase(static_cast<double>(front.info.timestamp));
            clockEpoch = front.epoch;
        }
        const auto now = presentationClock.Now();
        if (gated && static_cast<double>(front.info.timestamp) > now) return false;
        if (synced || audioDriving) {
            while (frames.size() > 1 && frames[1].epoch == frames.front().epoch && static_cast<double>(frames[1].info.timestamp) <= now) recycleFront(video);
        }
        present(video, info);
        presented = true;
        lastPresented = info.timestamp;
        if (TraceEnabled()) traceVideo(info, now);
        return true;
    }

    // APS5_TRACE_AVPLAYER: one line per frame handed out (the first 100, then every 50th) with its timestamp, the
    // presentation clock, the epoch and the rate of the last second; a stuck or too fast fetch shows here.
    void traceVideo(const AvPlayerFrameInfoEx& info, double now) {
        const auto wall = std::chrono::steady_clock::now();
        ++traceFrames;
        ++traceWindowFrames;
        if (wall - traceWindowStart >= std::chrono::seconds(1)) {
            traceRate = traceWindowFrames;
            traceWindowFrames = 0;
            traceWindowStart = wall;
        }
        if (traceFrames <= 100 || traceFrames % 50 == 0) {
            std::fprintf(stderr, "[avplayer] video #%llu ts=%llu ms clock=%.1f ms clockEpoch=%llu sync=%u loop=%d queued=%zu rate=%u fps\n",
                         static_cast<unsigned long long>(traceFrames), static_cast<unsigned long long>(info.timestamp), now,
                         static_cast<unsigned long long>(clockEpoch),
                         static_cast<unsigned>(syncMode.load()), looping.load() ? 1 : 0, video.frames.size(), traceRate);
        }
    }

    bool takeAudio(AvPlayerFrameInfoEx& info) {
        if (!started || paused || audio.stream < 0 || speed != NormalSpeed) return false;
        auto& frames = audio.frames;
        while (!frames.empty() && frames.front().epoch < minEpoch) recycleFront(audio);
        if (frames.empty()) return false;
        const auto epoch = frames.front().epoch;
        present(audio, info);
        audioDriving = true;
        clockEpoch = std::max(clockEpoch, epoch);
        presentationClock.Rebase(static_cast<double>(info.timestamp));
        return true;
    }

    AvPlayerStreamInfo createStreamInfo(const mp4::Track& track) const {
        AvPlayerStreamInfo info{};
        info.type = track.kind == mp4::TrackKind::Video ? StreamTypeVideo : StreamTypeAudio;
        info.duration = track.durationMs;
        char language[4]{};
        std::memcpy(language, track.language, 3);
        if (info.type == StreamTypeVideo) {
            info.details.video.width = AlignUp(track.width, VideoHeightAlignment);
            info.details.video.height = AlignUp(track.height, VideoHeightAlignment);
            info.details.video.aspect_ratio = DisplayAspect(track.width, track.height, track.parNum, track.parDen);
            std::memcpy(info.details.video.language_code, language, sizeof(language));
        } else {
            info.details.audio.channel_count = static_cast<std::uint16_t>(track.channels);
            info.details.audio.sample_rate = track.sampleRate;
            info.details.audio.size = 0;
            std::memcpy(info.details.audio.language_code, language, sizeof(language));
        }
        return info;
    }

    AvPlayerStreamInfoEx createStreamInfoEx(const mp4::Track& track) const {
        const auto basic = createStreamInfo(track);
        AvPlayerStreamInfoEx info{};
        info.type = basic.type;
        info.duration = basic.duration;
        if (info.type == StreamTypeVideo) {
            auto& picture = info.details.video;
            const auto streamPitch = AlignUp(track.width, VideoPitchAlignment);
            picture.width = basic.details.video.width;
            picture.height = basic.details.video.height;
            picture.aspect_ratio = basic.details.video.aspect_ratio;
            std::memcpy(picture.language_code, basic.details.video.language_code, sizeof(picture.language_code));
            picture.crop_right_offset = CropRightOffset(track.width, streamPitch);
            picture.crop_bottom_offset = picture.height - track.height;
            picture.pitch = streamPitch;
            picture.luma_bit_depth = 8;
            picture.chroma_bit_depth = 8;
            picture.video_full_range_flag = track.fullRange;
            FillVideoExtension(picture, track.FrameMillis());
        } else {
            auto& sound = info.details.audio;
            sound.channel_count = basic.details.audio.channel_count;
            sound.sample_rate = basic.details.audio.sample_rate;
            std::memcpy(sound.language_code, basic.details.audio.language_code, sizeof(sound.language_code));
        }
        return info;
    }

    int openContext(Decoder& decoder, int index) {
        const auto& track = trackOf(index);
        rt::platform::Status status = rt::platform::Status::Ok();
        if (decoder.video) {
            media::VideoDecoderConfig config;
            config.codec = track.codec == mp4::Codec::Hevc ? media::VideoCodec::Hevc : media::VideoCodec::H264;
            config.width = track.width;
            config.height = track.height;
            config.extradata = track.extradata;
            status = media::CreateVideoDecoder(config, &decoder.videoCodec);
        } else {
            media::AudioDecoderConfig config;
            config.codec = media::AudioCodec::Aac;
            config.sample_rate = track.sampleRate;
            config.channels = track.channels;
            config.config = track.extradata;
            status = media::CreateAudioDecoder(config, &decoder.audioCodec);
        }
        if (!status) {
            APS5_LOG_ERR("Could not open the host %s decoder for track %d: %s", decoder.video ? "video" : "audio", index, rt::platform::ErrName(status.err));
            return status.err == rt::platform::Err::Unsupported ? SCE_AVPLAYER_ERROR_NOT_SUPPORTED : SCE_AVPLAYER_ERROR_OPERATION_FAILED;
        }
        decoder.codecTrack = index;
        return SCE_OK;
    }

    void closeContext(Decoder& decoder) {
        decoder.videoCodec.reset();
        decoder.audioCodec.reset();
        decoder.codecTrack = -1;
    }

    int openDecoder(Decoder& decoder) {
        if (const int result = openContext(decoder, decoder.stream); result != SCE_OK) return result;
        const auto& track = trackOf(decoder.stream);
        std::uint32_t count = 0;
        bool texture = false;
        std::uint32_t alignment = 0;
        if (decoder.video) {
            if (track.width == 0 || track.height == 0) return SCE_AVPLAYER_ERROR_NOT_SUPPORTED;
            pitch = AlignUp(track.width, VideoPitchAlignment);
            bufferHeight = AlignUp(track.height, VideoHeightAlignment);
            decoder.bufferSize = pitch * bufferHeight * 3 / 2;
            count = settings.videoBuffers;
            decoder.retained = settings.videoBuffers > 3 ? settings.videoBuffers - 3 : 0;
            texture = true;
            alignment = VideoBufferAlignment;
        } else {
            if (track.channels == 0 || track.channels > AudioMaxChannels) return SCE_AVPLAYER_ERROR_NOT_SUPPORTED;
            decoder.bufferSize = AudioMaxChannels * AudioChunkSamples * sizeof(std::int16_t);
            count = settings.videoBuffers * 2;
            alignment = AudioBufferAlignment;
        }
        const auto& memory = *settings.memory;
        for (std::uint32_t index = 0; index < count; ++index) {
            void* buffer = texture ? memory.AllocateTexture(alignment, decoder.bufferSize) : memory.Allocate(alignment, decoder.bufferSize);
            if (!buffer) return SCE_AVPLAYER_ERROR_NO_MEMORY;
            decoder.allocated.push_back(static_cast<std::uint8_t*>(buffer));
            decoder.free.push_back(static_cast<std::uint8_t*>(buffer));
        }
        return SCE_OK;
    }

    void addVideoDecodeAheadBuffers() {
        if (video.stream < 0) return;
        const auto& memory = *settings.memory;
        std::vector<std::uint8_t*> extra;
        extra.reserve(VideoDecodeAheadFrames);
        for (std::uint32_t index = 0; index < VideoDecodeAheadFrames; ++index) {
            auto* buffer = static_cast<std::uint8_t*>(memory.AllocateTexture(VideoBufferAlignment, video.bufferSize));
            if (!buffer) {
                for (auto* allocated : extra) memory.DeallocateTexture(allocated);
                return;
            }
            extra.push_back(buffer);
        }
        for (auto* buffer : extra) {
            video.allocated.push_back(buffer);
            video.free.push_back(buffer);
        }
    }

    void releaseDecoders() {
        const auto& memory = *settings.memory;
        for (auto* decoder : {&video, &audio}) {
            decoder->packets.clear();
            decoder->queuedBytes = 0;
            decoder->frames.clear();
            decoder->current.reset();
            decoder->handedOut.clear();
            decoder->free.clear();
            for (auto* buffer : decoder->allocated) {
                if (decoder->video) {
                    memory.DeallocateTexture(buffer);
                } else {
                    memory.Deallocate(buffer);
                }
            }
            decoder->allocated.clear();
            closeContext(*decoder);
        }
    }

    // Every track to the sample a playback from `milliseconds` starts with: the last sync sample whose
    // presentation time is at or before it (the first sample when none is). Audio starts one sample (an AAC
    // frame) earlier: the decoder's overlap-add needs the previous frame, or the first frame decodes as a
    // ramp from silence (libavformat's seek includes the same pre-roll); its output is dropped by the skip rule.
    void seek(std::uint64_t milliseconds) {
        const auto& tracks = demuxer.Tracks();
        for (std::size_t index = 0; index < tracks.size(); ++index) {
            const auto& track = tracks[index];
            const auto target = static_cast<std::int64_t>(std::min<std::uint64_t>(milliseconds, std::numeric_limits<std::int64_t>::max() / std::max<std::uint32_t>(track.timescale, 1)) * track.timescale / 1000);
            std::size_t chosen = 0;
            for (std::size_t sample = 0; sample < track.samples.size(); ++sample) {
                if (track.samples[sample].sync && track.samples[sample].pts <= target) chosen = sample;
            }
            if (track.kind == mp4::TrackKind::Audio && chosen > 0) --chosen;
            next[index] = chosen;
        }
    }

    std::uint64_t frameDuration() const {
        const double millis = trackOf(video.stream).FrameMillis();
        return millis > 0 ? static_cast<std::uint64_t>(std::llround(millis)) : 0;
    }

    static void recycleFront(Decoder& decoder) {
        decoder.free.push_back(decoder.frames.front().buffer);
        decoder.frames.pop_front();
    }

    void present(Decoder& decoder, AvPlayerFrameInfoEx& info) {
        if (decoder.current) decoder.handedOut.push_back(decoder.current->buffer);
        while (decoder.handedOut.size() > decoder.retained) {
            decoder.free.push_back(decoder.handedOut.front());
            decoder.handedOut.pop_front();
        }
        decoder.current = std::move(decoder.frames.front());
        decoder.frames.pop_front();
        info = decoder.current->info;
    }

    void dropLateAudio() {
        if (audio.stream < 0) return;
        const auto now = presentationClock.Now();
        while (!audio.frames.empty() && (audio.frames.front().epoch < clockEpoch || static_cast<double>(audio.frames.front().info.timestamp) <= now)) recycleFront(audio);
    }

    bool demuxerSaturated() const {
        const bool videoFull = video.stream < 0 || (demuxVideoBytes != 0 ? video.queuedBytes >= demuxVideoBytes : video.packets.size() > VideoPacketLimit);
        const bool audioFull = audio.stream < 0 || audio.packets.size() > (video.stream < 0 ? AudioOnlyPacketLimit : AudioPacketLimit);
        return videoFull && audioFull;
    }

    void pushAll(PacketKind kind, std::uint64_t epoch, std::uint64_t skipBefore) {
        for (auto* decoder : {&video, &audio}) {
            if (decoder->stream < 0) continue;
            PacketItem item;
            item.kind = kind;
            item.epoch = epoch;
            item.skipBefore = skipBefore;
            decoder->packets.push_back(std::move(item));
        }
    }

    // The enabled track whose next sample decodes first (the file's interleave as libavformat reads it is
    // by position; decode time gives the same order for interleaved files and a sane one for others).
    Decoder* nextPacketSource(int* trackIndex, std::size_t* sampleIndex) {
        Decoder* best = nullptr;
        double bestTime = 0;
        for (auto* decoder : {&video, &audio}) {
            const int index = decoder->stream;
            if (index < 0) continue;
            const auto& track = trackOf(index);
            const std::size_t at = next[static_cast<std::size_t>(index)];
            if (at >= track.samples.size()) continue;
            const double time = static_cast<double>(track.samples[at].dts) / track.timescale;
            if (!best || time < bestTime) {
                best = decoder;
                bestTime = time;
                *trackIndex = index;
                *sampleIndex = at;
            }
        }
        return best;
    }

    void demuxLoop() {
        bool ended = false;
        for (;;) {
            std::optional<Reposition> requested;
            {
                std::unique_lock lock(mutex);
                condition.wait(lock, [&] { return stopping || reposition.has_value() || (!ended && !demuxerSaturated()); });
                if (stopping) break;
                requested = reposition;
            }
            if (requested) {
                seek(requested->target);
                {
                    std::lock_guard lock(mutex);
                    if (reposition == requested) reposition.reset();
                    presentationClock.Rebase(static_cast<double>(requested->target));
                    ++demuxEpoch;
                    minEpoch = demuxEpoch;
                    for (auto* decoder : {&video, &audio}) {
                        if (decoder->stream < 0) continue;
                        decoder->packets.clear();
                        decoder->queuedBytes = 0;
                        while (!decoder->frames.empty()) recycleFront(*decoder);
                    }
                    for (auto* decoder : {&video, &audio}) {
                        if (decoder->switchTo < 0) continue;
                        decoder->stream = decoder->switchTo;
                        PacketItem reopen;
                        reopen.kind = PacketKind::Reopen;
                        reopen.epoch = demuxEpoch;
                        reopen.stream = decoder->switchTo;
                        decoder->packets.push_back(std::move(reopen));
                        decoder->switchTo = -1;
                    }
                    pushAll(PacketKind::Flush, demuxEpoch, requested->target);
                    demuxEnded = false;
                    audioDriving = false;
                }
                condition.notify_all();
                if (requested->announce) events.OnWarning(SCE_AVPLAYER_ERROR_WAR_JUMP_COMPLETE);
                ended = false;
                continue;
            }
            int trackIndex = -1;
            std::size_t sampleIndex = 0;
            Decoder* target = nextPacketSource(&trackIndex, &sampleIndex);
            bool readFailed = false;
            PacketItem item;
            if (target) {
                const auto& sample = trackOf(trackIndex).samples[sampleIndex];
                item.data.resize(sample.size);
                readFailed = !input->Read(sample.offset, item.data.data(), sample.size);
                item.pts = sample.pts;
                ++next[static_cast<std::size_t>(trackIndex)];
            }
            if (!target || readFailed) {
                if (readFailed) {
                    APS5_LOG_ERR("Could not read a sample of track %d", trackIndex);
                    events.OnError();
                } else if (looping) {
                    seek(0);
                    {
                        std::lock_guard lock(mutex);
                        ++demuxEpoch;
                        pushAll(PacketKind::Drain, demuxEpoch, 0);
                    }
                    condition.notify_all();
                    events.OnWarning(SCE_AVPLAYER_ERROR_WAR_LOOPING_BACK);
                    continue;
                }
                {
                    std::lock_guard lock(mutex);
                    pushAll(PacketKind::End, demuxEpoch, 0);
                    demuxEnded = true;
                }
                condition.notify_all();
                ended = true;
                continue;
            }
            {
                std::lock_guard lock(mutex);
                item.kind = PacketKind::Data;
                item.epoch = demuxEpoch;
                item.stream = trackIndex;
                target->queuedBytes += item.data.size();
                target->packets.push_back(std::move(item));
            }
            condition.notify_all();
        }
    }

    void decodeLoop(Decoder& decoder) {
        std::vector<media::VideoFrame> pictures;
        std::vector<media::AudioFrame> sounds;
        for (;;) {
            PacketItem item;
            {
                std::unique_lock lock(mutex);
                condition.wait(lock, [&] { return stopping || !decoder.packets.empty(); });
                if (stopping) break;
                item = std::move(decoder.packets.front());
                decoder.packets.pop_front();
                if (item.kind == PacketKind::Data) decoder.queuedBytes -= item.data.size();
            }
            switch (item.kind) {
            case PacketKind::Data: {
                if (decoder.codecTrack < 0 || item.stream != decoder.codecTrack) break;
                if (decoder.video) {
                    pictures.clear();
                    const auto status = decoder.videoCodec->Decode(item.data.data(), item.data.size(), item.pts, pictures);
                    if (!status) APS5_LOG_ERR("Could not decode a video sample: %s", rt::platform::ErrName(status.err));
                    deliverPictures(decoder, pictures);
                } else {
                    if (!decoder.timelineSet) {
                        decoder.basePts = item.pts;
                        decoder.baseScale = trackOf(decoder.codecTrack).timescale;
                        decoder.produced = 0;
                        decoder.rate = 0;
                        decoder.timelineSet = true;
                    }
                    sounds.clear();
                    const auto status = decoder.audioCodec->Decode(item.data.data(), item.data.size(), sounds);
                    if (!status) APS5_LOG_ERR("Could not decode an audio sample: %s", rt::platform::ErrName(status.err));
                    deliverSounds(decoder, sounds);
                }
                break;
            }
            case PacketKind::Reopen:
                closeContext(decoder);
                if (openContext(decoder, item.stream) != SCE_OK) {
                    closeContext(decoder);
                    events.OnError();
                }
                decoder.timelineSet = false;
                break;
            case PacketKind::Flush: {
                if (decoder.videoCodec) decoder.videoCodec->Flush();
                if (decoder.audioCodec) decoder.audioCodec->Reset();
                decoder.timelineSet = false;
                std::lock_guard lock(mutex);
                decoder.epoch = item.epoch;
                decoder.skipBefore = item.skipBefore;
                decoder.seamless = false;
                decoder.ended = false;
                break;
            }
            case PacketKind::Drain:
            case PacketKind::End: {
                if (decoder.videoCodec) {
                    pictures.clear();
                    const auto status = decoder.videoCodec->Drain(pictures);
                    if (!status) APS5_LOG_ERR("Could not drain the video decoder: %s", rt::platform::ErrName(status.err));
                    deliverPictures(decoder, pictures);
                    decoder.videoCodec->Flush();
                }
                if (decoder.audioCodec) decoder.audioCodec->Reset();
                decoder.timelineSet = false;
                std::lock_guard lock(mutex);
                if (item.kind == PacketKind::End) {
                    decoder.ended = true;
                } else {
                    decoder.epoch = item.epoch;
                    decoder.skipBefore = 0;
                    decoder.seamless = true;
                }
                break;
            }
            }
            condition.notify_all();
        }
    }

    void deliverPictures(Decoder& decoder, std::vector<media::VideoFrame>& pictures) {
        for (auto& picture : pictures) {
            if (!deliverVideo(decoder, picture)) return;
        }
    }

    void deliverSounds(Decoder& decoder, std::vector<media::AudioFrame>& sounds) {
        for (auto& sound : sounds) {
            if (!deliverAudio(decoder, sound)) return;
        }
    }

    enum class Acquire { Buffer, Stale, Stopping };

    Acquire acquireBuffer(Decoder& decoder, std::uint64_t epoch, std::uint8_t*& buffer) {
        std::unique_lock lock(mutex);
        condition.wait(lock, [&] { return stopping || !decoder.free.empty() || epoch < minEpoch; });
        if (stopping) return Acquire::Stopping;
        if (epoch < minEpoch) return Acquire::Stale;
        buffer = decoder.free.back();
        decoder.free.pop_back();
        return Acquire::Buffer;
    }

    void publish(Decoder& decoder, Frame frame) {
        {
            std::lock_guard lock(mutex);
            if (frame.epoch < minEpoch) {
                decoder.free.push_back(frame.buffer);
            } else {
                decoder.frames.push_back(frame);
            }
        }
        condition.notify_all();
    }

    bool deliverVideo(Decoder& decoder, const media::VideoFrame& frame) {
        const int index = decoder.codecTrack;
        const auto timestamp = ToMillisClamped(frame.pts, trackOf(index).timescale);
        std::uint64_t epoch = 0;
        std::uint64_t skipBefore = 0;
        bool seamless = false;
        {
            std::lock_guard lock(mutex);
            epoch = decoder.epoch;
            skipBefore = decoder.skipBefore;
            seamless = decoder.seamless;
            decoder.seamless = false;
        }
        if (timestamp + frameDuration() <= skipBefore) {
            std::lock_guard lock(mutex);
            decoder.seamless = seamless;
            return true;
        }
        const auto width = frame.width;
        const auto height = frame.height;
        if (width == 0 || height == 0 || AlignUp(width, VideoPitchAlignment) > pitch || AlignUp(height, VideoHeightAlignment) > bufferHeight) {
            APS5_LOG_ERR("Video frame %ux%u exceeds the %ux%u output buffers", width, height, pitch, bufferHeight);
            events.OnError();
            return false;
        }
        const std::size_t chromaPitchIn = (width + 1u) & ~1u;
        const std::size_t chromaRows = (height + 1) / 2;
        if (frame.nv12.size() < std::size_t{width} * height + chromaPitchIn * chromaRows) {
            APS5_LOG_CHARS_ERR("The host video decoder returned a short NV12 picture");
            events.OnError();
            return false;
        }
        std::uint8_t* buffer = nullptr;
        if (const auto acquired = acquireBuffer(decoder, epoch, buffer); acquired != Acquire::Buffer) return acquired == Acquire::Stale;
        auto* chroma = buffer + static_cast<std::size_t>(pitch) * bufferHeight;
        const std::uint8_t* lumaIn = frame.nv12.data();
        const std::uint8_t* chromaIn = lumaIn + std::size_t{width} * height;
        for (std::uint32_t row = 0; row < height; ++row) {
            std::uint8_t* out = buffer + static_cast<std::size_t>(row) * pitch;
            std::memcpy(out, lumaIn + std::size_t{row} * width, width);
            std::memset(out + width, out[width - 1], pitch - width);
        }
        for (std::size_t row = 0; row < chromaRows; ++row) {
            std::uint8_t* out = chroma + row * pitch;
            std::memcpy(out, chromaIn + row * chromaPitchIn, chromaPitchIn);
            for (std::size_t column = chromaPitchIn; column + 1 < pitch; column += 2) {
                out[column] = out[chromaPitchIn - 2];
                out[column + 1] = out[chromaPitchIn - 1];
            }
        }
        for (std::uint32_t row = height; row < bufferHeight; ++row) std::memcpy(buffer + static_cast<std::size_t>(row) * pitch, buffer + static_cast<std::size_t>(height - 1) * pitch, pitch);
        for (std::size_t row = chromaRows; row < bufferHeight / 2; ++row) std::memcpy(chroma + row * pitch, chroma + (chromaRows - 1) * pitch, pitch);
        Frame output{buffer, {}, epoch, seamless};
        auto& info = output.info;
        const auto& track = trackOf(index);
        const auto alignedWidth = AlignUp(width, VideoHeightAlignment);
        const auto alignedHeight = AlignUp(height, VideoHeightAlignment);
        info.p_data = buffer;
        info.timestamp = timestamp;
        info.details.video.width = alignedWidth;
        info.details.video.height = alignedHeight;
        info.details.video.aspect_ratio = DisplayAspect(width, height, track.parNum, track.parDen);
        std::memcpy(info.details.video.language_code, track.language, 3);
        info.details.video.crop_left_offset = 0;
        info.details.video.crop_right_offset = CropRightOffset(width, pitch);
        info.details.video.crop_top_offset = 0;
        info.details.video.crop_bottom_offset = alignedHeight - height;
        info.details.video.pitch = pitch;
        info.details.video.luma_bit_depth = 8;
        info.details.video.chroma_bit_depth = 8;
        info.details.video.video_full_range_flag = frame.full_range;
        FillVideoExtension(info.details.video, track.FrameMillis());
        if (TraceEnabled()) {
            static std::atomic<unsigned> logged{0};
            if (logged.fetch_add(1) < 3) {
                const auto& v = info.details.video;
                std::fprintf(stderr, "[avplayer] frame info: p_data=%p bufBytes=%u luma=%p chroma=%p src=%ux%u width=%u height=%u pitch=%u crop l/r/t/b=%u/%u/%u/%u => visible %ux%u fps=%u fullRange=%d legacyCrop=%d extOff=%d\n",
                             static_cast<void*>(buffer), decoder.bufferSize, static_cast<void*>(buffer), static_cast<void*>(chroma), width, height, v.width, v.height, v.pitch,
                             v.crop_left_offset, v.crop_right_offset, v.crop_top_offset, v.crop_bottom_offset,
                             v.width - v.crop_left_offset - v.crop_right_offset, v.height - v.crop_top_offset - v.crop_bottom_offset, v.framerate,
                             v.video_full_range_flag ? 1 : 0, LegacyCrop() ? 1 : 0, NoVideoExExt() ? 1 : 0);
            }
        }
        publish(decoder, output);
        return true;
    }

    static std::int16_t ToS16(float value) {
        const float scaled = std::nearbyint(value * 32768.0f);
        return static_cast<std::int16_t>(std::clamp(scaled, -32768.0f, 32767.0f));
    }

    bool deliverAudio(Decoder& decoder, const media::AudioFrame& frame) {
        const int index = decoder.codecTrack;
        const auto channels = frame.channels;
        if (channels == 0 || channels > AudioMaxChannels || frame.sample_rate == 0 || frame.pcm.size() < std::size_t{frame.frames} * channels) {
            events.OnError();
            return false;
        }
        // Position the frame on the timeline (a change of the output rate starts a new base at the current point).
        if (decoder.rate != frame.sample_rate) {
            if (decoder.rate != 0) {
                decoder.basePts = decoder.basePts * static_cast<std::int64_t>(decoder.rate) + static_cast<std::int64_t>(decoder.produced * decoder.baseScale);
                decoder.baseScale *= decoder.rate;
            }
            decoder.rate = frame.sample_rate;
            decoder.produced = 0;
        }
        // Samples before 0 (the edit list's priming) are cut: sample n plays at (basePts * rate + n * baseScale)
        // / (baseScale * rate) s, negative while n < -basePts * rate / baseScale.
        const auto rateScale = static_cast<__int128>(decoder.baseScale) * frame.sample_rate;
        const auto origin = static_cast<__int128>(decoder.basePts) * frame.sample_rate;  // in 1 / rateScale s
        const auto position = [&](std::uint64_t sample) { return origin + static_cast<__int128>(sample) * decoder.baseScale; };
        std::uint32_t first = 0;
        while (first < frame.frames && position(decoder.produced + first) < 0) ++first;
        const std::uint64_t frameStart = decoder.produced;
        decoder.produced += frame.frames;
        if (first >= frame.frames) return true;
        const std::uint32_t samplesLeft = frame.frames - first;
        const auto millisAt = [&](std::uint64_t sample) { return static_cast<std::uint64_t>(position(sample) * 1000 / rateScale); };
        const auto timestamp = millisAt(frameStart + first);
        std::uint64_t epoch = 0;
        std::uint64_t skipBefore = 0;
        {
            std::lock_guard lock(mutex);
            epoch = decoder.epoch;
            skipBefore = decoder.skipBefore;
        }
        if (timestamp + static_cast<std::uint64_t>(samplesLeft) * 1000 / frame.sample_rate <= skipBefore) return true;
        for (std::uint32_t offset = 0; offset < samplesLeft; offset += AudioChunkSamples) {
            const auto samples = std::min(samplesLeft - offset, AudioChunkSamples);
            std::uint8_t* buffer = nullptr;
            if (const auto acquired = acquireBuffer(decoder, epoch, buffer); acquired != Acquire::Buffer) return acquired == Acquire::Stale;
            auto* out = reinterpret_cast<std::int16_t*>(buffer);
            const float* in = frame.pcm.data() + (std::size_t{first} + offset) * channels;
            for (std::size_t i = 0; i < std::size_t{samples} * channels; ++i) out[i] = ToS16(in[i]);
            const auto size = static_cast<std::uint32_t>(samples * channels * sizeof(std::int16_t));
            Frame chunk{buffer, {}, epoch, false};
            chunk.info.p_data = buffer;
            chunk.info.timestamp = millisAt(frameStart + first + offset);
            chunk.info.details.audio.channel_count = static_cast<std::uint16_t>(channels);
            chunk.info.details.audio.sample_rate = frame.sample_rate;
            chunk.info.details.audio.size = size;
            std::memcpy(chunk.info.details.audio.language_code, trackOf(index).language, 3);
            publish(decoder, chunk);
        }
        return true;
    }

    SourceSettings settings;
    ISourceEvents& events;
    std::unique_ptr<mp4::ByteSource> input;
    mp4::Demuxer demuxer;
    std::vector<StreamEntry> streams;
    std::vector<std::size_t> next;  // per demuxer track: the next sample to read (demuxer thread, or Start)
    std::uint64_t duration = 0;

    std::mutex mutex;
    std::condition_variable condition;
    Decoder video;
    Decoder audio;
    GuestThread demuxThread;
    bool started = false;
    bool stopping = false;
    bool paused = false;
    bool demuxEnded = false;
    std::atomic_bool looping = false;
    std::atomic<std::uint32_t> syncMode = SyncModeDefault;
    std::int32_t speed = NormalSpeed;
    std::optional<Reposition> reposition;
    std::uint32_t demuxVideoBytes = 0;
    std::uint64_t startOffset = 0;
    std::uint64_t demuxEpoch = 0;
    std::uint64_t minEpoch = 0;
    std::uint64_t clockEpoch = 0;
    bool audioDriving = false;
    bool presented = false;
    std::uint64_t lastPresented = 0;
    Clock presentationClock;
    std::uint64_t traceFrames = 0;
    std::uint32_t traceWindowFrames = 0;
    std::uint32_t traceRate = 0;
    std::chrono::steady_clock::time_point traceWindowStart{};

    std::uint32_t pitch = 0;
    std::uint32_t bufferHeight = 0;
};

}

std::unique_ptr<ISource> OpenSource(const SourceSettings& settings, const std::string& path, ISourceEvents& events) {
    auto source = std::make_unique<Mp4Source>(settings, events);
    if (!source->Open(path)) return nullptr;
    return source;
}

}
