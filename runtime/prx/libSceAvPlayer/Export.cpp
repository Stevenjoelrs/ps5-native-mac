// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported from AnyPS5 core/libs/prx/libSceAvPlayer/Export.cpp (GPL-2.0, commit 5507642). Port changes: exports are
// published under their NIDs (APS5_EXPORT); sceAvPlayerSetLogCallback, sceAvPlayerSetAvailableBandwidth and
// sceAvPlayerStartEx are not built (AnyPS5 accepts and ignores their arguments, a silent stub by the fail-loudly rule,
// and Silent Hill imports none of them; item PX-AVPLAYER).

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>
#include "SceTypes.hpp"
#include "prx/libSceAvPlayer/include/AvPlayer.hpp"
#include "prx/libc/include/General.hpp"

using namespace AvPlayer;

namespace {

Player* ToPlayer(AvPlayerInternal* h) {
    return static_cast<Player*>(h);
}

std::uint32_t VideoBufferCount(std::int32_t requested) {
    return static_cast<std::uint32_t>(std::clamp(requested, 2, 16));
}

constexpr std::size_t Ps5InitDataExSize = 0x230;
constexpr std::size_t Ps5AutoStartOffset = 0x74;
constexpr std::size_t Ps5VideoFrameBuffersOffset = 0x228;

}

#pragma GCC visibility push(default)
extern "C" {

int APS5_VABI sceAvPlayerAddSource(AvPlayerInternal* h, const char* filename) {
    if (!h || !filename) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    if (TraceEnabled()) std::fprintf(stderr, "[avplayer] AddSource %p '%s'\n", static_cast<void*>(h), filename);
    return ToPlayer(h)->AddSource(filename, SourceTypeUnknown);
}

int APS5_VABI sceAvPlayerAddSourceEx(AvPlayerInternal* h, uint32_t uri_type, const AvPlayerSourceDetails* source_details) {
    if (!h || uri_type != 0 || !source_details || !source_details->uri.name) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    if (TraceEnabled()) std::fprintf(stderr, "[avplayer] AddSourceEx %p '%.*s' type=%u\n", static_cast<void*>(h), static_cast<int>(source_details->uri.length), source_details->uri.name, static_cast<unsigned>(source_details->source_type));
    return ToPlayer(h)->AddSource(std::string_view(source_details->uri.name, source_details->uri.length), source_details->source_type);
}

int APS5_VABI sceAvPlayerChangeStream(AvPlayerInternal* h, uint32_t old_stream_id, uint32_t new_stream_id) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    return ToPlayer(h)->ChangeStream(old_stream_id, new_stream_id);
}

int APS5_VABI sceAvPlayerClose(AvPlayerInternal* h) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    delete ToPlayer(h);
    return SCE_OK;
}

uint64_t APS5_VABI sceAvPlayerCurrentTime(AvPlayerInternal* h) {
    if (!h) return static_cast<uint64_t>(static_cast<int64_t>(SCE_AVPLAYER_ERROR_INVALID_PARAMS));
    const auto time = ToPlayer(h)->CurrentTime();
    if (TraceEnabled()) {
        static std::atomic<unsigned> calls{0};
        const auto n = calls.fetch_add(1);
        if (n < 50 || n % 200 == 0) std::fprintf(stderr, "[avplayer] CurrentTime #%u -> %llu ms\n", n, static_cast<unsigned long long>(time));
    }
    return time;
}

int APS5_VABI sceAvPlayerDisableStream(AvPlayerInternal* h, uint32_t stream_id) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    return ToPlayer(h)->DisableStream(stream_id);
}

int APS5_VABI sceAvPlayerEnableStream(AvPlayerInternal* h, uint32_t stream_id) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    return ToPlayer(h)->EnableStream(stream_id);
}

Bool APS5_VABI sceAvPlayerGetAudioData(AvPlayerInternal* h, AvPlayerFrameInfo* audio_info) {
    if (!h || !audio_info) return false;
    return ToPlayer(h)->GetAudioData(*audio_info);
}

int APS5_VABI sceAvPlayerGetStreamInfo(AvPlayerInternal* h, uint32_t stream_id, AvPlayerStreamInfo* info) {
    if (!h || !info) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    return ToPlayer(h)->GetStreamInfo(stream_id, *info);
}

