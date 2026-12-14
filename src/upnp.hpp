#pragma once

#include "renderer.hpp"

#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace sutge::upnp {

enum class Service { transport, rendering, connection };
inline constexpr Service services[] = {Service::transport, Service::rendering, Service::connection};

struct Argument {
    std::string_view name;
    std::string_view variable;
};

struct Action {
    std::string_view name;
    std::vector<Argument> inputs;
    std::vector<Argument> outputs;
};

using Values = std::vector<std::pair<std::string, std::string>>;

struct Fault : std::runtime_error {
    int code;
    Fault(int code, const char* message) : std::runtime_error(message), code(code) {}
};

std::string service_type(Service service);
std::string service_id(Service service);
std::string description(std::string_view name, std::string_view udn);
std::string scpd(Service service);
std::span<const Action> actions(Service service);
std::string escape(std::string_view text);
Values dispatch(Renderer& renderer, Service service, std::string_view action, const Values& input);
std::string event(Renderer& renderer, Service service);

class Device {
public:
    Device(Renderer& renderer, const std::string& interface, std::string identity);
    ~Device();
    std::string name() const;
    std::string address() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sutge::upnp
