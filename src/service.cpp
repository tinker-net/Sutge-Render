#include "service.hpp"

#include "renderer.hpp"
#include "upnp.hpp"

#include <pthread.h>

#include <csignal>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace sutge::service {

int renderer(std::span<char*> arguments, const std::filesystem::path& config) {
    std::string interface;
    while (!arguments.empty()) {
        const std::string_view option = arguments.front();
        if (option != "--interface" || arguments.size() < 2) {
            throw std::invalid_argument("Use renderer [--interface IFACE]");
        }
        interface = arguments[1];
        arguments = arguments.subspan(2);
    }

    // Block the shutdown signals before any thread starts, so only sigwait sees them.
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0) {
        throw std::runtime_error("Could not configure signal handling");
    }
    Renderer playback(config);
    upnp::Device device(playback, interface, std::filesystem::absolute(config).string());
    std::cerr << "UPnP renderer: " << device.name() << " (" << device.address() << ")\n";
    int signal = 0;
    if (sigwait(&signals, &signal) != 0) throw std::runtime_error("Could not wait for shutdown");
    return 0;
}

} // namespace sutge::service
