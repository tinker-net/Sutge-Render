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
#include <bit>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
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

// On live reconnect the first read of the new response can also carry its
// header. Save it for the new demuxer rather than appending it to the old one.
struct Stream {
    std::string uri;
    unsigned retries;
    unsigned stall_seconds;
    std::unique_ptr<HttpStream> http;
    std::vector<unsigned char> pending;
    std::size_t offset = 0;

    Stream(const AudioSource& source, unsigned retries, unsigned stall_seconds)
        : uri(source.uri), retries(retries), stall_seconds(stall_seconds),
          http(std::make_unique<HttpStream>(source.uri,
               source.live ? HttpStream::Mode::live : HttpStream::Mode::finite,
               HttpStream::default_capacity, retries, stall_seconds)) {}

    HttpStream::Read read(std::size_t bytes, std::stop_token stop) {
        if (offset == pending.size()) return http->read(bytes, stop);
        const auto count = std::min(bytes, pending.size() - offset);
        HttpStream::Read result;
        result.bytes.assign(pending.begin() + offset, pending.begin() + offset + count);
        offset += count;
        return result;
    }

    void hold(std::vector<unsigned char> bytes) {
        pending = std::move(bytes);
        offset = 0;
    }

    void seek(HttpStream::Resource resource, std::uint64_t offset, std::stop_token stop) {
        auto candidate = std::make_unique<HttpStream>(uri, HttpStream::Mode::finite, HttpStream::default_capacity,
            retries, stall_seconds, HttpStream::RangeRequest{std::move(resource), offset});
        auto first = candidate->read(1, stop);
        if (first.bytes.empty() || first.status == HttpStream::Status::failed) {
            throw std::runtime_error("Server refused a verified audio seek");
        }
        http.swap(candidate);
        hold(std::move(first.bytes));
    }
};

struct RangeSeekFailed {};

class Input {
public:
    Input(Stream& stream, std::stop_token token)
        : stream_(stream), stop_(token) {
        avio_buffer_ = static_cast<unsigned char*>(av_malloc(32 * 1024));
        if (!avio_buffer_) throw std::bad_alloc();
        io_ = avio_alloc_context(avio_buffer_, 32 * 1024, 0, this, &Input::read, nullptr, &Input::seek);
        if (!io_) {
            av_free(avio_buffer_);
            throw std::bad_alloc();
        }
        io_->seekable = 0;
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
            const auto& input = *static_cast<Input*>(context);
            return static_cast<int>(input.stop_.stop_requested() || input.seek_failed_);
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
    }

    std::optional<std::int64_t> wav_frames(unsigned alignment) const {
        if (!alignment || prefix_.size() < 12 || std::memcmp(prefix_.data(), "RIFF", 4) ||
            std::memcmp(prefix_.data() + 8, "WAVE", 4)) return {};
        auto chunks = std::span(prefix_).subspan(12);
        while (chunks.size() >= 8) {
            const auto size = wav_le(chunks.subspan(4, 4));
            if (std::memcmp(chunks.data(), "data", 4) == 0) {
                if (!size || size >= 0x7fffffffu) return {}; // Common streaming placeholders.
                if (size % alignment) throw std::runtime_error("Partial PCM frame in WAV data chunk");
                return size / alignment;
            }
            const auto padded = std::uint64_t(size) + (size & 1);
            if (padded > chunks.size() - 8) return {};
            chunks = chunks.subspan(8 + padded);
        }
        return {};
    }

    void verify(int result, std::string_view action) const {
        if (result >= 0) return;
        const auto network_error = stream_.http->error();
        if (!network_error.empty()) throw std::runtime_error(network_error);
        check(result, action);
    }

    void finish() {
        while (!boundary_ && !stop_.stop_requested()) {
            const auto part = read_part(32 * 1024);
            if (part.status == HttpStream::Status::failed) throw std::runtime_error(stream_.http->error());
            if (part.status != HttpStream::Status::running) break;
        }
    }

    bool boundary() const { return boundary_; }

    std::optional<HttpStream::Resource> resource() const { return stream_.http->resource(); }

