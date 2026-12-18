#pragma once

#include <filesystem>
#include <span>

namespace sutge::service {

// Run the UPnP AV renderer until SIGINT or SIGTERM. Settings are read from
// `config`; the UPnP UUID derives from its absolute path.
int renderer(std::span<char*> arguments, const std::filesystem::path& config);

} // namespace sutge::service
