#include "audio.hpp"

#include <csignal>
#include <iostream>
#include <pthread.h>
#include <string_view>
#include <thread>

namespace {

void usage() {
    std::cerr << "Usage: sutge-play [--dsd native|dop] hw:CARD=...,DEV=0 URL [NEXT_URL]\n";
}

} // namespace

int main(int argc, char** argv) {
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