    void seek_pcm(int index, std::int64_t frame) {
        io_->seekable = AVIO_SEEKABLE_NORMAL;
        if (av_seek_frame(in_, index, frame, AVSEEK_FLAG_BACKWARD) < 0 || seek_failed_) throw RangeSeekFailed{};
        io_->seekable = 0;
    }

private:
    static std::int64_t seek(void* context, std::int64_t offset, int mode) noexcept {
        auto& self = *static_cast<Input*>(context);
        try {
            auto resource = self.resource();
            if (!resource || resource->size > static_cast<std::uint64_t>(INT64_MAX)) return AVERROR(ENOSYS);
            if (mode == AVSEEK_SIZE) return static_cast<std::int64_t>(resource->size);
            if (self.seek_failed_ || !self.io_->seekable || (mode & ~AVSEEK_FORCE) != SEEK_SET ||
                offset <= 0 || static_cast<std::uint64_t>(offset) >= resource->size) return AVERROR(ENOSYS);
            self.stream_.seek(std::move(*resource), offset, self.stop_);
            return offset;
        } catch (...) {
            self.seek_failed_ = true;
            return AVERROR(EIO);
        }
    }

    HttpStream::Read read_part(std::size_t bytes) {
        if (boundary_) return {{}, false, HttpStream::Status::eof};
        auto part = stream_.read(bytes, stop_);
        if (!part.discontinuity) return part;
        stream_.hold(std::move(part.bytes));
        boundary_ = true;
        return {{}, false, HttpStream::Status::eof};
    }

