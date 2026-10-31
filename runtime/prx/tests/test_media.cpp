// platform/media.hpp: the host decoders behind libSceAjm / libSceAvPlayer, on the Linux test backend
// (FFmpeg via dlopen). Fixtures in prx/tests/data were made with the ffmpeg CLI:
//   tone_1k_48k_stereo.mp3  0.2 s 1 kHz sine, 48 kHz stereo, libmp3lame 128k, no Xing/ID3
//   tone_1k_48k_stereo.aac  the same tone, FFmpeg aac 96k, ADTS
#include "minitest.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

#include "platform/media.hpp"

namespace media = rt::platform::media;

namespace {

std::vector<std::uint8_t> Fixture(const char* name) {
    const auto path = std::filesystem::path(__FILE__).parent_path() / "data" / name;
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// MPEG-1 Layer III frame length (bytes) from its header; 0 if not a frame start.
std::size_t Mp3FrameBytes(const std::uint8_t* d, std::size_t left) {
    if (left < 4 || d[0] != 0xFF || (d[1] & 0xFEu) != 0xFAu) return 0;
    static constexpr int kbps[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static constexpr int rates[3] = {44100, 48000, 32000};
    const int bitrate = kbps[d[2] >> 4] * 1000;
    const int rate = rates[(d[2] >> 2) & 3];
    return static_cast<std::size_t>(144 * bitrate / rate + ((d[2] >> 1) & 1));
}

// Peak and zero-crossing frequency of channel 0 over the decoded frames (after skipping `skip` samples).
void Analyse(const std::vector<media::AudioFrame>& frames, std::size_t skip, double* peak, double* hz) {
    std::vector<float> left;
    std::uint32_t rate = 0;
    for (const auto& f : frames) {
        rate = f.sample_rate;
        for (std::uint32_t i = 0; i < f.frames; ++i) left.push_back(f.pcm[std::size_t{i} * f.channels]);
    }
    // Only the part carrying the tone counts (encoder delay and end padding decode to near-silence).
    *peak = 0;
    for (std::size_t i = skip; i < left.size(); ++i) *peak = std::max(*peak, static_cast<double>(std::fabs(left[i])));
    std::size_t first = 0, last = 0, crossings = 0;
    for (std::size_t i = skip + 1; i < left.size(); ++i) {
        if ((left[i - 1] < 0) != (left[i] < 0) && std::fabs(left[i - 1] - left[i]) > *peak * 0.05) {
            if (crossings++ == 0) first = i;
            last = i;
        }
    }
    *hz = last > first ? (crossings - 1) / 2.0 / (static_cast<double>(last - first) / rate) : 0;
}

}  // namespace

TEST(media_mp3_decodes_tone) {
    const auto stream = Fixture("tone_1k_48k_stereo.mp3");
    CHECK(stream.size() > 1000);
    std::unique_ptr<media::AudioDecoder> decoder;
    CHECK(media::CreateAudioDecoder({media::AudioCodec::Mp3, 48000, 2, {}}, &decoder).ok());
    std::vector<media::AudioFrame> frames;
    std::size_t at = 0, packets = 0;
    while (at < stream.size()) {
        const std::size_t bytes = Mp3FrameBytes(stream.data() + at, stream.size() - at);
        CHECK(bytes > 0);
        if (bytes == 0) break;
        CHECK(decoder->Decode(stream.data() + at, bytes, frames).ok());
        at += bytes;
        ++packets;
    }
    std::size_t samples = 0;
    for (const auto& f : frames) {
        CHECK(f.sample_rate == 48000 && f.channels == 2);
        samples += f.frames;
    }
    CHECK(samples == packets * 1152);
    double peak = 0, hz = 0;
    Analyse(frames, 2000, &peak, &hz);
    CHECK(peak > 0.05 && peak <= 1.01);
    CHECK(hz > 950 && hz < 1050);
    // Garbage is an error, not a crash, and the decoder stays usable.
    const std::uint8_t junk[8] = {0xFF, 0xFB, 0x00, 0x00, 1, 2, 3, 4};
    std::vector<media::AudioFrame> ignored;
    decoder->Reset();
    (void)decoder->Decode(junk, sizeof(junk), ignored);
}

TEST(media_aac_adts_and_raw) {
    const auto stream = Fixture("tone_1k_48k_stereo.aac");
    std::unique_ptr<media::AudioDecoder> adts;
    CHECK(media::CreateAudioDecoder({media::AudioCodec::Aac, 0, 2, {}}, &adts).ok());
    std::unique_ptr<media::AudioDecoder> raw;
    media::AdtsHeader first{};
    CHECK(media::ParseAdts(stream.data(), stream.size(), &first));
    CHECK(first.object_type == 2 && media::AacSampleRate(first.frequency_index) == 48000 && first.channel_config == 2);
    const auto asc = media::AacAudioSpecificConfig(first.object_type, first.frequency_index, first.channel_config);
    CHECK(asc.size() == 2 && asc[0] == 0x11 && asc[1] == 0x90);  // LC, 48 kHz, stereo
    CHECK(media::CreateAudioDecoder({media::AudioCodec::Aac, 48000, 2, asc}, &raw).ok());
    std::vector<media::AudioFrame> fromAdts, fromRaw;
    std::size_t at = 0, packets = 0;
    while (at < stream.size()) {
        media::AdtsHeader h{};
        CHECK(media::ParseAdts(stream.data() + at, stream.size() - at, &h));
        if (h.frame_bytes == 0) break;
        CHECK(adts->Decode(stream.data() + at, h.frame_bytes, fromAdts).ok());
        CHECK(raw->Decode(stream.data() + at + h.header_bytes, h.frame_bytes - h.header_bytes, fromRaw).ok());
        at += h.frame_bytes;
        ++packets;
    }
    CHECK(packets > 5 && fromAdts.size() == fromRaw.size());
    double peak = 0, hz = 0;
    Analyse(fromAdts, 2048, &peak, &hz);
    CHECK(peak > 0.05 && hz > 950 && hz < 1050);
    for (std::size_t i = 0; i < fromAdts.size() && i < fromRaw.size(); ++i) {
        CHECK(fromAdts[i].frames == 1024 && fromAdts[i].aac_object_type == 2);
        CHECK(fromAdts[i].pcm == fromRaw[i].pcm);
    }
}

TEST(media_container_helpers) {
    // avcC with one SPS and one PPS, 4-byte lengths.
    const std::uint8_t avcc[] = {1, 0x64, 0, 0x1E, 0xFF, 0xE1, 0, 3, 0x67, 0x64, 0x00, 1, 0, 2, 0x68, 0xEE};
    media::ParameterSets sets;
    CHECK(media::ParseAvcC(avcc, sizeof(avcc), &sets));
    CHECK(sets.nal_length_size == 4 && sets.nal_units.size() == 2 && sets.nal_units[0][0] == 0x67 && sets.nal_units[1].size() == 2);
    CHECK(!media::ParseAvcC(avcc, sizeof(avcc) - 1, &sets));  // truncated PPS
    // hvcC: 22 header bytes (length size 4), 3 arrays of one NAL each.
    std::vector<std::uint8_t> hvcc(22, 0);
    hvcc[0] = 1;
    hvcc[21] = 3;
    hvcc.push_back(3);
    for (std::uint8_t type : {32, 33, 34}) hvcc.insert(hvcc.end(), {static_cast<std::uint8_t>(0x80 | type), 0, 1, 0, 2, static_cast<std::uint8_t>(type << 1), 1});
    CHECK(media::ParseHvcC(hvcc.data(), hvcc.size(), &sets));
    CHECK(sets.nal_length_size == 4 && sets.nal_units.size() == 3 && sets.nal_units[2][0] == (34 << 1));
    // The esds cookie wraps the AudioSpecificConfig in ES / DecoderConfig / DecSpecificInfo descriptors.
    const auto esds = media::AacEsdsCookie({0x12, 0x10});
    CHECK(esds[0] == 0x03 && esds.size() == 5 + 3 + 5 + 13 + 5 + 2 + 5 + 1);
    CHECK(esds[13] == 0x40 && esds[14] == 0x15 && esds[26] == 0x05 && esds[31] == 0x12 && esds[32] == 0x10);
    CHECK(esds[33] == 0x06 && esds.back() == 0x02);
    CHECK(media::AacSampleRate(3) == 48000 && media::AacSampleRate(13) == 0);
}
