// Linux (unit-test host) implementation of platform/media.hpp: FFmpeg's libavcodec + libswscale, loaded with
// dlopen (libavcodec.so.61, libavutil.so.59, libswscale.so.8 - FFmpeg 7.x) and compiled against the FFmpeg 7.1
// headers in third_party/ffmpeg. Never used on the Mac (media_macos.cpp: AudioToolbox / VideoToolbox).
// Missing libraries make every Create* return Err::Unsupported.
#include <dlfcn.h>

#include <algorithm>
#include <cstring>
#include <type_traits>

#include "platform/media.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>
}

namespace rt::platform::media {

namespace {

struct Ffmpeg {
#define FF_FN(name) decltype(&::name) name = nullptr
    FF_FN(avcodec_find_decoder);
    FF_FN(avcodec_alloc_context3);
    FF_FN(avcodec_open2);
    FF_FN(avcodec_free_context);
    FF_FN(avcodec_send_packet);
    FF_FN(avcodec_receive_frame);
    FF_FN(avcodec_flush_buffers);
    FF_FN(av_packet_alloc);
    FF_FN(av_packet_free);
    FF_FN(av_frame_alloc);
    FF_FN(av_frame_free);
    FF_FN(av_frame_unref);
    FF_FN(av_mallocz);
    FF_FN(av_log_set_level);
    FF_FN(av_channel_layout_default);
    FF_FN(sws_getCachedContext);
    FF_FN(sws_scale);
    FF_FN(sws_freeContext);
#undef FF_FN
    bool ok = false;
};

const Ffmpeg& Lib() {
    static const Ffmpeg ff = [] {
        Ffmpeg f;
        void* avutil = dlopen("libavutil.so.59", RTLD_NOW | RTLD_LOCAL);
        void* avcodec = dlopen("libavcodec.so.61", RTLD_NOW | RTLD_LOCAL);
        void* swscale = dlopen("libswscale.so.8", RTLD_NOW | RTLD_LOCAL);
        if (avutil == nullptr || avcodec == nullptr || swscale == nullptr) return f;
        bool all = true;
        auto bind = [&all](void* lib, auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            all = all && fn != nullptr;
        };
        bind(avcodec, f.avcodec_find_decoder, "avcodec_find_decoder");
        bind(avcodec, f.avcodec_alloc_context3, "avcodec_alloc_context3");
        bind(avcodec, f.avcodec_open2, "avcodec_open2");
        bind(avcodec, f.avcodec_free_context, "avcodec_free_context");
        bind(avcodec, f.avcodec_send_packet, "avcodec_send_packet");
        bind(avcodec, f.avcodec_receive_frame, "avcodec_receive_frame");
        bind(avcodec, f.avcodec_flush_buffers, "avcodec_flush_buffers");
        bind(avcodec, f.av_packet_alloc, "av_packet_alloc");
        bind(avcodec, f.av_packet_free, "av_packet_free");
        bind(avutil, f.av_frame_alloc, "av_frame_alloc");
        bind(avutil, f.av_frame_free, "av_frame_free");
        bind(avutil, f.av_frame_unref, "av_frame_unref");
        bind(avutil, f.av_mallocz, "av_mallocz");
        bind(avutil, f.av_log_set_level, "av_log_set_level");
        bind(avutil, f.av_channel_layout_default, "av_channel_layout_default");
        bind(swscale, f.sws_getCachedContext, "sws_getCachedContext");
        bind(swscale, f.sws_scale, "sws_scale");
        bind(swscale, f.sws_freeContext, "sws_freeContext");
        f.ok = all;
        if (all) f.av_log_set_level(AV_LOG_QUIET);
        return f;
    }();
    return ff;
}

// Owns an AVCodecContext + reusable packet/frame.
class Codec {
public:
    ~Codec() {
        const Ffmpeg& ff = Lib();
        if (packet != nullptr) ff.av_packet_free(&packet);
        if (frame != nullptr) ff.av_frame_free(&frame);
        if (context != nullptr) ff.avcodec_free_context(&context);
    }