int APS5_VABI sceAvPlayerGetStreamInfoEx(AvPlayerInternal* h, uint32_t stream_id, AvPlayerStreamInfoEx* info) {
    if (!h || !info) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    const int result = ToPlayer(h)->GetStreamInfoEx(stream_id, *info);
    if (TraceEnabled() && result == SCE_OK && info->type == StreamTypeVideo) {
        const auto& v = info->details.video;
        std::fprintf(stderr, "[avplayer] GetStreamInfoEx(%u) video: width=%u height=%u pitch=%u crop l/r/t/b=%u/%u/%u/%u => visible %ux%u this_size=%llu\n",
                     static_cast<unsigned>(stream_id), v.width, v.height, v.pitch, v.crop_left_offset, v.crop_right_offset, v.crop_top_offset, v.crop_bottom_offset,
                     v.width - v.crop_left_offset - v.crop_right_offset, v.height - v.crop_top_offset - v.crop_bottom_offset, static_cast<unsigned long long>(info->this_size));
    }
    return result;
}

Bool APS5_VABI sceAvPlayerGetVideoData(AvPlayerInternal* h, AvPlayerFrameInfo* video_info) {
    if (!h || !video_info) return false;
    return ToPlayer(h)->GetVideoData(*video_info);
}

Bool APS5_VABI sceAvPlayerGetVideoDataEx(AvPlayerInternal* h, AvPlayerFrameInfoEx* video_info) {
    if (!h || !video_info) return false;
    const bool taken = ToPlayer(h)->GetVideoData(*video_info);
    if (TraceEnabled() && !taken) {
        // Collapse the "nothing due" returns: one line per 200 (the taken frames are logged by the source).
        static std::atomic<unsigned> empty{0};
        const auto n = empty.fetch_add(1);
        if (n < 20 || n % 200 == 0) std::fprintf(stderr, "[avplayer] GetVideoDataEx -> false (#%u)\n", n);
    }
    return taken;
}

AvPlayerInternal* APS5_VABI sceAvPlayerInit(AvPlayerInitData* init) {
    if (!init) return nullptr;
    return new Player(*init, VideoBufferCount(init->num_output_video_framebuffers));
}

int APS5_VABI sceAvPlayerInitEx(const AvPlayerInitDataEx* init_ex, AvPlayerInternal** handle) {
    if (!init_ex || !handle) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    AvPlayerInitData init{};
    init.memory_replacement = init_ex->memory_replacement;
    init.file_replacement = init_ex->file_replacement;
    init.event_replacement = init_ex->event_replacement;
    init.debug_level = init_ex->debug_level;
    if (init_ex->this_size >= Ps5InitDataExSize) {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(init_ex);
        std::memcpy(&init.num_output_video_framebuffers, bytes + Ps5VideoFrameBuffersOffset, sizeof(init.num_output_video_framebuffers));
        init.auto_start = bytes[Ps5AutoStartOffset] != 0;
    } else {
        init.num_output_video_framebuffers = init_ex->num_output_video_framebuffers;
        init.auto_start = init_ex->auto_start;
    }
    init.default_language = init_ex->default_language;
    *handle = new Player(init, VideoBufferCount(init.num_output_video_framebuffers));
    return SCE_OK;
}

Bool APS5_VABI sceAvPlayerIsActive(AvPlayerInternal* h) {
    if (!h) return false;
    return ToPlayer(h)->IsActive();
}

int APS5_VABI sceAvPlayerJumpToTime(AvPlayerInternal* h, uint64_t time_ms) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    if (TraceEnabled()) std::fprintf(stderr, "[avplayer] JumpToTime %llu ms\n", static_cast<unsigned long long>(time_ms));
    return ToPlayer(h)->JumpToTime(time_ms);
}

int APS5_VABI sceAvPlayerPause(AvPlayerInternal* h) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    return ToPlayer(h)->Pause();
}

int APS5_VABI sceAvPlayerPostInit(AvPlayerInternal* h, const AvPlayerPostInitData* post_init) {
    if (!h || !post_init) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    if (TraceEnabled()) {
        // Raw first 0x48 bytes: demux buffer size, then the video decoder init (type / parameters) at +4 (shadPS4 layout) or +8 (Kyty).
        std::uint32_t words[18];
        std::memcpy(words, post_init, sizeof(words));
        std::fprintf(stderr, "[avplayer] PostInit raw:");
        for (const auto word : words) std::fprintf(stderr, " %08x", static_cast<unsigned>(word));
        std::fprintf(stderr, "\n");
    }
    return ToPlayer(h)->PostInit(*post_init);
}

