#pragma once

#include "audio.hpp"

#include <alsa/asoundlib.h>

#include <functional>
#include <span>
#include <vector>

namespace sutge::audio {

enum class Encoding { pcm, dsd };

struct Format {
    Encoding encoding = Encoding::pcm;
    unsigned rate = 0;
    unsigned channels = 0;
    unsigned bits = 0;

    bool operator==(const Format&) const = default;
    unsigned frame_bytes() const { return channels * (encoding == Encoding::pcm ? 4 : 1); }
};

struct Block {
    // PCM has a signed, left-justified 32-bit little-endian word per channel.
    // DSD has a byte per channel with the oldest bit in the MSB.
    Format format;
    std::int64_t duration_us;
    std::vector<unsigned char> samples;
    std::int64_t start_us = 0;
    bool discontinuity = false;
};

using Submit = std::function<void(Block)>;
void decode(const std::string& uri, bool allow_dsd, std::stop_token stop, const Submit& submit,
            unsigned retries = 5, unsigned stall_seconds = 10);
void decode(const AudioSource& source, bool allow_dsd, std::stop_token stop, const Submit& submit,
            unsigned retries = 5, unsigned stall_seconds = 10);

enum class Packing {
    pcm16, pcm24_packed, pcm24_word, pcm32,
    dsd8, dsd16_be, dsd16_le, dsd32_be, dsd32_le,
    dop24_packed, dop24_word, dop32
};

struct OutputFormat {
    snd_pcm_format_t alsa;
    unsigned rate;
    unsigned channels;
    Packing packing;
    unsigned group;
    unsigned sample_bytes;
};

std::vector<OutputFormat> output_formats(Format format, DsdOutput dsd);
std::vector<unsigned char> pack(std::span<const unsigned char> input, Format source,
                                OutputFormat output, bool& dop_marker);

class AlsaOutput {
public:
    explicit AlsaOutput(std::string device);
    ~AlsaOutput();

    void configure(Format source, const AudioOptions& options);
    void write(std::span<const unsigned char> input, std::stop_token stop,
               const std::function<void()>& on_write);
    void drain(std::stop_token stop, const std::function<void()>& on_wait);
    bool pause();
    void unpause();
    std::int64_t played();
    std::int64_t submitted() const { return submitted_; }
    unsigned rate() const { return actual_.rate; }
    unsigned group() const { return actual_.group; }
    unsigned xruns() const { return xruns_; }
    const AudioOutputStatus& status() const { return status_; }

private:
    std::string device_;
    snd_pcm_t* pcm_ = nullptr;
    Format source_;
    OutputFormat actual_{};
    std::int64_t submitted_ = 0;
    std::int64_t played_ = 0;
    unsigned xruns_ = 0;
    AudioOutputStatus status_;
    bool marker_ = false;
};

} // namespace sutge::audio