    Status Open(AVCodecID id, const std::vector<std::uint8_t>& extradata, int sampleRate, int channels, bool video) {
        const Ffmpeg& ff = Lib();
        const AVCodec* codec = ff.avcodec_find_decoder(id);
        if (codec == nullptr) return Status::Fail(Err::Unsupported);
        context = ff.avcodec_alloc_context3(codec);
        packet = ff.av_packet_alloc();
        frame = ff.av_frame_alloc();
        if (context == nullptr || packet == nullptr || frame == nullptr) return Status::Fail(Err::NoMemory);
        if (!extradata.empty()) {
            context->extradata = static_cast<std::uint8_t*>(ff.av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (context->extradata == nullptr) return Status::Fail(Err::NoMemory);
            std::memcpy(context->extradata, extradata.data(), extradata.size());
            context->extradata_size = static_cast<int>(extradata.size());
        }
        if (!video) {
            if (sampleRate > 0) context->sample_rate = sampleRate;
            if (channels > 0) ff.av_channel_layout_default(&context->ch_layout, channels);
        } else {
            context->thread_count = 1;  // deterministic, frame order = presentation order without frame threads
        }
        if (ff.avcodec_open2(context, codec, nullptr) < 0) return Status::Fail(Err::Invalid);
        return Status::Ok();
    }

    // Sends one packet (nullptr = drain) and hands every frame that comes out to `take`.
    template <class Take>
    Status Run(const std::uint8_t* data, std::size_t size, std::int64_t pts, Take&& take) {
        const Ffmpeg& ff = Lib();
        padded.assign(data, data + size);
        padded.resize(size + AV_INPUT_BUFFER_PADDING_SIZE, 0);
        packet->data = data != nullptr ? padded.data() : nullptr;
        packet->size = static_cast<int>(size);
        packet->pts = pts;
        packet->dts = AV_NOPTS_VALUE;
        int sent = ff.avcodec_send_packet(context, data != nullptr ? packet : nullptr);
        Status status = sent < 0 && sent != AVERROR_EOF ? Status::Fail(Err::Invalid) : Status::Ok();
        for (;;) {
            const int received = ff.avcodec_receive_frame(context, frame);
            if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) break;
            if (received < 0) {
                status = Status::Fail(Err::Invalid);
                break;
            }
            take(*frame);
            ff.av_frame_unref(frame);
        }
        return status;
    }

    void Flush() { Lib().avcodec_flush_buffers(context); }
    AVCodecContext* Context() const { return context; }

private:
    AVCodecContext* context = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    std::vector<std::uint8_t> padded;
};

float Sample(const AVFrame& frame, int channel, int index) {
    const int channels = frame.ch_layout.nb_channels;
    switch (static_cast<AVSampleFormat>(frame.format)) {
    case AV_SAMPLE_FMT_FLTP: return reinterpret_cast<const float*>(frame.extended_data[channel])[index];
    case AV_SAMPLE_FMT_FLT: return reinterpret_cast<const float*>(frame.data[0])[index * channels + channel];
    case AV_SAMPLE_FMT_S16P: return reinterpret_cast<const std::int16_t*>(frame.extended_data[channel])[index] / 32768.0f;
    case AV_SAMPLE_FMT_S16: return reinterpret_cast<const std::int16_t*>(frame.data[0])[index * channels + channel] / 32768.0f;
    case AV_SAMPLE_FMT_S32P: return static_cast<float>(reinterpret_cast<const std::int32_t*>(frame.extended_data[channel])[index] / 2147483648.0);
    case AV_SAMPLE_FMT_S32: return static_cast<float>(reinterpret_cast<const std::int32_t*>(frame.data[0])[index * channels + channel] / 2147483648.0);
    default: return 0.0f;
    }
}

class FfmpegAudio final : public AudioDecoder {
public:
    explicit FfmpegAudio(AudioCodec c) : codecKind(c) {}

    Status Open(const AudioDecoderConfig& config) {
        const AVCodecID id = codecKind == AudioCodec::Mp3 ? AV_CODEC_ID_MP3 : codecKind == AudioCodec::Aac ? AV_CODEC_ID_AAC : AV_CODEC_ID_OPUS;
        if (codecKind == AudioCodec::Opus && config.config.empty() && config.channels > 2) return Status::Fail(Err::Invalid);
        return codec.Open(id, config.config, static_cast<int>(config.sample_rate), static_cast<int>(config.channels), false);
    }

    Status Decode(const std::uint8_t* data, std::size_t size, std::vector<AudioFrame>& out) override {
        if (data == nullptr || size == 0) return Status::Fail(Err::Invalid);
        const auto status = codec.Run(data, size, AV_NOPTS_VALUE, [&](const AVFrame& frame) {
            const auto fmt = static_cast<AVSampleFormat>(frame.format);
            if (fmt != AV_SAMPLE_FMT_FLTP && fmt != AV_SAMPLE_FMT_FLT && fmt != AV_SAMPLE_FMT_S16P && fmt != AV_SAMPLE_FMT_S16 &&
                fmt != AV_SAMPLE_FMT_S32P && fmt != AV_SAMPLE_FMT_S32)
                return;
            AudioFrame decoded;
            decoded.sample_rate = static_cast<std::uint32_t>(frame.sample_rate);
            decoded.channels = static_cast<std::uint32_t>(frame.ch_layout.nb_channels);
            decoded.frames = static_cast<std::uint32_t>(frame.nb_samples);
            if (codecKind == AudioCodec::Aac) {
                const int profile = codec.Context()->profile;
                decoded.aac_object_type = profile == AV_PROFILE_AAC_HE ? 5 : profile == AV_PROFILE_AAC_HE_V2 ? 29 : profile + 1;
            }
            decoded.pcm.resize(std::size_t{decoded.frames} * decoded.channels);
            for (std::uint32_t i = 0; i < decoded.frames; ++i)
                for (std::uint32_t c = 0; c < decoded.channels; ++c)
                    decoded.pcm[std::size_t{i} * decoded.channels + c] = Sample(frame, static_cast<int>(c), static_cast<int>(i));
            out.push_back(std::move(decoded));
        });
        return status;
    }

