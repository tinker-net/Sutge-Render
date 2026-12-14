#pragma once

#include "audio.hpp"
#include "mixer.hpp"

#include <filesystem>
#include <optional>
#include <string_view>

namespace sutge {

struct Settings {
    AudioOptions audio;
    std::optional<MixerElementId> mixer;
    std::string name = "Sutge-Render";
};

std::filesystem::path default_settings_path();
Settings load_settings(const std::filesystem::path& path);
void save_settings(const std::filesystem::path& path, const Settings& settings);
void validate_settings(const Settings& settings);
std::string_view dsd_mode(DsdOutput mode);
DsdOutput parse_dsd_mode(std::string_view value);
unsigned parse_unsigned(std::string_view value, std::string_view field);

} // namespace sutge
