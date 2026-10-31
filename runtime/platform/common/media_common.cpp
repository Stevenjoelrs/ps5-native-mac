// Container-level helpers of the media decoder interface (platform/media.hpp), shared by the macOS and
// Linux implementations: avcC/hvcC parameter-set records (ISO 14496-15), ADTS headers and AAC
// AudioSpecificConfig / ES descriptors (ISO 14496-3, 14496-1).
#include "platform/media.hpp"

namespace rt::platform::media {

namespace {
std::uint32_t Be16(const std::uint8_t* p) { return (std::uint32_t{p[0]} << 8) | p[1]; }
}  // namespace

bool ParseAvcC(const std::uint8_t* data, std::size_t size, ParameterSets* out) {
    // configurationVersion(1) profile(1) compat(1) level(1) 111111 lengthSizeMinusOne(2)
    // 111 numSPS(5) { len(2) sps } numPPS(1) { len(2) pps } [high-profile extensions ignored]
    if (data == nullptr || size < 7 || data[0] != 1) return false;
    ParameterSets sets;
    sets.nal_length_size = (data[4] & 3u) + 1;
    std::size_t at = 5;
    for (int list = 0; list < 2; ++list) {
        if (at >= size) return false;
        const std::uint32_t count = list == 0 ? (data[at] & 0x1Fu) : data[at];
        ++at;
        for (std::uint32_t i = 0; i < count; ++i) {
            if (at + 2 > size) return false;
            const std::uint32_t length = Be16(data + at);
            at += 2;
            if (length == 0 || at + length > size) return false;
            sets.nal_units.emplace_back(data + at, data + at + length);
            at += length;
        }
    }
    if (sets.nal_units.empty() || sets.nal_length_size == 3) return false;
    *out = std::move(sets);
    return true;
}

bool ParseHvcC(const std::uint8_t* data, std::size_t size, ParameterSets* out) {
    // 22 fixed bytes (lengthSizeMinusOne in the low 2 bits of byte 21), numOfArrays(1),
    // then { array_completeness|reserved|NAL_unit_type(1) numNalus(2) { len(2) nal } }
    if (data == nullptr || size < 23 || data[0] != 1) return false;
    ParameterSets sets;
    sets.nal_length_size = (data[21] & 3u) + 1;
    const std::uint32_t arrays = data[22];
    std::size_t at = 23;
    for (std::uint32_t a = 0; a < arrays; ++a) {
        if (at + 3 > size) return false;
        const std::uint32_t count = Be16(data + at + 1);
        at += 3;
        for (std::uint32_t i = 0; i < count; ++i) {
            if (at + 2 > size) return false;
            const std::uint32_t length = Be16(data + at);
            at += 2;
            if (length == 0 || at + length > size) return false;
            sets.nal_units.emplace_back(data + at, data + at + length);
            at += length;
        }
    }
    if (sets.nal_units.empty() || sets.nal_length_size == 3) return false;
    *out = std::move(sets);
    return true;
}

bool ParseAdts(const std::uint8_t* data, std::size_t size, AdtsHeader* out) {
    if (data == nullptr || size < 7 || data[0] != 0xFF || (data[1] & 0xF6u) != 0xF0u) return false;
    AdtsHeader h;
    h.header_bytes = (data[1] & 1u) ? 7u : 9u;  // protection_absent = 1: no CRC
    h.object_type = (data[2] >> 6) + 1u;
    h.frequency_index = (data[2] >> 2) & 0xFu;
    h.channel_config = ((data[2] & 1u) << 2) | (data[3] >> 6);
    h.frame_bytes = ((std::uint32_t{data[3]} & 3u) << 11) | (std::uint32_t{data[4]} << 3) | (data[5] >> 5);
    h.raw_blocks = data[6] & 3u;
    if (h.frame_bytes < h.header_bytes || h.frequency_index > 12) return false;
    *out = h;
    return true;
}

std::uint32_t AacSampleRate(std::uint32_t index) {
    static constexpr std::uint32_t rates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    return index < 13 ? rates[index] : 0;
}

std::vector<std::uint8_t> AacAudioSpecificConfig(std::uint32_t objectType, std::uint32_t frequencyIndex, std::uint32_t channelConfig) {
    const std::uint32_t bits = ((objectType & 0x1Fu) << 11) | ((frequencyIndex & 0xFu) << 7) | ((channelConfig & 0xFu) << 3);
    return {static_cast<std::uint8_t>(bits >> 8), static_cast<std::uint8_t>(bits)};
}

std::vector<std::uint8_t> AacEsdsCookie(const std::vector<std::uint8_t>& asc) {
    // ES_Descriptor(0x03) { ES_ID(2) flags(1) DecoderConfigDescriptor(0x04) { objectTypeIndication 0x40
    // (MPEG-4 audio), streamType 0x15 (audio, upstream 0, reserved 1), bufferSizeDB(3), maxBitrate(4),
    // avgBitrate(4), DecoderSpecificInfo(0x05) { asc } } SLConfigDescriptor(0x06) { predefined 2 } }.
    // Lengths use the 4-byte expandable form, as FFmpeg's audiotoolboxdec writes them for AudioToolbox.
    std::vector<std::uint8_t> out;
    auto descriptor = [&out](std::uint8_t tag, std::size_t length) {
        out.push_back(tag);
        for (int shift = 21; shift > 0; shift -= 7) out.push_back(static_cast<std::uint8_t>(0x80u | ((length >> shift) & 0x7Fu)));
        out.push_back(static_cast<std::uint8_t>(length & 0x7Fu));
    };
    const std::size_t specific = 5 + asc.size();
    const std::size_t decoderConfig = 13 + specific;
    const std::size_t slConfig = 5 + 1;
    descriptor(0x03, 3 + 5 + decoderConfig + slConfig);
    out.insert(out.end(), {0x00, 0x00, 0x00});
    descriptor(0x04, decoderConfig);
    out.insert(out.end(), {0x40, 0x15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    descriptor(0x05, asc.size());
    out.insert(out.end(), asc.begin(), asc.end());
    descriptor(0x06, 1);
    out.push_back(0x02);
    return out;
}

}  // namespace rt::platform::media
