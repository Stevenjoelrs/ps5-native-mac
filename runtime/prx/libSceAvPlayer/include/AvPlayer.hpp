// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported from AnyPS5 core/libs/prx/libSceAvPlayer/include/AvPlayer.hpp (GPL-2.0, commit 5507642). Port changes:
//  * The title's memory, file and event replacements are guest code: GuestMemory / GuestFile wrap them and call
//    through rt::guest::Call (prx port rule: never through a host function pointer). Without a memory
//    replacement the buffers come from the guest heap (host functions, called directly), as in AnyPS5.
//  * The player's own threads that run guest callbacks (the controller: events and the auto start; the
//    demuxer: file replacement reads) are guest threads (GuestThread: guest stack + rt::guest::ThreadEnter).
#ifndef CORE_LIBS_PRX_LIBSCEAVPLAYER_INCLUDE_AVPLAYER_HPP
#define CORE_LIBS_PRX_LIBSCEAVPLAYER_INCLUDE_AVPLAYER_HPP

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include "SceTypes.hpp"
#include "prx/libkernel/Time/include/TimedWait.hpp"

namespace AvPlayer {

constexpr int SCE_OK = 0;
constexpr int SCE_AVPLAYER_ERROR_INVALID_PARAMS = static_cast<int>(0x806A0001u);
constexpr int SCE_AVPLAYER_ERROR_OPERATION_FAILED = static_cast<int>(0x806A0002u);
constexpr int SCE_AVPLAYER_ERROR_NO_MEMORY = static_cast<int>(0x806A0003u);
constexpr int SCE_AVPLAYER_ERROR_NOT_SUPPORTED = static_cast<int>(0x806A0004u);
constexpr int SCE_AVPLAYER_ERROR_WAR_LOOPING_BACK = static_cast<int>(0x806A00A1u);
constexpr int SCE_AVPLAYER_ERROR_WAR_JUMP_COMPLETE = static_cast<int>(0x806A00A3u);

constexpr std::int32_t EventStateStop = 0x01;
constexpr std::int32_t EventStateReady = 0x02;
constexpr std::int32_t EventStatePlay = 0x03;
constexpr std::int32_t EventStatePause = 0x04;
constexpr std::int32_t EventWarningId = 0x20;

constexpr std::uint32_t StreamTypeVideo = 1;
constexpr std::uint32_t StreamTypeAudio = 0;
constexpr std::uint32_t StreamTypeTimedText = 2;

constexpr std::uint32_t SourceTypeUnknown = 0;
constexpr std::uint32_t SourceTypeFileMp4 = 1;
constexpr std::uint32_t SourceTypeHls = 8;

constexpr std::uint32_t SyncModeDefault = 0;
constexpr std::uint32_t SyncModeNone = 1;

constexpr std::int32_t NormalSpeed = 100;

// Switches (read once from the environment):
//  * APS5_AVPLAYER_LEGACY=1  restores the previous video delivery (in sync mode NONE every decoded frame is
//    handed out at once, ungated by the presentation clock).
//  * APS5_TRACE_AVPLAYER=1   logs the title's AvPlayer calls and every video frame handed out, to stderr.
inline bool EnvFlag(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}
inline bool LegacyMode() {
    static const bool legacy = EnvFlag("APS5_AVPLAYER_LEGACY");
    return legacy;
}
inline bool TraceEnabled() {
    static const bool trace = EnvFlag("APS5_TRACE_AVPLAYER");
    return trace;
}
//  * APS5_AVPLAYER_LEGACY_CROP=1  restores crop_right_offset = pitch - width. The title (Unreal's media code) sizes
//    its NV12->RGB output as width - crop_left - crop_right, so a 378-wide movie in a 512-pixel pitch came out
//    384 - 134 = 250 pixels wide (a third of the picture cut off). Default now: crop_right = alignedWidth - width
//    (6 here), the same rule crop_bottom_offset already follows, so the visible size is the real 378x150.
//  * APS5_AVPLAYER_NO_VIDEOEX_EXT=1  leaves the PS5 SceAvPlayerVideoEx tail (framerate, colour primaries, transfer
//    characteristics) zero, as before. Default now: filled as Kyty does (double framerate at +48, u32 colour
//    primaries at +56 and transfer characteristics at +60, both 2 = unspecified; plus the PS4 u32 framerate at +16).
inline bool LegacyCrop() {
    static const bool legacy = EnvFlag("APS5_AVPLAYER_LEGACY_CROP");
    return legacy;
}
inline bool NoVideoExExt() {
    static const bool off = EnvFlag("APS5_AVPLAYER_NO_VIDEOEX_EXT");
    return off;
}

// The title's memory replacement (guest functions), or the guest heap when the title gave none.
class GuestMemory {
public:
    explicit GuestMemory(const AvPlayerMemAllocator& replacement);
    void* Allocate(std::uint32_t alignment, std::uint32_t size) const;
    void Deallocate(void* memory) const;
    void* AllocateTexture(std::uint32_t alignment, std::uint32_t size) const;
    void DeallocateTexture(void* memory) const;

private:
    AvPlayerMemAllocator guest{};
    bool guestGeneral = false;
    bool guestTexture = false;
};

// The title's file replacement (guest functions); Present() is false when the title gave none (or an
// incomplete set, which AnyPS5 ignores too).
class GuestFile {
public:
    explicit GuestFile(const AvPlayerFileReplacement& replacement);
    bool Present() const { return present; }
    std::int32_t Open(const char* path) const;
    std::int32_t Close() const;
    std::int32_t ReadOffset(std::uint8_t* buffer, std::uint64_t position, std::uint32_t length) const;
    std::uint64_t Size() const;

private:
    AvPlayerFileReplacement guest{};
    bool present = false;
};

// A host thread that is a guest thread for its whole life (guest stack mapped in the guest arena, entered
// through the bridge), so the body may call guest functions.
class GuestThread {
public:
    GuestThread() = default;
    GuestThread(const char* name, std::function<void()> body);
    GuestThread(GuestThread&&) noexcept = default;
    GuestThread& operator=(GuestThread&&) noexcept = default;
    ~GuestThread();
    bool Joinable() const { return thread.joinable(); }
    void Join();

private:
    std::thread thread;
};

class ISourceEvents {
public:
    virtual ~ISourceEvents() = default;
    virtual void OnWarning(std::int32_t code) = 0;
    virtual void OnError() = 0;
};

struct SourceSettings {
    const GuestMemory* memory;
    const GuestFile* file;
    std::uint32_t videoBuffers;
};

class ISource {
public:
    virtual ~ISource() = default;
    virtual std::uint32_t StreamCount() const = 0;
    virtual bool GetStreamInfo(std::uint32_t index, AvPlayerStreamInfo& info) const = 0;
    virtual bool GetStreamInfoEx(std::uint32_t index, AvPlayerStreamInfoEx& info) const = 0;
    virtual bool EnableStream(std::uint32_t index) = 0;
    virtual bool DisableStream(std::uint32_t index) = 0;
    virtual bool ChangeStream(std::uint32_t from, std::uint32_t to) = 0;
    virtual int Start() = 0;
    virtual void Stop() = 0;
    virtual void Pause() = 0;
    virtual void Resume() = 0;
    virtual void Jump(std::uint64_t milliseconds) = 0;
    virtual void SetLooping(bool looping) = 0;
    virtual void SetSpeed(std::int32_t speed) = 0;
    virtual void SetSyncMode(std::uint32_t mode) = 0;
    virtual void SetDemuxVideoBufferSize(std::uint32_t bytes) = 0;
    virtual bool GetVideoData(AvPlayerFrameInfoEx& info) = 0;
    virtual bool GetAudioData(AvPlayerFrameInfo& info) = 0;
    virtual std::uint64_t CurrentTime() = 0;
    virtual bool Finished() = 0;
};

std::unique_ptr<ISource> OpenSource(const SourceSettings& settings, const std::string& path, ISourceEvents& events);

std::uint32_t DetectSourceType(std::string_view path);

class Player final : public AvPlayerInternal, private ISourceEvents {
public:
    Player(const AvPlayerInitData& init, std::uint32_t bufferCount);
    ~Player();
    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;

