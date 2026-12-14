#include "audio_internal.hpp"
#include "http.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/samplefmt.h>
}

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <ranges>
#include <stdexcept>
#include <utility>

namespace sutge::audio {
namespace {

unsigned wav_le(std::span<const unsigned char> bytes) {
    unsigned value = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i) value |= unsigned(bytes[i]) << (8 * i);
    return value;
}

bool extensible_pcm24_in_32(std::span<const unsigned char> prefix, unsigned channels) {
    if (prefix.size() < 12 || std::memcmp(prefix.data(), "RIFF", 4) ||
        std::memcmp(prefix.data() + 8, "WAVE", 4)) return false;
    auto chunks = prefix.subspan(12);
    while (chunks.size() >= 8) {
        const auto size = wav_le(chunks.subspan(4, 4));
        if (std::memcmp(chunks.data(), "fmt ", 4) == 0) {
            if (size < 40 || chunks.size() < 48) return false;
            const auto payload = chunks.subspan(8, 40);
            constexpr std::array<unsigned char, 16> pcm_guid{
                1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71
            };
            return wav_le(payload.first(2)) == 0xfffe &&
                   wav_le(payload.subspan(2, 2)) == channels &&
                   wav_le(payload.subspan(12, 2)) == channels * 4 &&
                   wav_le(payload.subspan(14, 2)) == 32 &&
                   wav_le(payload.subspan(16, 2)) >= 22 &&
                   wav_le(payload.subspan(18, 2)) == 24 &&
                   std::ranges::equal(payload.subspan(24, 16), pcm_guid);
        }
        const auto padded = std::uint64_t(size) + (size & 1);
        if (padded > chunks.size() - 8) return false;
        chunks = chunks.subspan(8 + padded);
    }
    return false;
}

void check(int result, std::string_view action) {
    if (result >= 0) return;
    char detail[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(result, detail, sizeof detail);
    throw std::runtime_error(std::string(action) + ": " + detail);
}

class Input {
public:
    Input(const std::string& uri, std::stop_token token, unsigned retries, unsigned stall_seconds)
        : http_(uri, HttpStream::Mode::finite, 1024 * 1024, retries, stall_seconds), stop_(token) {
        avio_buffer_ = static_cast<unsigned char*>(av_malloc(32 * 1024));
        if (!avio_buffer_) throw std::bad_alloc();
        io_ = avio_alloc_context(avio_buffer_, 32 * 1024, 0, this, &Input::read, nullptr, nullptr);
        if (!io_) {
            av_free(avio_buffer_);
            throw std::bad_alloc();
        }
    }

    ~Input() {
        avformat_close_input(&in_);
        av_freep(&io_->buffer);
        avio_context_free(&io_);
    }

    AVFormatContext* open() {
        in_ = avformat_alloc_context();
        if (!in_) throw std::bad_alloc();
        in_->pb = io_;
        in_->flags |= AVFMT_FLAG_CUSTOM_IO;
        in_->protocol_whitelist = av_strdup("");
        in_->format_whitelist = av_strdup("wav,aiff,flac,mov,iff");
        if (!in_->protocol_whitelist || !in_->format_whitelist) throw std::bad_alloc();
        in_->probesize = 256 * 1024;
        in_->max_analyze_duration = 1000000;
        in_->interrupt_callback = {[](void* context) {
            return static_cast<int>(static_cast<Input*>(context)->stop_.stop_requested());
        }, this};
        const auto opened = avformat_open_input(&in_, nullptr, nullptr, nullptr);
        verify(opened, "Opening audio stream");
        capture_header_ = false;
        return in_;
    }

    void normalize_pcm_parameters(AVCodecParameters& parameters) {
        // Some FFmpeg versions infer a 24-bit float codec from the valid bits
        // and four-byte stride. The original PCM subtype GUID disambiguates it.
        if (parameters.codec_id == AV_CODEC_ID_PCM_F24LE &&
            extensible_pcm24_in_32(prefix_, parameters.ch_layout.nb_channels)) {
            parameters.codec_id = AV_CODEC_ID_PCM_S32LE;
            parameters.bits_per_coded_sample = 32;
            parameters.bits_per_raw_sample = 24;
        }
        std::vector<unsigned char>().swap(prefix_);
    }

    void verify(int result, std::string_view action) const {
        if (result >= 0) return;
        const auto network_error = http_.error();
        if (!network_error.empty()) throw std::runtime_error(network_error);
        check(result, action);
    }

    void finish() {
        while (!stop_.stop_requested()) {
            const auto part = http_.read(32 * 1024, stop_);
            if (part.status == HttpStream::Status::failed) throw std::runtime_error(http_.error());
            if (part.status != HttpStream::Status::running) break;
        }
    }

private:
    static int read(void* context, unsigned char* dst, int size) noexcept {
        auto& self = *static_cast<Input*>(context);
        try {
            const auto part = self.http_.read(static_cast<std::size_t>(size), self.stop_);
            if (!part.bytes.empty()) {
                constexpr std::size_t max_prefix = 256 * 1024;
                if (self.capture_header_ && self.prefix_.size() < max_prefix) {
                    const auto n = std::min(part.bytes.size(), max_prefix - self.prefix_.size());
                    self.prefix_.insert(self.prefix_.end(), part.bytes.begin(), part.bytes.begin() + n);
                }
                std::memcpy(dst, part.bytes.data(), part.bytes.size());
                return static_cast<int>(part.bytes.size());
            }
            switch (part.status) {
            case HttpStream::Status::eof: return AVERROR_EOF;
            case HttpStream::Status::cancelled: return AVERROR_EXIT;
            case HttpStream::Status::running:
            case HttpStream::Status::failed: return AVERROR(EIO);
            }
        } catch (...) {
            return AVERROR(EIO);
        }
        return AVERROR(EIO);
    }

    HttpStream http_;
    std::stop_token stop_;
    std::vector<unsigned char> prefix_;
    bool capture_header_ = true;
    unsigned char* avio_buffer_ = nullptr;
    AVIOContext* io_ = nullptr;
    AVFormatContext* in_ = nullptr;
};

struct FreePacket {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};

struct FreeFrame {
    void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};

struct FreeCodec {
    void operator()(AVCodecContext* codec) const { avcodec_free_context(&codec); }
};

bool dsd_codec(AVCodecID codec) {
    return codec == AV_CODEC_ID_DSD_MSBF || codec == AV_CODEC_ID_DSD_LSBF ||
           codec == AV_CODEC_ID_DSD_MSBF_PLANAR || codec == AV_CODEC_ID_DSD_LSBF_PLANAR;
}

bool pcm_codec(AVCodecID codec) {
    switch (codec) {
    case AV_CODEC_ID_PCM_S16LE: case AV_CODEC_ID_PCM_S16BE:
    case AV_CODEC_ID_PCM_S24LE: case AV_CODEC_ID_PCM_S24BE:
    case AV_CODEC_ID_PCM_S32LE: case AV_CODEC_ID_PCM_S32BE: return true;
    default: return false;
    }
}

std::int64_t duration_us(const AVStream& stream, const AVFormatContext& input) {
    if (stream.duration != AV_NOPTS_VALUE) {
        return av_rescale_q(stream.duration, stream.time_base, AV_TIME_BASE_Q);
    }
    return input.duration == AV_NOPTS_VALUE ? -1 : input.duration;
}

void emit_dsd(const AVPacket& packet, Format format, std::int64_t duration, const Submit& submit) {
    if (packet.size % format.channels) throw std::runtime_error("Partial DSD frame");
    constexpr unsigned max_frames = 4096;
    auto bytes = std::span(packet.data, static_cast<std::size_t>(packet.size));
    while (!bytes.empty()) {
        const auto part = bytes.first(std::min(bytes.size(), std::size_t(max_frames * format.frame_bytes())));
        submit({format, duration, {part.begin(), part.end()}});
        bytes = bytes.subspan(part.size());
    }
}

std::uint32_t sample(const unsigned char* bytes, AVSampleFormat packed) {
    if (packed == AV_SAMPLE_FMT_S16) {
        std::uint16_t value;
        std::memcpy(&value, bytes, sizeof value);
        return static_cast<std::uint32_t>(value) << 16;
    }
    std::uint32_t value;
    std::memcpy(&value, bytes, sizeof value);
    return value;
}

void emit_pcm(const AVFrame& frame, Format format, std::int64_t duration, const Submit& submit) {
    const auto frame_format = static_cast<AVSampleFormat>(frame.format);
    const auto packed = av_get_packed_sample_fmt(frame_format);
    if ((packed != AV_SAMPLE_FMT_S16 && packed != AV_SAMPLE_FMT_S32) ||
        (packed == AV_SAMPLE_FMT_S16 && format.bits > 16) ||
        frame.sample_rate != static_cast<int>(format.rate) ||
        frame.ch_layout.nb_channels != static_cast<int>(format.channels)) {
        throw std::runtime_error("PCM format changed or cannot be represented losslessly");
    }

    constexpr int max_frames = 4096;
    const auto planar = av_sample_fmt_is_planar(frame_format);
    const auto bytes = av_get_bytes_per_sample(packed);
    for (int first = 0; first < frame.nb_samples; first += max_frames) {
        const auto count = std::min(max_frames, frame.nb_samples - first);
        Block block{format, duration, {}};
        block.samples.reserve(count * format.frame_bytes());
        for (int i = first; i < first + count; ++i) {
            for (unsigned channel = 0; channel < format.channels; ++channel) {
                const auto* src = planar ? frame.extended_data[channel] + i * bytes
                                         : frame.extended_data[0] + (i * format.channels + channel) * bytes;
                const auto value = sample(src, packed);
                for (unsigned shift = 0; shift < 32; shift += 8) {
                    block.samples.push_back(static_cast<unsigned char>(value >> shift));
                }
            }
        }
        submit(std::move(block));
    }
}

} // namespace

void decode(const std::string& uri, bool allow_dsd, std::stop_token stop, const Submit& submit,
            unsigned retries, unsigned stall_seconds) {
    if (!uri.starts_with("http://") && !uri.starts_with("https://")) {
        throw std::invalid_argument("HTTP(S) audio URI required");
    }
    Input reader(uri, stop, retries, stall_seconds);
    auto* input = reader.open();
    const auto index = av_find_best_stream(input, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    reader.verify(index, "Selecting audio stream");
    const auto& stream = *input->streams[index];
    auto& parameters = *stream.codecpar;
    reader.normalize_pcm_parameters(parameters);
    const auto codec_id = parameters.codec_id;
    const bool dsd = dsd_codec(codec_id);
    if (dsd && (!allow_dsd || codec_id != AV_CODEC_ID_DSD_MSBF)) {
        throw std::runtime_error("DSD output disabled or unsupported DSD layout; expected interleaved DSDIFF");
    }
    if (!dsd && !pcm_codec(codec_id) && codec_id != AV_CODEC_ID_FLAC && codec_id != AV_CODEC_ID_ALAC) {
        throw std::runtime_error(std::string("Unsupported lossless integer audio format: ") +
                                 avcodec_get_name(codec_id));
    }
    int bits = parameters.bits_per_raw_sample;
    if (bits <= 0) bits = av_get_exact_bits_per_sample(codec_id);
    if (bits <= 0) bits = 32;
    if (parameters.sample_rate <= 0 || parameters.ch_layout.nb_channels < 1 ||
        parameters.ch_layout.nb_channels > 2 || bits > 32) {
        throw std::runtime_error("Unsupported audio format or channel layout");
    }

    const Format format{dsd ? Encoding::dsd : Encoding::pcm, static_cast<unsigned>(parameters.sample_rate),
                        static_cast<unsigned>(parameters.ch_layout.nb_channels),
                        dsd ? 1u : static_cast<unsigned>(bits)};
    const auto duration = duration_us(stream, *input);
    std::unique_ptr<AVPacket, FreePacket> packet(av_packet_alloc());
    if (!packet) throw std::bad_alloc();
    std::unique_ptr<AVCodecContext, FreeCodec> codec;
    std::unique_ptr<AVFrame, FreeFrame> frame;
    if (!dsd) {
        const auto* decoder = avcodec_find_decoder(codec_id);
        if (!decoder) throw std::runtime_error("No decoder available");
        codec.reset(avcodec_alloc_context3(decoder));
        frame.reset(av_frame_alloc());
        if (!codec || !frame) throw std::bad_alloc();
        codec->err_recognition = AV_EF_CRCCHECK | AV_EF_EXPLODE;
        check(avcodec_parameters_to_context(codec.get(), &parameters), "Configuring PCM decoder");
        check(avcodec_open2(codec.get(), decoder, nullptr), "Opening PCM decoder");
    }

    std::int64_t frames = 0;
    const auto receive = [&] {
        while (!stop.stop_requested()) {
            const auto result = avcodec_receive_frame(codec.get(), frame.get());
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
            check(result, "Decoding PCM");
            emit_pcm(*frame, format, duration, submit);
            frames += frame->nb_samples;
            av_frame_unref(frame.get());
        }
    };

    while (!stop.stop_requested()) {
        const auto result = av_read_frame(input, packet.get());
        if (result == AVERROR_EOF) break;
        reader.verify(result, "Reading audio packet");
        if (packet->stream_index == index) {
            if (packet->flags & AV_PKT_FLAG_CORRUPT) throw std::runtime_error("Corrupt or truncated audio packet");
            if (dsd) {
                emit_dsd(*packet, format, duration, submit);
                frames += packet->size / format.channels;
            } else {
                check(avcodec_send_packet(codec.get(), packet.get()), "Submitting PCM packet");
                receive();
            }
        }
        av_packet_unref(packet.get());
    }
    if (stop.stop_requested()) return;
    if (!dsd) {
        check(avcodec_send_packet(codec.get(), nullptr), "Flushing PCM decoder");
        receive();
    }
    reader.finish();
    if (stop.stop_requested()) return;
    if (frames == 0) throw std::runtime_error("Audio stream contains no frames");
    if (stream.duration != AV_NOPTS_VALUE &&
        (pcm_codec(codec_id) || codec_id == AV_CODEC_ID_FLAC || dsd)) {
        const auto expected = av_rescale_q(stream.duration, stream.time_base,
                                          AVRational{1, static_cast<int>(format.rate)});
        if (frames != expected) throw std::runtime_error("Audio length differs from the declared frame count");
    }
}

} // namespace sutge::audio
