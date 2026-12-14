#pragma once

#include <filesystem>
#include <span>

namespace sutge::web {

int command(std::span<char*> arguments, const std::filesystem::path& config, bool renderer = false);

} // namespace sutge::web