int APS5_VABI sceAvPlayerResume(AvPlayerInternal* h) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    return ToPlayer(h)->Resume();
}

int APS5_VABI sceAvPlayerSetAvSyncMode(AvPlayerInternal* h, uint32_t sync_mode) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    if (TraceEnabled()) std::fprintf(stderr, "[avplayer] SetAvSyncMode %u\n", static_cast<unsigned>(sync_mode));
    return ToPlayer(h)->SetAvSyncMode(sync_mode);
}



int APS5_VABI sceAvPlayerSetLooping(AvPlayerInternal* h, Bool loop) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    if (TraceEnabled()) std::fprintf(stderr, "[avplayer] SetLooping %d\n", static_cast<int>(loop));
    return ToPlayer(h)->SetLooping(loop != 0);
}

int APS5_VABI sceAvPlayerSetTrickSpeed(AvPlayerInternal* h, int32_t trick_speed) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    return ToPlayer(h)->SetTrickSpeed(trick_speed);
}

int APS5_VABI sceAvPlayerStart(AvPlayerInternal* h) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    if (TraceEnabled()) std::fprintf(stderr, "[avplayer] Start\n");
    return ToPlayer(h)->Start();
}


int APS5_VABI sceAvPlayerStop(AvPlayerInternal* h) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    if (TraceEnabled()) std::fprintf(stderr, "[avplayer] Stop\n");
    return ToPlayer(h)->Stop();
}

int APS5_VABI sceAvPlayerStreamCount(AvPlayerInternal* h) {
    if (!h) return SCE_AVPLAYER_ERROR_INVALID_PARAMS;
    return ToPlayer(h)->StreamCount();
}

}
#pragma GCC visibility pop

APS5_EXPORT("KMcEa+rHsIo", sceAvPlayerAddSource);
APS5_EXPORT("x8uvuFOPZhU", sceAvPlayerAddSourceEx);
APS5_EXPORT("buMCiJftcfw", sceAvPlayerChangeStream);
APS5_EXPORT("NkJwDzKmIlw", sceAvPlayerClose);
APS5_EXPORT("wwM99gjFf1Y", sceAvPlayerCurrentTime);
APS5_EXPORT("BOVKAzRmuTQ", sceAvPlayerDisableStream);
APS5_EXPORT("ODJK2sn9w4A", sceAvPlayerEnableStream);
APS5_EXPORT("Wnp1OVcrZgk", sceAvPlayerGetAudioData);
APS5_EXPORT("d8FcbzfAdQw", sceAvPlayerGetStreamInfo);
APS5_EXPORT("ctTAcF5DiKQ", sceAvPlayerGetStreamInfoEx);
APS5_EXPORT("o3+RWnHViSg", sceAvPlayerGetVideoData);
APS5_EXPORT("JdksQu8pNdQ", sceAvPlayerGetVideoDataEx);
APS5_EXPORT("aS66RI0gGgo", sceAvPlayerInit);
APS5_EXPORT("o9eWRkSL+M4", sceAvPlayerInitEx);
APS5_EXPORT("UbQoYawOsfY", sceAvPlayerIsActive);
APS5_EXPORT("XC9wM+xULz8", sceAvPlayerJumpToTime);
APS5_EXPORT("9y5v+fGN4Wk", sceAvPlayerPause);
APS5_EXPORT("HD1YKVU26-M", sceAvPlayerPostInit);
APS5_EXPORT("w5moABNwnRY", sceAvPlayerResume);
APS5_EXPORT("k-q+xOxdc3E", sceAvPlayerSetAvSyncMode);
APS5_EXPORT("OVths0xGfho", sceAvPlayerSetLooping);
APS5_EXPORT("av8Z++94rs0", sceAvPlayerSetTrickSpeed);
APS5_EXPORT("ET4Gr-Uu07s", sceAvPlayerStart);
APS5_EXPORT("ZC17w3vB5Lo", sceAvPlayerStop);
APS5_EXPORT("hdTyRzCXQeQ", sceAvPlayerStreamCount);
