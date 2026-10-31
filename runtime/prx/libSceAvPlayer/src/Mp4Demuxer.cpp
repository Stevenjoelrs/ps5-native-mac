// ISO base media file demuxer for libSceAvPlayer (see Mp4Demuxer.hpp). Port addition, no AnyPS5 counterpart
// (AnyPS5 used libavformat). Box layouts: ISO/IEC 14496-12:2015 §8, 14496-14 §5.6 (esds), 14496-3 §1.6.2.1
// (AudioSpecificConfig); QuickTime sound sample description versions 1 and 2 for .mov files.
#include "Mp4Demuxer.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <map>
#include <optional>

namespace AvPlayer::mp4 {

namespace {

constexpr std::uint32_t Tag(const char (&s)[5]) {
    return (std::uint32_t(std::uint8_t(s[0])) << 24) | (std::uint32_t(std::uint8_t(s[1])) << 16) | (std::uint32_t(std::uint8_t(s[2])) << 8) | std::uint8_t(s[3]);
}

// The moov box is read whole; a larger one is not a movie index any title ships.
constexpr std::uint64_t MaxIndexBytes = 256ull << 20;
// Sample counts come from the file: a table or a fragment run may claim up to 2^32 samples with a handful of
// bytes (a constant-size stsz, a trun without per-sample fields). A played track holds at most this many
// samples (about 155 hours of 30 fps video, 100 hours of 48 kHz AAC), and every sample must lie inside the
// file, so a hostile count fails Open instead of allocating gigabytes or spinning for billions of iterations.
constexpr std::uint64_t MaxTrackSamples = 1ull << 24;

struct Reader {
    const std::uint8_t* data;
    std::size_t size;
    std::size_t at = 0;
    bool ok = true;