    int PostInit(const AvPlayerPostInitData& data);
    int AddSource(std::string_view path, std::uint32_t sourceType);
    int StreamCount();
    int GetStreamInfo(std::uint32_t index, AvPlayerStreamInfo& info);
    int GetStreamInfoEx(std::uint32_t index, AvPlayerStreamInfoEx& info);
    int EnableStream(std::uint32_t index);
    int DisableStream(std::uint32_t index);
    int ChangeStream(std::uint32_t from, std::uint32_t to);
    int Start();
    int Stop();
    int Pause();
    int Resume();
    int JumpToTime(std::uint64_t milliseconds);
    int SetLooping(bool enabled);
    int SetTrickSpeed(std::int32_t trickSpeed);
    int SetAvSyncMode(std::uint32_t mode);
    bool GetVideoData(AvPlayerFrameInfoEx& info);
    bool GetVideoData(AvPlayerFrameInfo& info);
    bool GetAudioData(AvPlayerFrameInfo& info);
    bool IsActive();
    std::uint64_t CurrentTime();

private:
    enum class State { Initial, Ready, Play, Pause, Stop, EndOfFile, Error };

    struct Event {
        std::int32_t id;
        std::int32_t warning;
        bool autoStart;
        bool error;
    };

    void OnWarning(std::int32_t code) override;
    void OnError() override;
    void queue(const Event& event);
    void controllerLoop();
    void deliver(const Event& event);
    void autoStart();
    void checkEndOfFile();
    bool readyLocked() const;
    int startLocked();
    int stopLocked();

    GuestFile file;
    GuestMemory memory;
    AvPlayerEventReplacement callback{};
    bool autoStartEnabled = false;
    char language[4]{};
    std::uint32_t videoBuffers = 2;

    std::mutex mutex;
    std::unique_ptr<ISource> source;
    State state = State::Initial;
    State previous = State::Initial;
    bool looping = false;
    std::int32_t speed = NormalSpeed;
    std::uint32_t syncMode = SyncModeDefault;
    std::uint32_t demuxVideoBytes = 0;

    std::mutex eventMutex;
    TimedWait::Condition eventCondition;
    std::deque<Event> events;
    bool quit = false;
    GuestThread controller;
};

}

#endif