    static int read(void* context, unsigned char* dst, int size) noexcept {
        auto& self = *static_cast<Input*>(context);
        if (self.seek_failed_) return AVERROR(EIO);
        try {
            const auto part = self.read_part(static_cast<std::size_t>(size));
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

    Stream& stream_;
    std::stop_token stop_;
    std::vector<unsigned char> prefix_;
    bool capture_header_ = true;
    bool boundary_ = false;
    bool seek_failed_ = false;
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

void emit_dsd(const AVPacket& packet, Format format, std::int64_t duration, std::size_t skip, const Submit& submit) {
    if (packet.size % format.channels) throw std::runtime_error("Partial DSD frame");
    constexpr unsigned max_frames = 4096;
    auto bytes = std::span(packet.data, static_cast<std::size_t>(packet.size)).subspan(skip * format.frame_bytes());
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

void emit_pcm(const AVFrame& frame, Format format, std::int64_t duration, int skip, const Submit& submit) {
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
    for (int first = skip; first < frame.nb_samples; first += max_frames) {
        const auto count = std::min(max_frames, frame.nb_samples - first);
        Block block{format, duration, {}};
        if constexpr (std::endian::native == std::endian::little) {
            if (!planar && packed == AV_SAMPLE_FMT_S32) {
                const auto* begin = frame.extended_data[0] + first * format.frame_bytes();
                block.samples.assign(begin, begin + count * format.frame_bytes());
                submit(std::move(block));
                continue;
            }
        }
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

void decode_segment(Input& reader, const AudioSource& source, bool allow_dsd, std::stop_token stop,
                    const Submit& submit, bool reconnected, bool fast_seek,
                    std::optional<HttpStream::Resource>& identity) {
    auto* input = reader.open();
    const auto index = av_find_best_stream(input, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    reader.verify(index, "Selecting audio stream");
    if (identity && reader.resource() != identity) throw std::runtime_error("Audio resource changed during seek");
    const auto& stream = *input->streams[index];
    auto& parameters = *stream.codecpar;
    reader.normalize_pcm_parameters(parameters);
    const auto codec_id = parameters.codec_id;
    const bool dsd = dsd_codec(codec_id);
    if (dsd && (!allow_dsd || source.live || codec_id != AV_CODEC_ID_DSD_MSBF)) {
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
    auto expected = pcm_codec(codec_id) && parameters.block_align > 0
        ? reader.wav_frames(static_cast<unsigned>(parameters.block_align)) : std::nullopt;
    if (!expected && stream.duration != AV_NOPTS_VALUE &&
        (pcm_codec(codec_id) || codec_id == AV_CODEC_ID_FLAC || dsd)) {
        expected = av_rescale_q(stream.duration, stream.time_base, AVRational{1, static_cast<int>(format.rate)});
    }
    const auto duration = source.live ? -1 : expected ?
        av_rescale(*expected, 1000000, format.rate) : duration_us(stream, *input);
    auto skip_frames = av_rescale_rnd(source.start_us, format.rate, 1000000, AV_ROUND_DOWN);
    if (skip_frames < 0 || (expected && !source.live && skip_frames && skip_frames >= *expected)) {
        throw std::runtime_error("Seek target is outside the track");
    }
    if (dsd) skip_frames -= skip_frames % 4;
    const auto start_us = av_rescale(skip_frames, 1000000, format.rate);
    std::int64_t frames = 0;
    if (fast_seek && skip_frames && expected && pcm_codec(codec_id) &&
        std::string_view(input->iformat->name) == "wav" && stream.time_base.num == 1 &&
        stream.time_base.den == static_cast<int>(format.rate)) {
        identity = reader.resource();
        if (identity) {
            reader.seek_pcm(index, skip_frames);
            frames = std::exchange(skip_frames, 0);
        }
    }
    bool emitted = false;
    const auto deliver = [&](Block block) {
        block.start_us = start_us;
        block.discontinuity = reconnected && !emitted;
        emitted = true;
        submit(std::move(block));
    };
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

    const auto receive = [&] {
        while (!stop.stop_requested()) {
            const auto result = avcodec_receive_frame(codec.get(), frame.get());
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
            check(result, "Decoding PCM");
            const auto skip = std::min<std::int64_t>(skip_frames, frame->nb_samples);
            skip_frames -= skip;
            emit_pcm(*frame, format, duration, static_cast<int>(skip), deliver);
            frames += frame->nb_samples;
            av_frame_unref(frame.get());
        }
    };

    while (!stop.stop_requested()) {
        const auto result = av_read_frame(input, packet.get());
        if (result == AVERROR_EOF) break;
        reader.verify(result, "Reading audio packet");
        if (packet->stream_index == index) {
            if (packet->flags & AV_PKT_FLAG_CORRUPT) {
                if (!source.live || !reader.boundary()) throw std::runtime_error("Corrupt or truncated audio packet");
                if (!pcm_codec(codec_id) || parameters.block_align <= 0) break;
                const int aligned = packet->size - packet->size % parameters.block_align;
                if (!aligned) break;
                av_shrink_packet(packet.get(), aligned);
            }
            if (dsd) {
                const auto samples = packet->size / format.channels;
                const auto skip = std::min<std::int64_t>(skip_frames, samples);
                skip_frames -= skip;
                emit_dsd(*packet, format, duration, skip, deliver);
                frames += samples;
            } else if (skip_frames && pcm_codec(codec_id) && parameters.block_align > 0 &&
                       packet->size % parameters.block_align == 0 &&
                       skip_frames >= packet->size / parameters.block_align) {
                const auto samples = packet->size / parameters.block_align;
                skip_frames -= samples;
                frames += samples;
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
    if (source.live && reader.boundary()) return;
    if (!emitted) throw std::runtime_error(source.start_us ? "Seek target is outside the track"
                                                           : "Audio stream contains no frames");
    if (expected && !source.live && frames != *expected) {
        throw std::runtime_error("Audio length differs from the declared frame count");
    }
}

} // namespace

void decode(const AudioSource& source, bool allow_dsd, std::stop_token stop, const Submit& submit,
            unsigned retries, unsigned stall_seconds) {
    if (!source.uri.starts_with("http://") && !source.uri.starts_with("https://")) {
        throw std::invalid_argument("HTTP(S) audio URI required");
    }
    if (source.start_us < 0 || (source.live && source.start_us)) throw std::invalid_argument("Invalid seek target");
    auto stream = std::make_unique<Stream>(source, retries, stall_seconds);
    bool reconnected = false;
    bool fast_seek = true;
    std::optional<HttpStream::Resource> identity;
    while (!stop.stop_requested()) {
        {
            Input reader(*stream, stop);
            try {
                decode_segment(reader, source, allow_dsd, stop, submit, reconnected, fast_seek, identity);
            } catch (const RangeSeekFailed&) {
                fast_seek = false;
            } catch (const std::exception&) {
                if (!source.live || !reader.boundary()) throw;
            }
            if (fast_seek) {
                if (!source.live || !reader.boundary()) return;
                reconnected = true;
                continue;
            }
        }
        if (stop.stop_requested()) return;
        // A server can advertise an immutable resource and still ignore Range.
        // Retry the seek sequentially against that same validated identity.
        Stream sequential(source, retries, stall_seconds);
        Input reader(sequential, stop);
        decode_segment(reader, source, allow_dsd, stop, submit, reconnected, false, identity);
        return;
    }
}

void decode(const std::string& uri, bool allow_dsd, std::stop_token stop, const Submit& submit,
            unsigned retries, unsigned stall_seconds) {
    decode(AudioSource{uri}, allow_dsd, stop, submit, retries, stall_seconds);
}

} // namespace sutge::audio