    bool Has(std::size_t n) const { return ok && size - at >= n && at <= size; }
    void Skip(std::size_t n) {
        if (!Has(n)) { ok = false; at = size; return; }
        at += n;
    }
    std::uint8_t U8() {
        if (!Has(1)) { ok = false; return 0; }
        return data[at++];
    }
    std::uint16_t U16() { const std::uint16_t hi = U8(); return static_cast<std::uint16_t>((hi << 8) | U8()); }
    std::uint32_t U24() { const std::uint32_t hi = U16(); return (hi << 8) | U8(); }
    std::uint32_t U32() { const std::uint32_t hi = U16(); return (hi << 16) | U16(); }
    std::uint64_t U64() { const std::uint64_t hi = U32(); return (hi << 32) | U32(); }
    Reader Sub(std::size_t n) {
        if (!Has(n)) { ok = false; return {data, 0, 0, false}; }
        Reader r{data + at, n};
        at += n;
        return r;
    }
};

struct Box {
    std::uint32_t type = 0;
    Reader body{nullptr, 0};
};

// Next child box of `r`; false at the end (or on a malformed header, which sets r.ok = false).
bool NextBox(Reader& r, Box& box) {
    if (!r.ok || r.size - r.at < 8) return false;
    std::uint64_t size = r.U32();
    box.type = r.U32();
    std::size_t header = 8;
    if (size == 1) {
        size = r.U64();
        header = 16;
    } else if (size == 0) {
        size = r.size - r.at + 8;
    }
    if (size < header || size - header > r.size - r.at) {
        r.ok = false;
        return false;
    }
    box.body = r.Sub(static_cast<std::size_t>(size - header));
    return r.ok;
}

std::optional<Reader> Child(Reader parent, std::uint32_t type) {
    Box box;
    while (NextBox(parent, box)) {
        if (box.type == type) return box.body;
    }
    return std::nullopt;
}

struct Edit {
    std::int64_t mediaTime = 0;   // track timescale: subtracted from the media timestamps
    std::int64_t delay = 0;       // track timescale: leading empty edits, added
    std::uint64_t durationMs = 0; // the media segment's presentation duration (0 = unknown)
    bool present = false;
};

struct TrackBuild {
    Track track;
    Edit edit;
    std::uint64_t mdhdDuration = 0;
    std::uint32_t sampleEntries = 0;
    // trex defaults for fragments
    std::uint32_t defaultDescription = 1, defaultDuration = 0, defaultSize = 0, defaultFlags = 0;
    std::int64_t nextFragmentDts = 0;  // raw (pre-edit) decode time after the last sample
    std::uint64_t fileSize = 0;        // bound for sample counts and offsets
};

std::uint32_t SampleRateOfIndex(std::uint32_t index) {
    static constexpr std::uint32_t rates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    return index < 13 ? rates[index] : 0;
}

struct Bits {
    const std::uint8_t* data;
    std::size_t size;
    std::size_t bit = 0;
    bool ok = true;
    std::uint32_t Read(unsigned n) {
        std::uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i) {
            if (bit >= size * 8) { ok = false; return 0; }
            v = (v << 1) | ((data[bit >> 3] >> (7 - (bit & 7))) & 1u);
            ++bit;
        }
        return v;
    }
};

// AudioSpecificConfig (14496-3 §1.6.2.1): object type, sampling rate (the SBR extension rate for explicit
// HE-AAC signalling), channel configuration.
bool ParseAudioSpecificConfig(const std::vector<std::uint8_t>& asc, Track& track) {
    Bits b{asc.data(), asc.size()};
    const auto objectType = [&] {
        std::uint32_t t = b.Read(5);
        if (t == 31) t = 32 + b.Read(6);
        return t;
    };
    const auto rate = [&] {
        const std::uint32_t index = b.Read(4);
        return index == 15 ? b.Read(24) : SampleRateOfIndex(index);
    };
    std::uint32_t type = objectType();
    std::uint32_t sampleRate = rate();
    const std::uint32_t channelConfig = b.Read(4);
    if (type == 5 || type == 29) {  // explicit SBR / PS: the extension (output) rate, then the core type
        sampleRate = rate();
        objectType();
    }
    if (!b.ok || sampleRate == 0) return false;
    static constexpr std::uint32_t channelsOfConfig[8] = {0, 1, 2, 3, 4, 5, 6, 8};
    track.aacObjectType = type;
    track.sampleRate = sampleRate;
    if (channelConfig != 0 && channelConfig < 8) track.channels = channelsOfConfig[channelConfig];
    if (type == 29 && track.channels == 1) track.channels = 2;  // parametric stereo decodes to stereo
    return true;
}

// MPEG-4 descriptor length (14496-1 §8.3.3: up to four 7-bit groups).
std::size_t DescriptorLength(Reader& r) {
    std::size_t length = 0;
    for (int i = 0; i < 4; ++i) {
        const std::uint8_t b = r.U8();
        length = (length << 7) | (b & 0x7Fu);
        if ((b & 0x80u) == 0) break;
    }
    return length;
}

// esds: ES_Descriptor -> DecoderConfigDescriptor (objectTypeIndication) -> DecoderSpecificInfo.
bool ParseEsds(Reader r, std::uint8_t* objectTypeIndication, std::vector<std::uint8_t>* asc) {
    r.Skip(4);  // version, flags
    if (r.U8() != 0x03) return false;
    Reader es = r.Sub(DescriptorLength(r));
    es.Skip(2);  // ES_ID
    const std::uint8_t flags = es.U8();
    if (flags & 0x80u) es.Skip(2);         // dependsOn_ES_ID
    if (flags & 0x40u) es.Skip(es.U8());   // URL
    if (flags & 0x20u) es.Skip(2);         // OCR_ES_Id
    while (es.Has(2)) {
        const std::uint8_t tag = es.U8();
        Reader d = es.Sub(DescriptorLength(es));
        if (tag != 0x04) continue;
        *objectTypeIndication = d.U8();
        d.Skip(12);  // streamType.. avgBitrate
        while (d.Has(2)) {
            const std::uint8_t inner = d.U8();
            Reader info = d.Sub(DescriptorLength(d));
            if (inner == 0x05 && info.ok) {
                asc->assign(info.data, info.data + info.size);
                return true;
            }
        }
        return d.ok;
    }
    return false;
}

bool ParseSampleEntry(Box entry, TrackBuild& build, std::string* error) {
    Track& t = build.track;
    Reader r = entry.body;
    switch (entry.type) {
    case Tag("avc1"):
    case Tag("avc3"):
    case Tag("hvc1"):
    case Tag("hev1"): {
        const bool avc = entry.type == Tag("avc1") || entry.type == Tag("avc3");
        r.Skip(24);
        t.width = r.U16();
        t.height = r.U16();
        r.Skip(50);
        if (!r.ok) return false;
        Box child;
        while (NextBox(r, child)) {
            if (child.type == (avc ? Tag("avcC") : Tag("hvcC"))) {
                t.extradata.assign(child.body.data, child.body.data + child.body.size);
            } else if (child.type == Tag("pasp")) {
                const std::uint32_t h = child.body.U32(), v = child.body.U32();
                if (h != 0 && v != 0) { t.parNum = h; t.parDen = v; }
            } else if (child.type == Tag("colr")) {
                if (child.body.U32() == Tag("nclx")) {
                    child.body.Skip(6);
                    t.fullRange = (child.body.U8() & 0x80u) != 0;
                }
            }
        }
        if (t.extradata.empty()) {
            *error = avc ? "an H.264 sample entry without avcC" : "an HEVC sample entry without hvcC";
            return false;
        }
        t.codec = avc ? Codec::H264 : Codec::Hevc;
        return true;
    }
    case Tag("mp4a"): {
        r.Skip(8);
        const std::uint16_t version = r.U16();
        r.Skip(6);
        const std::uint16_t channelCount = r.U16();
        r.Skip(6);
        const std::uint32_t rate = r.U32() >> 16;
        if (version == 1) r.Skip(16);
        std::uint32_t v2Channels = 0, v2Rate = 0;
        if (version == 2) {  // QuickTime SoundDescriptionV2: sizeOfStructOnly, audioSampleRate (f64), channels, ...
            r.Skip(4);
            const std::uint64_t bits = r.U64();
            double d = 0;
            std::memcpy(&d, &bits, sizeof(d));
            v2Rate = d > 0 && d < 1e7 ? static_cast<std::uint32_t>(d) : 0;
            v2Channels = r.U32();
            r.Skip(20);
        }
        if (!r.ok) return false;
        t.channels = version == 2 ? v2Channels : channelCount;
        t.sampleRate = version == 2 ? v2Rate : rate;
        std::optional<Reader> esds = Child(r, Tag("esds"));
        if (!esds) {  // QuickTime: mp4a -> wave -> esds
            if (const auto wave = Child(r, Tag("wave"))) esds = Child(*wave, Tag("esds"));
        }
        std::uint8_t oti = 0;
        if (!esds || !ParseEsds(*esds, &oti, &t.extradata)) {
            t.codec = Codec::Other;  // mp4a without a decoder configuration (or MP3 in MP4): not played
            return true;
        }
        if (oti != 0x40 && oti != 0x66 && oti != 0x67 && oti != 0x68) {  // MPEG-4 AAC, MPEG-2 AAC main/LC/SSR
            t.codec = Codec::Other;
            return true;
        }
        if (!ParseAudioSpecificConfig(t.extradata, t)) {
            *error = "an AAC sample entry with an unreadable AudioSpecificConfig";
            return false;
        }
        t.codec = Codec::Aac;
        return true;
    }
    case Tag("encv"):
    case Tag("enca"):
        *error = "encrypted sample entries are not supported";
        return false;
    default:
        t.codec = Codec::Other;
        return true;
    }
}

bool ParseEditList(Reader elst, std::uint32_t movieTimescale, TrackBuild& build, std::string* error) {
    const std::uint8_t version = elst.U8();
    elst.Skip(3);
    const std::uint32_t count = elst.U32();
    std::int64_t emptyMovieTime = 0;
    bool haveSegment = false;
    for (std::uint32_t i = 0; i < count && elst.ok; ++i) {
        const std::uint64_t segmentDuration = version == 1 ? elst.U64() : elst.U32();
        const std::int64_t mediaTime = version == 1 ? static_cast<std::int64_t>(elst.U64()) : static_cast<std::int32_t>(elst.U32());
        const std::int16_t rateInt = static_cast<std::int16_t>(elst.U16());
        elst.Skip(2);
        if (mediaTime == -1) {
            if (haveSegment) {  // an empty edit after the media segment: a pause in the middle of the track
                *error = "edit lists with an empty edit after the media segment are not supported";
                return false;
            }
            emptyMovieTime += static_cast<std::int64_t>(segmentDuration);
            continue;
        }
        if (haveSegment) {
            *error = "edit lists with more than one media segment are not supported";
            return false;
        }
        if (rateInt != 1) {
            *error = "edit lists with a media rate other than 1 are not supported";
            return false;
        }
        haveSegment = true;
        build.edit.mediaTime = mediaTime;
        build.edit.durationMs = movieTimescale ? segmentDuration * 1000 / movieTimescale : 0;
    }
    if (!elst.ok) {
        *error = "a truncated edit list";
        return false;
    }
    if (movieTimescale != 0 && build.track.timescale != 0) {
        build.edit.delay = emptyMovieTime * static_cast<std::int64_t>(build.track.timescale) / static_cast<std::int64_t>(movieTimescale);
    }
    build.edit.present = haveSegment || emptyMovieTime != 0;
    return true;
}

// Expands the sample table of a non-fragmented track into samples (raw decode / composition times).
bool BuildSampleTable(Reader stbl, TrackBuild& build, std::string* error) {
    std::vector<std::uint32_t> sizes;
    std::vector<std::uint64_t> chunkOffsets;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> timeToSample, compositionOffsets;
    struct ChunkRun { std::uint32_t firstChunk, samplesPerChunk, description; };
    std::vector<ChunkRun> sampleToChunk;
    std::vector<std::uint32_t> syncSamples;
    bool haveSync = false;
    bool compositionSigned = false;
    std::uint32_t constantSize = 0, constantCount = 0;
    Box box;
    Reader r = stbl;
    while (NextBox(r, box)) {
        Reader b = box.body;
        switch (box.type) {
        case Tag("stsd"): {
            b.Skip(4);
            const std::uint32_t entries = b.U32();
            build.sampleEntries = entries;
            Box entry;
            if (entries == 0 || !NextBox(b, entry)) {
                *error = "a track without a sample description";
                return false;
            }
            if (!ParseSampleEntry(entry, build, error)) {
                if (error->empty()) *error = "a malformed sample description";
                return false;
            }
            break;
        }
        case Tag("stts"): {
            b.Skip(4);
            const std::uint32_t n = b.U32();
            for (std::uint32_t i = 0; i < n && b.ok; ++i) {
                const std::uint32_t count = b.U32();
                timeToSample.push_back({count, b.U32()});
            }
            break;
        }
        case Tag("ctts"): {
            compositionSigned = b.U8() == 1;
            b.Skip(3);
            const std::uint32_t n = b.U32();
            for (std::uint32_t i = 0; i < n && b.ok; ++i) {
                const std::uint32_t count = b.U32();
                compositionOffsets.push_back({count, b.U32()});
            }
            break;
        }
        case Tag("stsc"): {
            b.Skip(4);
            const std::uint32_t n = b.U32();
            for (std::uint32_t i = 0; i < n && b.ok; ++i) {
                ChunkRun run{};
                run.firstChunk = b.U32();
                run.samplesPerChunk = b.U32();
                run.description = b.U32();
                sampleToChunk.push_back(run);
            }
            break;
        }
        case Tag("stsz"): {
            b.Skip(4);
            const std::uint32_t constant = b.U32();
            const std::uint32_t n = b.U32();
            if (constant != 0) {
                constantSize = constant;  // expanded below, once the sample entry says whether it is played
                constantCount = n;
            } else {
                if (!b.Has(std::size_t{n} * 4)) { *error = "a truncated sample size table"; return false; }
                sizes.reserve(n);
                for (std::uint32_t i = 0; i < n; ++i) sizes.push_back(b.U32());
            }
            break;
        }
        case Tag("stz2"): {
            b.Skip(7);
            const std::uint8_t fieldBits = b.U8();
            const std::uint32_t n = b.U32();
            if (fieldBits != 4 && fieldBits != 8 && fieldBits != 16) { *error = "a compact sample size table with an invalid field size"; return false; }
            if (!b.Has(static_cast<std::size_t>((std::uint64_t{n} * fieldBits + 7) / 8))) { *error = "a truncated sample size table"; return false; }
            sizes.reserve(n);
            for (std::uint32_t i = 0; i < n && b.ok; ++i) {
                if (fieldBits == 16) sizes.push_back(b.U16());
                else if (fieldBits == 8) sizes.push_back(b.U8());
                else {
                    const std::uint8_t pair = b.U8();
                    sizes.push_back(pair >> 4);
                    if (++i < n) sizes.push_back(pair & 0x0Fu);
                }
            }
            break;
        }
        case Tag("stco"):
        case Tag("co64"): {
            b.Skip(4);
            const std::uint32_t n = b.U32();
            const bool wide = box.type == Tag("co64");
            if (!b.Has(std::size_t{n} * (wide ? 8 : 4))) { *error = "a truncated chunk offset table"; return false; }
            chunkOffsets.reserve(n);
            for (std::uint32_t i = 0; i < n; ++i) chunkOffsets.push_back(wide ? b.U64() : b.U32());
            break;
        }
        case Tag("stss"): {
            haveSync = true;
            b.Skip(4);
            const std::uint32_t n = b.U32();
            for (std::uint32_t i = 0; i < n && b.ok; ++i) syncSamples.push_back(b.U32());
            break;
        }
        default: break;
        }
        if (!b.ok) {
            *error = "a truncated sample table box";
            return false;
        }
    }
    if (!r.ok) {
        *error = "a malformed sample table";
        return false;
    }
    if (build.track.codec == Codec::Other) return true;
    if (constantSize != 0) {
        if (constantCount > MaxTrackSamples || std::uint64_t{constantCount} > build.fileSize / constantSize) {
            *error = "a sample size table larger than the file";
            return false;
        }
        sizes.assign(constantCount, constantSize);
    }
    if (sizes.size() > MaxTrackSamples) {
        *error = "a track with too many samples";
        return false;
    }
    const std::size_t count = sizes.size();
    if (count == 0) return true;  // an empty track (fragmented files carry their samples in moof boxes)
    auto& samples = build.track.samples;
    samples.resize(count);
    // Offsets: chunks of stsc runs.
    std::size_t index = 0;
    for (std::size_t run = 0; run < sampleToChunk.size() && index < count; ++run) {
        const auto& c = sampleToChunk[run];
        if (c.description != 1) {
            *error = "a sample description change inside a track is not supported";
            return false;
        }
        const std::uint32_t lastChunk = run + 1 < sampleToChunk.size() ? sampleToChunk[run + 1].firstChunk : static_cast<std::uint32_t>(chunkOffsets.size() + 1);
        if (c.firstChunk == 0 || lastChunk < c.firstChunk) { *error = "a malformed sample-to-chunk table"; return false; }
        for (std::uint32_t chunk = c.firstChunk; chunk < lastChunk && index < count; ++chunk) {
            if (chunk > chunkOffsets.size()) { *error = "a sample-to-chunk table past the chunk offsets"; return false; }
            std::uint64_t offset = chunkOffsets[chunk - 1];
            for (std::uint32_t s = 0; s < c.samplesPerChunk && index < count; ++s, ++index) {
                samples[index].offset = offset;
                samples[index].size = sizes[index];
                offset += sizes[index];
            }
        }
    }
    if (index != count) {
        *error = "the chunk tables cover fewer samples than the sample size table";
        return false;
    }
    // Decode times.
    index = 0;
    std::int64_t dts = 0;
    for (const auto& [n, delta] : timeToSample) {
        for (std::uint32_t i = 0; i < n && index < count; ++i, ++index) {
            samples[index].dts = dts;
            samples[index].duration = delta;
            dts += delta;
        }
    }
    for (; index < count; ++index) {  // stts shorter than the sample count: repeat the last delta
        samples[index].dts = dts;
        samples[index].duration = timeToSample.empty() ? 0 : timeToSample.back().second;
        dts += samples[index].duration;
    }
    build.nextFragmentDts = dts;
    // Composition offsets.
    index = 0;
    for (const auto& [n, offset] : compositionOffsets) {
        const std::int64_t value = compositionSigned ? static_cast<std::int32_t>(offset) : static_cast<std::int64_t>(offset);
        for (std::uint32_t i = 0; i < n && index < count; ++i, ++index) samples[index].pts = samples[index].dts + value;
    }
    for (; index < count; ++index) samples[index].pts = samples[index].dts;
    if (haveSync) {
        for (auto& s : samples) s.sync = false;
        for (const std::uint32_t n : syncSamples) {
            if (n >= 1 && n <= count) samples[n - 1].sync = true;
        }
    }
    return true;
}

bool ParseTrack(Reader trak, std::uint32_t movieTimescale, TrackBuild& build, std::string* error) {
    Track& t = build.track;
    const auto tkhd = Child(trak, Tag("tkhd"));
    const auto mdia = Child(trak, Tag("mdia"));
    if (!tkhd || !mdia) {
        *error = "a track without tkhd or mdia";
        return false;
    }
    Reader h = *tkhd;
    const std::uint8_t tkhdVersion = h.U8();
    h.Skip(3 + (tkhdVersion == 1 ? 16 : 8));
    t.id = h.U32();
    const auto mdhd = Child(*mdia, Tag("mdhd"));
    const auto hdlr = Child(*mdia, Tag("hdlr"));
    const auto minf = Child(*mdia, Tag("minf"));
    if (!mdhd || !hdlr || !minf) {
        *error = "a track without mdhd, hdlr or minf";
        return false;
    }
    Reader m = *mdhd;
    const std::uint8_t mdhdVersion = m.U8();
    m.Skip(3 + (mdhdVersion == 1 ? 16 : 8));
    t.timescale = m.U32();
    build.mdhdDuration = mdhdVersion == 1 ? m.U64() : m.U32();
    if (build.mdhdDuration == (mdhdVersion == 1 ? ~0ull : 0xFFFFFFFFull)) build.mdhdDuration = 0;
    const std::uint16_t language = m.U16();
    if (!m.ok || t.timescale == 0) {
        *error = "a malformed mdhd";
        return false;
    }
    if (language == 0 || language == 0x7FFF) {
        std::memcpy(t.language, "und", 4);
    } else if (language < 0x400) {  // a Macintosh language code (QuickTime): not an ISO code
        std::memcpy(t.language, "und", 4);
    } else {
        t.language[0] = static_cast<char>(((language >> 10) & 0x1F) + 0x60);
        t.language[1] = static_cast<char>(((language >> 5) & 0x1F) + 0x60);
        t.language[2] = static_cast<char>((language & 0x1F) + 0x60);
        t.language[3] = 0;
    }
    Reader hd = *hdlr;
    hd.Skip(8);
    const std::uint32_t handler = hd.U32();
    t.kind = handler == Tag("vide") ? TrackKind::Video : handler == Tag("soun") ? TrackKind::Audio : TrackKind::Other;
    if (t.kind == TrackKind::Other) return true;
    if (const auto edts = Child(trak, Tag("edts"))) {
        if (const auto elst = Child(*edts, Tag("elst"))) {
            if (!ParseEditList(*elst, movieTimescale, build, error)) return false;
        }
    }
    const auto stbl = Child(*minf, Tag("stbl"));
    if (!stbl) {
        *error = "a track without a sample table";
        return false;
    }
    if (!BuildSampleTable(*stbl, build, error)) return false;
    if (t.kind == TrackKind::Video && (t.codec == Codec::Aac)) t.codec = Codec::Other;
    if (t.kind == TrackKind::Audio && (t.codec == Codec::H264 || t.codec == Codec::Hevc)) t.codec = Codec::Other;
    return true;
}

// trun/tfhd sample flags: sample_is_non_sync_sample.
constexpr std::uint32_t NonSyncSample = 0x00010000u;

bool ParseFragment(Reader moof, std::uint64_t moofOffset, std::map<std::uint32_t, TrackBuild*>& byId, std::string* error) {
    Box traf;
    Reader r = moof;
    std::uint64_t previousEnd = moofOffset;
    bool first = true;
    while (NextBox(r, traf)) {
        if (traf.type != Tag("traf")) continue;
        const auto tfhd = Child(traf.body, Tag("tfhd"));
        if (!tfhd) {
            *error = "a track fragment without tfhd";
            return false;
        }
        Reader h = *tfhd;
        h.Skip(1);
        const std::uint32_t flags = h.U24();
        const std::uint32_t id = h.U32();
        const auto found = byId.find(id);
        if (found == byId.end()) {
            first = false;
            continue;  // a track that is not listed in moov (or not played)
        }
        TrackBuild& build = *found->second;
        std::uint64_t base = (flags & 0x20000u) || first ? moofOffset : previousEnd;
        if (flags & 0x1u) base = h.U64();
        std::uint32_t description = build.defaultDescription;
        if (flags & 0x2u) description = h.U32();
        const std::uint32_t defaultDuration = (flags & 0x8u) ? h.U32() : build.defaultDuration;
        const std::uint32_t defaultSize = (flags & 0x10u) ? h.U32() : build.defaultSize;
        const std::uint32_t defaultFlags = (flags & 0x20u) ? h.U32() : build.defaultFlags;
        if (!h.ok) {
            *error = "a truncated tfhd";
            return false;
        }
        if (description != 1) {
            *error = "a sample description change inside a track is not supported";
            return false;
        }
        if (const auto tfdt = Child(traf.body, Tag("tfdt"))) {
            Reader d = *tfdt;
            const std::uint8_t version = d.U8();
            d.Skip(3);
            build.nextFragmentDts = static_cast<std::int64_t>(version == 1 ? d.U64() : d.U32());
        }
        first = false;
        Box run;
        Reader inner = traf.body;
        std::uint64_t dataEnd = base;
        bool firstRun = true;
        while (NextBox(inner, run)) {
            if (run.type != Tag("trun")) continue;
            Reader t = run.body;
            const std::uint8_t version = t.U8();
            const std::uint32_t runFlags = t.U24();
            const std::uint32_t count = t.U32();
            std::uint64_t offset = firstRun ? base : dataEnd;
            if (runFlags & 0x1u) offset = base + static_cast<std::int64_t>(static_cast<std::int32_t>(t.U32()));
            std::optional<std::uint32_t> firstFlags;
            if (runFlags & 0x4u) firstFlags = t.U32();
            firstRun = false;
            if (build.track.codec == Codec::Other) continue;  // never played: its samples are not listed
            if (count > MaxTrackSamples - std::min<std::uint64_t>(MaxTrackSamples, build.track.samples.size())) {
                *error = "a track fragment run with too many samples";
                return false;
            }
            for (std::uint32_t i = 0; i < count && t.ok; ++i) {
                Sample s;
                s.duration = (runFlags & 0x100u) ? t.U32() : defaultDuration;
                s.size = (runFlags & 0x200u) ? t.U32() : defaultSize;
                std::uint32_t sampleFlags = (runFlags & 0x400u) ? t.U32() : (i == 0 && firstFlags ? *firstFlags : defaultFlags);
                std::int64_t composition = 0;
                if (runFlags & 0x800u) composition = version == 0 ? static_cast<std::int64_t>(t.U32()) : static_cast<std::int32_t>(t.U32());
                if (s.size == 0 || offset > build.fileSize || s.size > build.fileSize - offset) {
                    *error = "a sample outside the file";
                    return false;
                }
                s.offset = offset;
                s.dts = build.nextFragmentDts;
                s.pts = s.dts + composition;
                s.sync = (sampleFlags & NonSyncSample) == 0;
                offset += s.size;
                build.nextFragmentDts += s.duration;
                build.track.samples.push_back(s);
            }
            if (!t.ok) {
                *error = "a truncated trun";
                return false;
            }
            dataEnd = offset;
        }
        previousEnd = dataEnd;
    }
    return r.ok;
}

}  // namespace

