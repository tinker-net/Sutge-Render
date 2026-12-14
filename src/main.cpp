#include "audio.hpp"
#include "settings.hpp"
#include "web.hpp"

#include <csignal>
#include <iomanip>
#include <iostream>
#include <pthread.h>
#include <thread>

namespace {

using Args = std::span<char*>;
using Path = std::optional<std::filesystem::path>;

std::filesystem::path config_path(const Path& path) {
    return path ? *path : sutge::default_settings_path();
}

void usage() {
    std::cerr << "Usage: sutge-play [--config FILE] [--dsd native|dop|off] [hw:CARD=...,DEV=0] URL [NEXT_URL]\n"
                 "       sutge-play [--config FILE] mixer [hw:CARD=...,DEV=0] [--control NAME INDEX]"
                 " list|get|set PERCENT|mute|unmute\n"
                 "       sutge-play [--config FILE] web [--bind IPv4] [--port PORT]\n"
                 "       sutge-play [--config FILE] renderer [--interface IFACE] [--bind IPv4] [--port PORT]\n"
                 "       sutge-play --version\n";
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

int mixer_command(Args args, const Path& path) {
    if (args.empty()) {
        usage();
        return 2;
    }
    std::string device;
    std::optional<sutge::MixerElementId> element;
    if (std::string_view(args.front()).starts_with("hw:")) {
        device = args.front();
        args = args.subspan(1);
    } else {
        const auto settings = sutge::load_settings(config_path(path));
        device = settings.audio.device;
        element = settings.mixer;
    }
    if (!args.empty() && std::string_view(args.front()) == "--control") {
        if (args.size() < 4) {
            usage();
            return 2;
        }
        try {
            element = sutge::MixerElementId{args[1], sutge::parse_unsigned(args[2], "control index")};
        } catch (const std::invalid_argument&) {
            usage();
            return 2;
        }
        args = args.subspan(3);
    }
    if (args.empty()) {
        usage();
        return 2;
    }
    const std::string_view action = args.front();
    unsigned percent = 0;
    if (action == "set") {
        try {
            if (args.size() != 2) throw std::invalid_argument("Invalid argument count");
            percent = sutge::parse_unsigned(args[1], "volume");
            if (percent > 100) throw std::invalid_argument("Invalid volume");
        } catch (const std::invalid_argument&) {
            std::cerr << "Volume must be an integer between 0 and 100\n";
            return 2;
        }
    } else if (args.size() != 1 || (action != "list" && action != "get" &&
                                    action != "mute" && action != "unmute")) {
        usage();
        return 2;
    }

    if (device.empty()) throw std::runtime_error("Select a device in the web panel or pass an ALSA hw: device");
    sutge::HardwareMixer mixer(device, element);
    if (action == "list") {
        const auto controls = mixer.elements();
        if (controls.empty()) std::cout << "No adjustable hardware playback volume on this ALSA card\n";
        for (const auto& control : controls) print_control(control);
    } else if (action == "get") {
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

int playback(Args args, const Path& path) {
    std::optional<sutge::DsdOutput> dsd;
    if (!args.empty() && std::string_view(args.front()) == "--dsd") {
        if (args.size() < 3) {
            usage();
            return 2;
        }
        try {
            dsd = sutge::parse_dsd_mode(args[1]);
        } catch (const std::invalid_argument&) {
            usage();
            return 2;
        }
        args = args.subspan(2);
    }
    sutge::AudioOptions options;
    if (!args.empty() && std::string_view(args.front()).starts_with("hw:")) {
        if (path) options = sutge::load_settings(*path).audio;
        options.device = args.front();
        args = args.subspan(1);
    } else if (!args.empty()) {
        const std::string_view url = args.front();
        if (url.starts_with("http://") || url.starts_with("https://")) {
            options = sutge::load_settings(config_path(path)).audio;
            if (options.device.empty()) {
                throw std::runtime_error("Select a device in the web panel or pass an ALSA hw: device");
            }
        } else {
            usage();
            return 2;
        }
    }
    if (args.empty() || args.size() > 2) {
        usage();
        return 2;
    }
    if (dsd) options.dsd = *dsd;

    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0) {
        throw std::runtime_error("Could not configure signal handling");
    }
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
    sutge::AudioSession session(options);
    if (args.size() == 2) session.set_next(args[1]);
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
    const auto result = session.play(args.front(), stop.get_token(), report, error);
    if (result == sutge::AudioResult::error) {
        std::cerr << error << '\n';
        return 1;
    }
    return result == sutge::AudioResult::cancelled ? 130 : 0;
}

} // namespace

int main(int argc, char** argv) {
    auto args = Args(argv + 1, static_cast<std::size_t>(argc - 1));
    Path path;
    if (!args.empty() && std::string_view(args.front()) == "--config") {
        if (args.size() < 3) {
            usage();
            return 2;
        }
        path = args[1];
        args = args.subspan(2);
    }
    if (args.empty() || std::string_view(args.front()) == "--help") {
        usage();
        return args.empty() ? 2 : 0;
    }
    if (args.size() == 1 && std::string_view(args.front()) == "--version") {
        std::cout << "Sutge-Render " << SUTGE_RENDER_VERSION << '\n';
        return 0;
    }
    try {
        const std::string_view command(args.front());
        if (command == "web") return sutge::web::command(args.subspan(1), config_path(path));
        if (command == "renderer") return sutge::web::command(args.subspan(1), config_path(path), true);
        if (command == "mixer") return mixer_command(args.subspan(1), path);
        return playback(args, path);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
