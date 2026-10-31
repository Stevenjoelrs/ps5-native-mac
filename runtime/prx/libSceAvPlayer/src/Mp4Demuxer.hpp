// ISO base media file (MP4 / QuickTime) demuxer for libSceAvPlayer.
//
// Port addition: AnyPS5's AvPlayer opened its sources with FFmpeg's libavformat. The native Mac runtime links no
// FFmpeg, so the container is parsed here (ISO/IEC 14496-12 and -14, 14496-15 for avcC/hvcC) and the samples go
// to the host decoders of platform/media.hpp. What it reads:
//   * moov/mvhd, trak/tkhd, mdia/mdhd (timescale, duration, language), hdlr ('vide' / 'soun'),
//     stbl: stsd (avc1/avc3 + avcC, hvc1/hev1 + hvcC, mp4a + esds; pasp, colr 'nclx'), stts, ctts, stsc,
//     stsz/stz2, stco/co64, stss;
//   * edts/elst: leading empty edits (a presentation delay) and one media segment at rate 1;
//   * fragmented files: mvex/trex defaults, moof/traf with tfhd, tfdt and trun (all optional fields).
// Anything else the playback would depend on (several media segments in an edit list, a rate other than 1,
// encrypted sample entries, a sample description change inside a track) makes Open fail with a message instead
// of playing the file wrong (the fail-loudly rule); tracks of other codecs are listed as Codec::Other and never played.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace AvPlayer::mp4 {

// Random-access byte source (the host file, or the title's file replacement callbacks).
class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual std::uint64_t Size() = 0;
    // Reads exactly `size` bytes at `offset`; false on a short read or an error.
    virtual bool Read(std::uint64_t offset, void* data, std::uint32_t size) = 0;
};

enum class TrackKind : std::uint8_t { Video, Audio, Other };
enum class Codec : std::uint8_t { H264, Hevc, Aac, Other };

struct Sample {
    std::uint64_t offset = 0;
    std::uint32_t size = 0;
    std::uint32_t duration = 0;  // track timescale
    std::int64_t dts = 0;        // track timescale, edit list applied
    std::int64_t pts = 0;        // track timescale, composition offset and edit list applied (may be < 0)
    bool sync = true;
};

struct Track {
    std::uint32_t id = 0;
    TrackKind kind = TrackKind::Other;
    Codec codec = Codec::Other;
    std::uint32_t timescale = 0;
    std::uint64_t durationMs = 0;  // presentation duration (edit list, else mdhd, else the samples)
    char language[4] = {};         // ISO 639-2/T from mdhd ("und" when unspecified)
    // Video: coded size from the sample entry, pixel aspect from 'pasp' (1:1 without), full range from 'colr'.
    std::uint32_t width = 0, height = 0;
    std::uint32_t parNum = 1, parDen = 1;
    bool fullRange = false;
    // Audio: from the AudioSpecificConfig (the sample entry's values when it leaves them open).
    std::uint32_t channels = 0, sampleRate = 0;
    std::uint32_t aacObjectType = 0;
    // avcC / hvcC record, or the AAC AudioSpecificConfig.
    std::vector<std::uint8_t> extradata;
    std::vector<Sample> samples;  // decode order

    double FrameMillis() const;  // average sample duration in milliseconds (0 without samples)
};

class Demuxer {
public:
    // Parses the file's index. false with `error` set if the file is not a playable ISO media file.
    bool Open(ByteSource& source, std::string* error);
    const std::vector<Track>& Tracks() const { return tracks; }

private:
    std::vector<Track> tracks;
};

// Milliseconds of a track-timescale timestamp (rounded toward minus infinity, so negative stays negative).
std::int64_t ToMillis(std::int64_t value, std::uint32_t timescale);

}  // namespace AvPlayer::mp4
