#include "audio_internal.hpp"

#include <stdexcept>

namespace sutge::audio {

std::vector<OutputFormat> output_formats(Format source, DsdOutput dsd) {
    std::vector<OutputFormat> choices;
    const auto add = [&](snd_pcm_format_t alsa, Packing packing, unsigned bytes, unsigned group = 1) {
        if (source.rate % group == 0) {
            choices.push_back({alsa, source.rate / group, source.channels, packing, group, bytes});
        }
    };
    if (source.encoding == Encoding::pcm) {
        if (source.bits <= 16) add(SND_PCM_FORMAT_S16_LE, Packing::pcm16, 2);
        if (source.bits <= 24) {
            add(SND_PCM_FORMAT_S24_3LE, Packing::pcm24_packed, 3);
            add(SND_PCM_FORMAT_S24_LE, Packing::pcm24_word, 4);
        }
        add(SND_PCM_FORMAT_S32_LE, Packing::pcm32, 4);
    } else if (dsd == DsdOutput::native) {
        add(SND_PCM_FORMAT_DSD_U32_BE, Packing::dsd32_be, 4, 4);
        add(SND_PCM_FORMAT_DSD_U32_LE, Packing::dsd32_le, 4, 4);
        add(SND_PCM_FORMAT_DSD_U16_BE, Packing::dsd16_be, 2, 2);
        add(SND_PCM_FORMAT_DSD_U16_LE, Packing::dsd16_le, 2, 2);
        add(SND_PCM_FORMAT_DSD_U8, Packing::dsd8, 1);
    } else if (dsd == DsdOutput::dop) {
        add(SND_PCM_FORMAT_S24_3LE, Packing::dop24_packed, 3, 2);
        add(SND_PCM_FORMAT_S24_LE, Packing::dop24_word, 4, 2);
        add(SND_PCM_FORMAT_S32_LE, Packing::dop32, 4, 2);
    }
    return choices;
}

std::vector<unsigned char> pack(std::span<const unsigned char> input, Format source,
                                OutputFormat output, bool& dop_marker) {
    const auto stride = source.frame_bytes() * output.group;
    if (input.size() % stride) throw std::invalid_argument("Incomplete output frame");
    std::vector<unsigned char> result;
    result.reserve(input.size() / stride * output.channels * output.sample_bytes);
    for (std::size_t offset = 0; offset < input.size(); offset += stride) {
        auto frame = input.subspan(offset, stride);
        for (unsigned channel = 0; channel < output.channels; ++channel) {
            if (source.encoding == Encoding::pcm) {
                const auto word = frame.subspan(channel * 4, 4);
                const auto padding = 4 - (output.packing == Packing::pcm24_word ? 3 : output.sample_bytes);
                result.insert(result.end(), word.begin() + padding, word.end());
                if (output.packing == Packing::pcm24_word) {
                    result.push_back(word.back() & 0x80 ? 0xff : 0);
                }
            } else if (output.packing == Packing::dop24_packed ||
                       output.packing == Packing::dop24_word || output.packing == Packing::dop32) {
                if (output.packing == Packing::dop32) result.push_back(0);
                result.push_back(frame[source.channels + channel]);
                result.push_back(frame[channel]);
                const auto marker = dop_marker ? 0xfa : 0x05;
                result.push_back(marker);
                if (output.packing == Packing::dop24_word) {
                    result.push_back(dop_marker ? 0xff : 0);
                }
            } else {
                const bool little_endian = output.packing == Packing::dsd16_le ||
                                           output.packing == Packing::dsd32_le;
                for (unsigned i = 0; i < output.group; ++i) {
                    const auto byte = little_endian ? output.group - 1 - i : i;
                    result.push_back(frame[byte * source.channels + channel]);
                }
            }
        }
        dop_marker = !dop_marker;
    }
    return result;
}

} // namespace sutge::audio
