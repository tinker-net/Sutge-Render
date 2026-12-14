#pragma once

#include <filesystem>
#include <span>

namespace sutge::web {

int command(std::span<char*> arguments, const std::filesystem::path& config);

} // namespace sutge::web
