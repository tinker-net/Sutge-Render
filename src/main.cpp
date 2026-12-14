#include "audio.hpp"
#include "mixer.hpp"

#include <charconv>
#include <csignal>
#include <iomanip>
#include <iostream>
#include <pthread.h>
#include <string_view>
#include <thread>

namespace {

void usage() {
    std::cerr << "Usage: sutge-play [--dsd native|dop] hw:CARD=...,DEV=0 URL [NEXT_URL]\n"
                 "       sutge-play mixer hw:CARD=...,DEV=0 [--control NAME INDEX]"
                 " list|get|set PERCENT|mute|unmute\n";
}

bool unsigned_argument(std::string_view text, unsigned& parsed) {
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, parsed);
    return result.ec == std::errc{} && result.ptr == end;
}

void print_control(const sutge::MixerElement& element) {
    std::cout << std::quoted(element.id.name) << ' ' << element.id.index << ", raw "
              << element.raw.minimum << "…" << element.raw.maximum;
    if (element.centidb) {
        std::cout << ", " << std::fixed << std::setprecision(2) << element.centidb->minimum / 100.0
                  << "…" << element.centidb->maximum / 100.0 << " dB";
    }
    if (element.mute) std::cout << ", mute switch";
    std::cout << '\n';
}

int mixer_command(int argc, char** argv) {
    if (argc < 4) {
        usage();
        return 2;
    }
    int index = 3;
    std::optional<sutge::MixerElementId> element;
    if (std::string_view(argv[index]) == "--control") {
        unsigned id = 0;
        if (argc < 7 || !unsigned_argument(argv[index + 2], id)) {
            usage();
            return 2;
        }
        element = sutge::MixerElementId{argv[index + 1], id};
        index += 3;
    }
    const std::string_view action = argv[index];
    unsigned percent = 0;
    if (action == "set") {
        if (argc != index + 2 || !unsigned_argument(argv[index + 1], percent) || percent > 100) {
            std::cerr << "Volume must be an integer between 0 and 100\n";
            return 2;
        }
    } else if (argc != index + 1 || (action != "list" && action != "get" &&
                                     action != "mute" && action != "unmute")) {
        usage();
        return 2;
    }

    sutge::HardwareMixer mixer(argv[2], element);
    if (action == "list") {
        const auto controls = mixer.elements();
        if (controls.empty()) std::cout << "No adjustable hardware playback volume on this ALSA card\n";
        for (const auto& control : controls) print_control(control);
        return 0;
    }
    if (action == "get") {
        const auto state = mixer.state();
        print_control(state.element);
        std::cout << "Volume " << state.percent << "%";
        if (state.centidb) {
            std::cout << " (" << std::fixed << std::setprecision(2) << *state.centidb / 100.0 << " dB)";
        }
        if (state.muted && *state.muted) std::cout << ", muted";
        std::cout << '\n';
    } else if (action == "set") {
        mixer.set_volume(percent);
    } else {
        mixer.set_mute(action == "mute");
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "mixer") {
        try {
            return mixer_command(argc, argv);
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }
    int index = 1;
    auto dsd = sutge::DsdOutput::disabled;
    if (argc > 2 && std::string_view(argv[index]) == "--dsd") {
        const std::string_view mode = argv[index + 1];
        if (mode == "native") dsd = sutge::DsdOutput::native;
        else if (mode == "dop") dsd = sutge::DsdOutput::dop;
        else {
            usage();
            return 2;
        }
        index += 2;
    }
    if (argc - index < 2 || argc - index > 3) {
        usage();
        return 2;
    }

    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    const auto mask_result = pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    if (mask_result != 0) {
        std::cerr << "Could not configure signal handling\n";
        return 1;
    }

    try {
        std::stop_source stop;
        std::jthread monitor([&](std::stop_token done) {
            while (!done.stop_requested()) {
                const timespec interval{0, 100000000};
                if (sigtimedwait(&signals, nullptr, &interval) > 0) {
                    stop.request_stop();
                    break;
                }
            }
        });
        sutge::AudioSession session({argv[index], dsd});
        if (argc - index == 3) session.set_next(argv[index + 2]);
        std::string error;
        std::uint64_t previous_track = 0;
        std::int64_t previous_second = -1;
        const auto report = [&](const sutge::AudioProgress& progress) {
            const auto seconds = progress.elapsed_us / 1000000;
            if (previous_track != progress.track || previous_second != seconds) {
                std::cerr << "Track " << progress.track << ", " << seconds
                          << " s, ALSA underruns " << progress.xruns << '\n';
                previous_track = progress.track;
                previous_second = seconds;
            }
        };
        const auto result = session.play(argv[index + 1], stop.get_token(), report, error);
        if (result == sutge::AudioResult::error) {
            std::cerr << error << '\n';
            return 1;
        }
        return result == sutge::AudioResult::cancelled ? 130 : 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