std::int64_t ToMillis(std::int64_t value, std::uint32_t timescale) {
    if (timescale == 0) return 0;
    const std::int64_t scale = timescale;
    const std::int64_t whole = value / scale, rest = value % scale;
    std::int64_t ms = whole * 1000 + rest * 1000 / scale;
    if (rest < 0 && (rest * 1000) % scale != 0) --ms;
    return ms;
}

double Track::FrameMillis() const {
    if (samples.empty() || timescale == 0) return 0;
    std::uint64_t total = 0;
    for (const auto& s : samples) total += s.duration;
    return static_cast<double>(total) * 1000.0 / timescale / static_cast<double>(samples.size());
}

bool Demuxer::Open(ByteSource& source, std::string* error) {
    tracks.clear();
    error->clear();
    const std::uint64_t fileSize = source.Size();
    std::vector<std::uint8_t> moov;
    std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> fragments;
    bool sawFtypOrMoov = false;
    std::uint64_t at = 0;
    while (at + 8 <= fileSize) {
        std::uint8_t header[16];
        if (!source.Read(at, header, 8)) {
            *error = "cannot read a box header";
            return false;
        }
        std::uint64_t size = (std::uint64_t(header[0]) << 24) | (std::uint64_t(header[1]) << 16) | (std::uint64_t(header[2]) << 8) | header[3];
        const std::uint32_t type = (std::uint32_t(header[4]) << 24) | (std::uint32_t(header[5]) << 16) | (std::uint32_t(header[6]) << 8) | header[7];
        std::uint64_t headerBytes = 8;
        if (size == 1) {
            if (at + 16 > fileSize || !source.Read(at + 8, header + 8, 8)) {
                *error = "cannot read a 64-bit box size";
                return false;
            }
            size = 0;
            for (int i = 8; i < 16; ++i) size = (size << 8) | header[i];
            headerBytes = 16;
        } else if (size == 0) {
            size = fileSize - at;
        }
        if (size < headerBytes || size > fileSize - at) {
            if (!sawFtypOrMoov) {
                *error = "not an ISO base media file";
                return false;
            }
            break;  // trailing garbage or a truncated last box (mdat being written): stop the scan
        }
        if (at == 0 && type != Tag("ftyp") && type != Tag("moov") && type != Tag("free") && type != Tag("skip") && type != Tag("wide") && type != Tag("mdat") && type != Tag("styp")) {
            *error = "not an ISO base media file";
            return false;
        }
        if (type == Tag("ftyp") || type == Tag("moov")) sawFtypOrMoov = true;
        if (type == Tag("moov") || type == Tag("moof")) {
            const std::uint64_t body = size - headerBytes;
            if (body > MaxIndexBytes) {
                *error = "an index box larger than 256 MiB";
                return false;
            }
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(body));
            if (body != 0 && !source.Read(at + headerBytes, bytes.data(), static_cast<std::uint32_t>(body))) {
                *error = "cannot read the movie index";
                return false;
            }
            if (type == Tag("moov")) {
                if (!moov.empty()) {
                    *error = "more than one moov box";
                    return false;
                }
                moov = std::move(bytes);
                if (moov.empty()) moov.push_back(0);  // mark seen (an empty moov fails below)
            } else {
                fragments.emplace_back(at, std::move(bytes));
            }
        }
        at += size;
    }
    if (moov.empty()) {
        *error = sawFtypOrMoov ? "no moov box" : "not an ISO base media file";
        return false;
    }
    Reader root{moov.data(), moov.size()};
    std::uint32_t movieTimescale = 0;
    if (const auto mvhd = Child(root, Tag("mvhd"))) {
        Reader m = *mvhd;
        const std::uint8_t version = m.U8();
        m.Skip(3 + (version == 1 ? 16 : 8));
        movieTimescale = m.U32();
    }
    std::vector<TrackBuild> builds;
    Box box;
    while (NextBox(root, box)) {
        if (box.type != Tag("trak")) continue;
        TrackBuild build;
        build.fileSize = fileSize;
        if (!ParseTrack(box.body, movieTimescale, build, error)) return false;
        if (build.track.kind != TrackKind::Other) builds.push_back(std::move(build));
    }
    if (!root.ok) {
        *error = "a malformed moov box";
        return false;
    }
    if (const auto mvex = Child(Reader{moov.data(), moov.size()}, Tag("mvex"))) {
        Box trex;
        Reader r = *mvex;
        while (NextBox(r, trex)) {
            if (trex.type != Tag("trex")) continue;
            Reader t = trex.body;
            t.Skip(4);
            const std::uint32_t id = t.U32();
            for (auto& b : builds) {
                if (b.track.id != id) continue;
                b.defaultDescription = t.U32();
                b.defaultDuration = t.U32();
                b.defaultSize = t.U32();
                b.defaultFlags = t.U32();
            }
        }
    }
    if (!fragments.empty()) {
        std::map<std::uint32_t, TrackBuild*> byId;
        for (auto& b : builds) byId[b.track.id] = &b;
        for (auto& [offset, bytes] : fragments) {
            if (!ParseFragment(Reader{bytes.data(), bytes.size()}, offset, byId, error)) {
                if (error->empty()) *error = "a malformed movie fragment";
                return false;
            }
        }
    }
    for (auto& b : builds) {
        Track& t = b.track;
        for (auto& s : t.samples) {
            if (s.size == 0 || s.offset > fileSize || s.size > fileSize - s.offset) {
                *error = "a sample outside the file";
                return false;
            }
            s.dts += b.edit.delay - b.edit.mediaTime;
            s.pts += b.edit.delay - b.edit.mediaTime;
        }
        std::int64_t lastEnd = 0;
        for (const auto& s : t.samples) lastEnd = std::max<std::int64_t>(lastEnd, s.pts + s.duration);
        const auto samplesMs = static_cast<std::uint64_t>(std::max<std::int64_t>(0, ToMillis(lastEnd, t.timescale)));
        if (b.edit.durationMs != 0) {
            t.durationMs = b.edit.durationMs + static_cast<std::uint64_t>(std::max<std::int64_t>(0, ToMillis(b.edit.delay, t.timescale)));
        } else if (b.mdhdDuration != 0) {
            t.durationMs = static_cast<std::uint64_t>(ToMillis(static_cast<std::int64_t>(b.mdhdDuration), t.timescale));
        } else {
            t.durationMs = samplesMs;
        }
        tracks.push_back(std::move(t));
    }
    return true;
}

}  // namespace AvPlayer::mp4