    void Reset() override { codec.Flush(); }

private:
    AudioCodec codecKind;
    Codec codec;
};

class FfmpegVideo final : public VideoDecoder {
public:
    ~FfmpegVideo() override {
        if (scaler != nullptr) Lib().sws_freeContext(scaler);
    }

    Status Open(const VideoDecoderConfig& config) {
        return codec.Open(config.codec == VideoCodec::H264 ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC, config.extradata, 0, 0, true);
    }

    Status Decode(const std::uint8_t* data, std::size_t size, std::int64_t pts, std::vector<VideoFrame>& out) override {
        if (data == nullptr || size == 0) return Status::Fail(Err::Invalid);
        // FFmpeg carries the pts through the packet and outputs pictures in presentation order.
        return Push(data, size, pts, out);
    }

    Status Drain(std::vector<VideoFrame>& out) override {
        const Status status = Push(nullptr, 0, AV_NOPTS_VALUE, out);
        codec.Flush();
        return status;
    }

    void Flush() override { codec.Flush(); }

private:
    Status Push(const std::uint8_t* data, std::size_t size, std::int64_t pts, std::vector<VideoFrame>& out) {
        bool failed = false;
        const Status status = codec.Run(data, size, pts, [&](const AVFrame& frame) {
            if (!Convert(frame, out)) failed = true;
        });
        if (failed) return Status::Fail(Err::Os);
        return status;
    }

    bool Convert(const AVFrame& frame, std::vector<VideoFrame>& out) {
        const Ffmpeg& ff = Lib();
        VideoFrame picture;
        picture.pts = frame.pts != AV_NOPTS_VALUE ? frame.pts : frame.best_effort_timestamp;
        picture.width = static_cast<std::uint32_t>(frame.width);
        picture.height = static_cast<std::uint32_t>(frame.height);
        picture.full_range = frame.color_range == AVCOL_RANGE_JPEG;
        const std::uint32_t pitch = picture.width;
        const std::uint32_t chromaRows = (picture.height + 1) / 2;
        const std::uint32_t chromaPitch = (picture.width + 1) & ~1u;
        picture.nv12.assign(std::size_t{pitch} * picture.height + std::size_t{chromaPitch} * chromaRows, 0);
        scaler = ff.sws_getCachedContext(scaler, frame.width, frame.height, static_cast<AVPixelFormat>(frame.format), frame.width,
                                         frame.height, AV_PIX_FMT_NV12, SWS_POINT, nullptr, nullptr, nullptr);
        if (scaler == nullptr) return false;
        std::uint8_t* planes[4] = {picture.nv12.data(), picture.nv12.data() + std::size_t{pitch} * picture.height, nullptr, nullptr};
        const int strides[4] = {static_cast<int>(pitch), static_cast<int>(chromaPitch), 0, 0};
        if (ff.sws_scale(scaler, frame.data, frame.linesize, 0, frame.height, planes, strides) < 0) return false;
        out.push_back(std::move(picture));
        return true;
    }

    Codec codec;
    SwsContext* scaler = nullptr;
};

}  // namespace

Status CreateAudioDecoder(const AudioDecoderConfig& config, std::unique_ptr<AudioDecoder>* out) {
    if (out == nullptr || config.channels > 8) return Status::Fail(Err::Invalid);
    if (!Lib().ok) return Status::Fail(Err::Unsupported);
    auto decoder = std::make_unique<FfmpegAudio>(config.codec);
    if (const Status status = decoder->Open(config); !status) return status;
    *out = std::move(decoder);
    return Status::Ok();
}

Status CreateVideoDecoder(const VideoDecoderConfig& config, std::unique_ptr<VideoDecoder>* out) {
    if (out == nullptr || config.extradata.empty()) return Status::Fail(Err::Invalid);
    ParameterSets sets;
    const bool parsed = config.codec == VideoCodec::H264 ? ParseAvcC(config.extradata.data(), config.extradata.size(), &sets)
                                                         : ParseHvcC(config.extradata.data(), config.extradata.size(), &sets);
    if (!parsed) return Status::Fail(Err::Invalid);
    if (!Lib().ok) return Status::Fail(Err::Unsupported);
    auto decoder = std::make_unique<FfmpegVideo>();
    if (const Status status = decoder->Open(config); !status) return status;
    *out = std::move(decoder);
    return Status::Ok();
}

}  // namespace rt::platform::media
