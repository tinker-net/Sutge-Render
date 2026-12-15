#include "audio_internal.hpp"
#include "server.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string_view>

using namespace sutge;
using namespace sutge::audio;

namespace {

using Bytes = std::vector<unsigned char>;

void word(std::string& out, std::uint64_t value, unsigned bytes, bool big_endian = false) {
    for (unsigned byte = 0; byte < bytes; ++byte) {
        const auto shift = (big_endian ? bytes - 1 - byte : byte) * 8;
        out.push_back(static_cast<char>(value >> shift));
    }
}

std::string wave(unsigned bits, unsigned rate, const std::string& samples, bool extensible = false,
                 unsigned valid_bits = 0) {
    const auto sample_bytes = bits / 8;
    const auto alignment = sample_bytes * 2;
    std::string format;
    word(format, extensible ? 0xfffe : 1, 2);
    word(format, 2, 2);
    word(format, rate, 4);
    word(format, rate * alignment, 4);
    word(format, alignment, 2);
    word(format, bits, 2);
    if (extensible) {
        word(format, 22, 2);
        word(format, valid_bits ? valid_bits : bits, 2);
        word(format, 3, 4);
        format.append("\x01\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xaa\x00\x38\x9b\x71", 16);
    }

    std::string body = "WAVEfmt ";
    word(body, format.size(), 4);
    body += format;
    body += "JUNK";
    word(body, 3, 4);
    body.append("abc\0", 4);
    body += "data";
    word(body, samples.size(), 4);
    body += samples;
    std::string file = "RIFF";
    word(file, body.size(), 4);
    return file + body;
}

void verify_padded_wave() {
    std::string pcm;
    for (unsigned i = 0; i < 2048; ++i) word(pcm, (i * 0x7ce941u) & 0xffffff00u, 4);
    const auto fixture = wave(32, 192000, pcm, true, 24);
    HttpServer server([&](int client, const std::string&) { HttpServer::ok(client, fixture); });
    Bytes decoded;
    decode(server.base() + "/wave", false, {}, [&](Block block) {
        check(block.format.rate == 192000 && block.format.channels == 2);
        decoded.insert(decoded.end(), block.samples.begin(), block.samples.end());
    });
    check(decoded == Bytes(pcm.begin(), pcm.end()));
}

void verify_wav_length_compatibility() {
    std::string samples(6000, '\0');
    for (std::size_t i = 0; i < samples.size(); ++i) samples[i] = static_cast<char>(i * 13);
    const auto padded = wave(24, 48000, samples + std::string(2, '\0'));
    const auto truncated = padded.substr(0, padded.size() - 8);
    auto unknown = wave(24, 48000, samples);
    const auto data_size = unknown.size() - samples.size() - 4;
    std::string placeholder;
    word(placeholder, 0x7fffc000, 4);
    unknown.replace(data_size, 4, placeholder);
    HttpServer server([&](int client, const std::string& request) {
        if (request.starts_with("GET /dropped ")) {
            HttpServer::send_text(client, "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(padded.size()) +
                                          "\r\nConnection: close\r\n\r\n");
            HttpServer::send_text(client, truncated);
        } else if (request.starts_with("GET /truncated ")) HttpServer::ok(client, truncated);
        else if (request.starts_with("GET /unknown ")) HttpServer::ok(client, unknown);
        else HttpServer::ok(client, padded);
    });

    for (const auto* path : {"/padded", "/unknown"}) {
        std::string output;
        bool marker = false;
        decode(server.base() + path, false, {}, [&](Block block) {
            const auto format = output_formats(block.format, DsdOutput::disabled).front();
            const auto packed = pack(block.samples, block.format, format, marker);
            output.append(packed.begin(), packed.end());
        });
        check(output == samples);
    }

    bool failed = false;
    try {
        decode(server.base() + "/truncated", false, {}, [](Block) {});
    } catch (const std::runtime_error&) {
        failed = true;
    }
    check(failed);

    failed = false;
    try {
        decode(server.base() + "/dropped", false, {}, [](Block) {});
    } catch (const std::runtime_error& error) {
        failed = true;
        check(std::string_view(error.what()).starts_with("HTTP 200 at byte " + std::to_string(truncated.size())));
    }
    check(failed);
}

std::string dff_chunk(std::string tag, const std::string& value) {
    word(tag, value.size(), 8, true);
    tag += value;
    if (value.size() & 1) tag.push_back(0);
    return tag;
}

std::string dff(const std::string& samples) {
    std::string rate, channels, version;
    word(version, 0x01050000, 4, true);
    word(rate, 2822400, 4, true);
    word(channels, 2, 2, true);
    channels += "SLFTSRGT";
    const auto properties = "SND " + dff_chunk("FS  ", rate) + dff_chunk("CHNL", channels) +
                            dff_chunk("CMPR", std::string("DSD \x03") + "DSD");
    return dff_chunk("FRM8", "DSD " + dff_chunk("FVER", version) +
                            dff_chunk("PROP", properties) + dff_chunk("DSD ", samples));
}

void verify_wave(unsigned bits, unsigned rate, bool extensible) {
    Bytes expected;
    std::string source;
    const unsigned size = bits / 8;
    for (unsigned i = 0; i < 8194; ++i) {
        auto value = i == 0 ? 0x80000000u : i * 0x77aecc89u;
        value &= 0xffffffffu << (32 - bits);
        word(source, value >> (32 - bits), size);
        for (unsigned byte = 0; byte < 4; ++byte) expected.push_back(value >> (byte * 8));
    }
    const auto fixture = wave(bits, rate, source, extensible);
    HttpServer server([&](int client, const std::string&) { HttpServer::ok(client, fixture); });
    Bytes decoded, output;
    bool marker = false;
    decode(server.base() + "/wave", false, {}, [&](Block block) {
        check((block.format == Format{Encoding::pcm, rate, 2, bits}));
        decoded.insert(decoded.end(), block.samples.begin(), block.samples.end());
        const auto preferred = output_formats(block.format, DsdOutput::disabled).front();
        const auto converted = pack(block.samples, block.format, preferred, marker);
        output.insert(output.end(), converted.begin(), converted.end());
    });
    check(decoded == expected);
    check(output == Bytes(source.begin(), source.end()));
}

void verify_dsd() {
    const Format format{Encoding::dsd, 352800, 2, 1};
    const Bytes data{0x01, 0x81, 0x02, 0x82, 0x03, 0x83, 0x04, 0x84};
    const std::string samples(data.begin(), data.end());
    const auto fixture = dff(samples);
    const auto seekable = dff(samples + samples);
    auto short_form = fixture;
    std::string declared_size;
    word(declared_size, fixture.size() - 16, 8, true);
    short_form.replace(4, 8, declared_size);
    auto unknown_size = fixture;
    unknown_size.replace(unknown_size.size() - samples.size() - 8, 8, std::string(8, '\0'));
    auto marked_size = fixture;
    marked_size.replace(marked_size.size() - samples.size() - 8, 8, std::string(8, '\xff'));
    const auto odd_size = dff(samples + '\x17');
    const auto truncated = fixture.substr(0, fixture.size() - 2);
    HttpServer server([&](int client, const std::string& request) {
        if (request.starts_with("GET /seek ")) HttpServer::ok(client, seekable);
        else if (request.starts_with("GET /short-form ")) HttpServer::ok(client, short_form);
        else if (request.starts_with("GET /unknown-size ")) HttpServer::ok(client, unknown_size);
        else if (request.starts_with("GET /marked-size ")) HttpServer::ok(client, marked_size);
        else if (request.starts_with("GET /odd-size ")) HttpServer::ok(client, odd_size);
        else HttpServer::ok(client, request.starts_with("GET /truncated ") ? truncated : fixture);
    });

    Bytes decoded;
    decode(server.base() + "/dff", true, {}, [&](Block block) {
        check(block.format == format);
        decoded.insert(decoded.end(), block.samples.begin(), block.samples.end());
    });
    check(decoded == data);
    for (const auto* path : {"/short-form", "/unknown-size", "/marked-size", "/odd-size"}) {
        Bytes recovered;
        decode(server.base() + path, true, {}, [&](Block block) {
            check(block.format == format);
            recovered.insert(recovered.end(), block.samples.begin(), block.samples.end());
        });
        check(recovered == data);
    }
    Bytes seek_result;
    decode(AudioSource{server.base() + "/seek", false, 13}, true, {}, [&](Block block) {
        check(block.duration_us == 23 && block.start_us == 11);
        seek_result.insert(seek_result.end(), block.samples.begin(), block.samples.end());
    });
    check(seek_result == data);

    bool marker = false;
    const auto native = output_formats(format, DsdOutput::native);
    check(native.front().alsa == SND_PCM_FORMAT_DSD_U32_BE && native.front().rate == 88200);
    check((pack(decoded, format, native[0], marker) == Bytes{1, 2, 3, 4, 0x81, 0x82, 0x83, 0x84}));
    check((pack(decoded, format, native[1], marker) == Bytes{4, 3, 2, 1, 0x84, 0x83, 0x82, 0x81}));
    const auto dop = output_formats(format, DsdOutput::dop);
    check(dop.front().rate == 176400);
    marker = false;
    auto first = pack(std::span(decoded).first(4), format, dop.front(), marker);
    auto second = pack(std::span(decoded).last(4), format, dop.front(), marker);
    check((first == Bytes{2, 1, 0x05, 0x82, 0x81, 0x05}));
    check((second == Bytes{4, 3, 0xfa, 0x84, 0x83, 0xfa}));
    bool rejected = false;
    try {
        decode(server.base() + "/dff", false, {}, [](Block) {});
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    check(rejected);
    rejected = false;
    try {
        decode(server.base() + "/truncated", true, {}, [](Block) {});
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    check(rejected);
}

void verify_streaming_dsd() {
    std::string samples(512 * 1024, '\0');
    for (std::size_t i = 0; i < samples.size(); ++i) samples[i] = static_cast<char>(i * 73);
    const auto fixture = dff(samples);
    const auto split = fixture.size() / 2;
    std::atomic<bool> got_audio{false};
    HttpServer server([&](int client, const std::string&) {
        HttpServer::send_text(client, "HTTP/1.1 200 OK\r\nContent-Type: audio/dff\r\n\r\n");
        HttpServer::send_text(client, std::string_view(fixture).substr(0, split));
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!got_audio && std::chrono::steady_clock::now() < limit) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        HttpServer::send_text(client, std::string_view(fixture).substr(split));
        // The sender leaves the HTTP response open even after the last sample.
        pollfd socket{client, POLLIN, 0};
        poll(&socket, 1, 4000);
    });

    std::string result;
    decode(server.base() + "/music.dff", true, {}, [&](Block block) {
        check((block.format == Format{Encoding::dsd, 352800, 2, 1}));
        result.append(block.samples.begin(), block.samples.end());
        got_audio = true;
    }, 0, 1);
    check(result == samples);
}

void verify_wav_open_connection() {
    const std::string samples(192000, '\x17');
    const auto fixture = wave(16, 48000, samples);
    HttpServer server([&](int client, const std::string&) {
        HttpServer::send_text(client, "HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\n\r\n");
        HttpServer::send_text(client, fixture);
        pollfd socket{client, POLLIN, 0};
        poll(&socket, 1, 4000);
    });

    std::string output;
    bool marker = false;
    decode(server.base() + "/music.wav", false, {}, [&](Block block) {
        const auto format = output_formats(block.format, DsdOutput::disabled).front();
        const auto packed = pack(block.samples, block.format, format, marker);
        output.append(packed.begin(), packed.end());
    }, 0, 1);
    check(output == samples);
}

void verify_seek() {
    std::string pcm;
    for (unsigned i = 0; i < 96000; ++i) word(pcm, i * 0x7ce941u, 4);
    const auto fixture = wave(32, 48000, pcm);
    constexpr std::size_t offset = 24000 * 8;
    const auto expected = pcm.substr(offset);
    const auto range_start = fixture.size() - pcm.size() + offset;
    std::atomic<unsigned> valid{}, ignored{}, changes{};
    HttpServer server([&](int client, const std::string& request) {
        const auto send = [=](std::string_view text) { HttpServer::send_text(client, text); };
        const bool range = request.find("Range: bytes=") != request.npos;
        const bool ignore = request.starts_with("GET /ignore ");
        const bool change = request.starts_with("GET /change ");
        const bool weak = request.starts_with("GET /weak ");
        if (range) {
            const auto offset_matches = request.find("Range: bytes=" + std::to_string(range_start) + "-") != request.npos;
            if (!offset_matches) std::cerr << "Expected range at " << range_start << " but received " << request;
            check(offset_matches);
            check(request.find("If-Range: \"original\"") != request.npos);
            if (ignore) ++ignored;
            else {
                if (change) ++changes;
                else ++valid;
                send("HTTP/1.1 206 Partial Content\r\nContent-Length: " + std::to_string(expected.size()) +
                     "\r\nContent-Range: bytes " + std::to_string(range_start) + "-" +
                     std::to_string(fixture.size() - 1) + "/" + std::to_string(fixture.size()) +
                     "\r\nETag: " + (change ? "\"different\"" : "\"original\"") + "\r\n\r\n");
                send(expected);
                return;
            }
        }
        const auto tag = weak ? "W/\"original\"" : change && changes ? "\"different\"" : "\"original\"";
        send("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(fixture.size()) + "\r\nETag: " + tag +
             "\r\n\r\n");
        send(fixture);
    });
    for (const auto* path : {"/range", "/ignore", "/weak"}) {
        Bytes decoded;
        decode(AudioSource{server.base() + path, false, 500000}, false, {}, [&](Block block) {
            check(block.start_us == 500000 && block.duration_us == 1000000);
            decoded.insert(decoded.end(), block.samples.begin(), block.samples.end());
        });
        check(decoded == Bytes(expected.begin(), expected.end()));
    }
    check(valid == 1 && ignored == 1);
    bool rejected = false;
    try {
        decode(AudioSource{server.base() + "/change", false, 500000}, false, {}, [](Block) { check(false); });
    } catch (const std::runtime_error& error) {
        rejected = std::string_view(error.what()).find("resource changed") != std::string_view::npos;
    }
    check(changes == 1 && rejected);
}

void verify_live() {
    std::atomic<unsigned> requests{};
    const auto first = wave(32, 48000, std::string(8192, 'A'));
    const auto second = wave(32, 48000, std::string(8192, 'B'));
    HttpServer server([&](int client, const std::string&) {
        const auto count = ++requests;
        if (count == 1) {
            HttpServer::send_text(client, "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(first.size()) +
                                         "\r\n\r\n");
            HttpServer::send_text(client, std::string_view(first).substr(0, first.size() - 1));
        } else if (count == 2) {
            HttpServer::ok(client, second);
        } else {
            HttpServer::send_text(client, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        }
    });
    std::string decoded;
    unsigned discontinuities = 0;
    bool terminal_failure = false;
    try {
        decode(AudioSource{server.base() + "/live", true}, false, {}, [&](Block block) {
            check(block.duration_us == -1);
            if (block.discontinuity) {
                ++discontinuities;
                check(decoded.size() == 8184);
            }
            decoded.append(block.samples.begin(), block.samples.end());
        }, 4, 1);
    } catch (const std::runtime_error& error) {
        terminal_failure = std::string_view(error.what()).find("HTTP 404") != std::string_view::npos;
    }
    check(requests == 3 && discontinuities == 1 && terminal_failure);
    check(decoded == std::string(8184, 'A') + std::string(8192, 'B'));
}

void verify_alsa_sequence() {
    char directory[] = "/tmp/sutge-audio-test-XXXXXX";
    check(mkdtemp(directory) != nullptr);
    const auto temp = std::filesystem::path(directory);
    const auto config = temp / "alsa.conf";
    const auto capture = temp / "samples.raw";
    std::ofstream(config) <<
        "pcm.hw {\n"
        " @args [ CARD DEV ]\n"
        " @args.CARD { type string }\n"
        " @args.DEV { type integer }\n"
        " type file\n"
        " slave.pcm { type null }\n"
        " format raw\n"
        " file \"" << capture.string() << "\"\n"
        "}\n";
    check(setenv("ALSA_CONFIG_PATH", config.c_str(), 1) == 0);

    std::string first, second;
    for (unsigned i = 0; i < 65538; ++i) {
        word(first, i * 0x7ce941u, 3);
        word(second, i * 0x50c5d3u, 3);
    }
    const auto a = wave(24, 48000, first);
    const auto b = wave(24, 48000, second);
    const auto native_dsd = dff("\x01\x81\x02\x82\x03\x83\x04\x84\x05\x85");
    std::atomic<bool> current_sent{false};
    std::atomic<bool> premature_request{false};
    std::atomic<bool> position_reported{false};
    std::atomic<bool> next_wait_timed_out{false};
    HttpServer server([&](int client, const std::string& request) {
        if (request.starts_with("GET /missing ")) {
            HttpServer::send_text(client, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        } else if (request.starts_with("GET /second ")) {
            if (!current_sent) premature_request = true;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!position_reported && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (!position_reported) next_wait_timed_out = true;
            HttpServer::ok(client, b);
        } else if (request.starts_with("GET /native ")) {
            HttpServer::ok(client, native_dsd);
        } else {
            current_sent = false;
            HttpServer::send_text(client, "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(a.size()) +
                                          "\r\nConnection: close\r\n\r\n");
            constexpr std::size_t first_part = 96 * 1024;
            HttpServer::send_text(client, std::string_view(a).substr(0, first_part));
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
            while (!premature_request && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            // Model a server with one media reader that abandons the current
            // response as soon as the renderer opens the next track.
            if (premature_request) return;
            current_sent = true;
            HttpServer::send_text(client, std::string_view(a).substr(first_part));
        }
    });
    std::vector<std::uint64_t> tracks;
    std::string error;
    AudioSession session({"hw:TEST,0"});
    session.set_next(server.base() + "/second");
    // Give an eager prefetch time to reach the origin before Play.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto result = session.play(server.base() + "/first", {}, [&](const AudioProgress& progress) {
        if (tracks.empty() || tracks.back() != progress.track) tracks.push_back(progress.track);
        if (progress.track == 1 && progress.elapsed_us >= 80000) position_reported = true;
        check(progress.xruns == 0);
    }, error);
    if (!error.empty()) std::cerr << error << '\n';
    check(result == AudioResult::eof);
    check(!premature_request);
    check(!next_wait_timed_out);
    check((tracks == std::vector<std::uint64_t>{1, 2}));

    const auto read_capture = [&] {
        std::ifstream stream(capture, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    };
    check(read_capture() == first + second);

    session.set_next(server.base() + "/missing");
    const auto failed_next = session.play(server.base() + "/first", {}, {}, error);
    check(failed_next == AudioResult::error && error.find("HTTP 404") != error.npos);
    check(read_capture() == first);

    AudioSession native({"hw:TEST,0", DsdOutput::native});
    const auto dsd_result = native.play(server.base() + "/native", {}, {}, error);
    if (!error.empty()) std::cerr << error << '\n';
    check(dsd_result == AudioResult::eof);
    check(read_capture() == "\x01\x02\x03\x04\x81\x82\x83\x84\x05\x69\x69\x69\x85\x69\x69\x69");
    std::filesystem::remove_all(temp);
}

} // namespace

int main() {
    for (auto rate : {44100u, 48000u, 88200u, 96000u, 176400u, 192000u, 352800u, 384000u}) {
        for (auto bits : {16u, 24u, 32u}) {
            verify_wave(bits, rate, false);
            verify_wave(bits, rate, true);
        }
    }
    verify_padded_wave();
    verify_wav_length_compatibility();
    verify_dsd();
    verify_streaming_dsd();
    verify_wav_open_connection();
    verify_seek();
    verify_live();
    verify_alsa_sequence();
}
