#pragma once

#include "settings.hpp"

namespace sutge::web {

std::string render_panel(const Settings& settings, std::string_view csrf,
                         std::string_view message, bool error);
std::string mixer_value(const std::optional<MixerElementId>& mixer);

} // namespace sutge::web
