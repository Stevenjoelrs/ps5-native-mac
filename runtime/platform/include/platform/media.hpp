// Host media decoders for libSceAjm (MP3, AAC, Opus) and libSceAvPlayer (H.264 / HEVC video, AAC audio).
//
// The PS5 decodes these in hardware (ACP/AJM for audio, the video decoder block for AvPlayer). The native
// runtime decodes them with the host's own codecs:
//   * macOS (the target): AudioToolbox AudioConverter for MP3 / AAC (LC and HE) / Opus, VideoToolbox
//     VTDecompressionSession for H.264 / HEVC (hardware decode on Apple silicon). The frameworks are loaded
//     with dlopen and their C entry points declared in platform/macos/media_macos.cpp (the zig cross build has
//     no Apple SDK; same pattern as audio_macos.cpp).
//   * Linux (unit-test host only): FFmpeg's libavcodec/libswscale, dlopen'ed from the system (headers in
//     third_party/ffmpeg). It exists so the library tests decode real streams in the sandbox.
// ATRAC9 is not here: no host codec decodes it; libSceAjm/libSceNgs2 use LibAtrac9 (third_party/LibAtrac9)
// directly on both hosts.
//
// Contract shared by both implementations:
//   * Audio is returned as interleaved 32-bit float in [-1, 1]; multichannel order is the WAVE/SMPTE order
//     (L R C LFE Ls Rs [Lb Rb]), which is the order the PS5 libraries hand to the title.
//   * Video is returned in presentation order as 8-bit NV12 with a tight pitch (= width): `width * height`
//     luma bytes, then `width * ((height + 1) / 2)` interleaved CbCr bytes (width rounded up to even).
//   * Decoders are not thread-safe; one owner thread at a time. No exceptions cross this interface.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "platform/status.hpp"

namespace rt::platform::media {

// ---- audio ----

enum class AudioCodec : std::uint8_t {
    Mp3,   // MPEG-1/2/2.5 Layer III; one packet = one frame including its 4-byte header
    Aac,   // MPEG-4 AAC (LC, HE-AAC v1/v2); raw access units with `config` = AudioSpecificConfig, or ADTS frames
    Opus,  // one Opus packet (RFC 6716) per Decode; 48 kHz output
};

struct AudioDecoderConfig {
    AudioCodec codec = AudioCodec::Mp3;
    std::uint32_t sample_rate = 0;  // MP3 / raw AAC: stream rate; Opus: 48000
    std::uint32_t channels = 0;     // 1..8
    // AAC: the AudioSpecificConfig (2+ bytes) for raw access units; empty = ADTS input (the decoder reads
    // each frame's ADTS header). Opus: an RFC 7845 "OpusHead" header (needed for channel mapping family 1,
    // i.e. more than 2 channels); empty = family 0. MP3: unused.
    std::vector<std::uint8_t> config;
};

struct AudioFrame {
    std::uint32_t sample_rate = 0;
    std::uint32_t channels = 0;
    std::uint32_t frames = 0;           // samples per channel
    std::int32_t aac_object_type = 0;   // AAC only: 2 = LC, 5 = HE (SBR), 29 = HE v2 (PS); 0 otherwise / unknown
    std::vector<float> pcm;             // frames * channels, interleaved
};

class AudioDecoder {
public:
    virtual ~AudioDecoder() = default;
    // Decodes one packet; appends zero or more frames to `out` (a codec may hold data back for its delay).
    // Err::Invalid: the packet could not be decoded (bad data); the decoder stays usable.
    virtual Status Decode(const std::uint8_t* data, std::size_t size, std::vector<AudioFrame>& out) = 0;
    // Drops all internal state (overlap, delay lines, bit reservoir) as after a seek.
    virtual void Reset() = 0;
};

// Err::Unsupported if the host has no decoder for this codec/configuration, Err::Invalid for a bad config.
Status CreateAudioDecoder(const AudioDecoderConfig& config, std::unique_ptr<AudioDecoder>* out);

// ---- video ----

enum class VideoCodec : std::uint8_t {
    H264,  // samples are length-prefixed NAL units (ISO 14496-15 "avc1"), extradata = avcC
    Hevc,  // samples are length-prefixed NAL units ("hvc1"/"hev1"), extradata = hvcC
};

struct VideoDecoderConfig {
    VideoCodec codec = VideoCodec::H264;
    std::uint32_t width = 0;   // coded size from the container (sample description)
    std::uint32_t height = 0;
    std::vector<std::uint8_t> extradata;  // avcC / hvcC record
};

struct VideoFrame {
    std::int64_t pts = 0;       // the pts given to Decode for this picture
    std::uint32_t width = 0;    // displayed (cropped) size
    std::uint32_t height = 0;
    bool full_range = false;    // video_full_range_flag of the stream
    std::vector<std::uint8_t> nv12;  // see the header comment for the layout
};

class VideoDecoder {
public:
    virtual ~VideoDecoder() = default;
    // Decodes one sample (access unit) with presentation time `pts` (any unit; it is only carried through and
    // used for ordering). Appends the pictures that became ready, in presentation order.
    virtual Status Decode(const std::uint8_t* data, std::size_t size, std::int64_t pts, std::vector<VideoFrame>& out) = 0;
    // End of stream: returns every picture still held for reordering, in presentation order.
    virtual Status Drain(std::vector<VideoFrame>& out) = 0;
    // Drops everything held (seek). The next sample must be a random-access point.
    virtual void Flush() = 0;
};

Status CreateVideoDecoder(const VideoDecoderConfig& config, std::unique_ptr<VideoDecoder>* out);

// ---- helpers shared by both implementations (platform/common/media_common.cpp) ----

// Parameter sets of an avcC / hvcC record: NAL units without length prefixes, and the sample length-prefix size.
struct ParameterSets {
    std::vector<std::vector<std::uint8_t>> nal_units;  // avcC: SPS..., PPS...; hvcC: VPS, SPS, PPS (array order)
    std::uint32_t nal_length_size = 4;
};
bool ParseAvcC(const std::uint8_t* data, std::size_t size, ParameterSets* out);
bool ParseHvcC(const std::uint8_t* data, std::size_t size, ParameterSets* out);

// ADTS header (ISO 14496-3 1.A.2). False if `data` does not start with a valid header.
struct AdtsHeader {
    std::uint32_t frame_bytes = 0;   // whole frame including the header
    std::uint32_t header_bytes = 0;  // 7, or 9 with CRC
    std::uint32_t object_type = 0;   // profile + 1 (2 = LC)
    std::uint32_t frequency_index = 0;
    std::uint32_t channel_config = 0;
    std::uint32_t raw_blocks = 0;    // number_of_raw_data_blocks_in_frame
};
bool ParseAdts(const std::uint8_t* data, std::size_t size, AdtsHeader* out);
// Sampling frequency of an MPEG-4 frequency index (0..12), 0 for others.
std::uint32_t AacSampleRate(std::uint32_t frequency_index);
// The 2-byte AudioSpecificConfig for (object type, frequency index, channel configuration).
std::vector<std::uint8_t> AacAudioSpecificConfig(std::uint32_t object_type, std::uint32_t frequency_index, std::uint32_t channel_config);
// An MPEG-4 ES descriptor ("esds" payload) carrying an AudioSpecificConfig: the AudioToolbox AAC magic cookie.
std::vector<std::uint8_t> AacEsdsCookie(const std::vector<std::uint8_t>& audio_specific_config);

}  // namespace rt::platform::media
