#include "settings.hpp"

#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <map>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace sutge {
namespace {

void require_line(std::string_view value, std::size_t limit, std::string_view name) {
    if (value.size() > limit || value.find_first_of("\r\n\0", 0, 3) != value.npos) {
        throw std::invalid_argument("Invalid " + std::string(name));
    }
}

[[noreturn]] void io_error(std::string_view action) {
    throw std::system_error(errno, std::generic_category(), std::string(action));
}

} // namespace

std::filesystem::path default_settings_path() {
    if (const auto* config = std::getenv("XDG_CONFIG_HOME"); config && *config) {
        return std::filesystem::path(config) / "sutge-render/settings.conf";
    }
    if (const auto* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".config/sutge-render/settings.conf";
    }
    throw std::runtime_error("Specify --config because no user configuration directory is available");
}

DsdOutput parse_dsd_mode(std::string_view value) {
    if (value == "off") return DsdOutput::disabled;
    if (value == "native") return DsdOutput::native;
    if (value == "dop") return DsdOutput::dop;
    throw std::invalid_argument("DSD debe ser desactivado, nativo o DoP");
}

std::string_view dsd_mode(DsdOutput mode) {
    if (mode == DsdOutput::native) return "native";
    if (mode == DsdOutput::dop) return "dop";
    return "off";
}

unsigned parse_unsigned(std::string_view value, std::string_view field) {
    if (!value.empty()) {
        unsigned number = 0;
        const auto end = value.data() + value.size();
        const auto result = std::from_chars(value.data(), end, number);
        if (result.ec == std::errc{} && result.ptr == end) return number;
    }
    throw std::invalid_argument("Valor entero inválido para " + std::string(field));
}

void validate_settings(const Settings& settings) {
    const auto& audio = settings.audio;
    require_line(audio.device, 128, "dispositivo ALSA");
    validate_audio_options(audio);
    require_line(settings.name, 64, "nombre del renderer");
    if (settings.name.empty()) throw std::invalid_argument("Indica el nombre del renderer");
    if (settings.mixer) {
        require_line(settings.mixer->name, 128, "control del mixer");
        if (settings.mixer->name.empty()) throw std::invalid_argument("Indica el nombre del control");
        HardwareMixer(audio.device, settings.mixer);
    }
}

Settings load_settings(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file) {
        if (!std::filesystem::exists(path)) return {};
        throw std::runtime_error("Could not read " + path.string());
    }
    Settings result;
    std::map<std::string, std::string> fields;
    std::string line;
    while (std::getline(file, line)) {
        const auto equal = line.find('=');
        if (equal == line.npos || line.size() > 512 || fields.size() >= 9 ||
            !fields.emplace(line.substr(0, equal), line.substr(equal + 1)).second) {
            throw std::runtime_error("Invalid settings in " + path.string());
        }
    }
    if (!file.eof()) throw std::runtime_error("Could not read " + path.string());
    auto& audio = result.audio;
    for (const auto& [key, value] : fields) {
        if (key == "device") audio.device = value;
        else if (key == "name") result.name = value;
        else if (key == "dsd") audio.dsd = parse_dsd_mode(value);
        else if (key == "buffer_ms") audio.buffer_ms = parse_unsigned(value, key);
        else if (key == "period_ms") audio.period_ms = parse_unsigned(value, key);
        else if (key == "http_stall_seconds") audio.http_stall_seconds = parse_unsigned(value, key);
        else if (key == "http_retries") audio.http_retries = parse_unsigned(value, key);
        else if (key != "mixer_name" && key != "mixer_index") throw std::runtime_error("Unknown setting " + key);
    }
    const auto name = fields.find("mixer_name");
    const auto index = fields.find("mixer_index");
    if (name != fields.end() && index != fields.end()) {
        result.mixer = MixerElementId{name->second, parse_unsigned(index->second, "mixer_index")};
    } else if (name != fields.end() || index != fields.end()) {
        throw std::runtime_error("Incomplete mixer selection");
    }
    validate_settings(result);
    return result;
}

void save_settings(const std::filesystem::path& path, const Settings& settings) {
    validate_settings(settings);
    const auto& audio = settings.audio;
    auto data = "name=" + settings.name + "\ndevice=" + audio.device + "\ndsd=" + std::string(dsd_mode(audio.dsd)) +
                "\nbuffer_ms=" + std::to_string(audio.buffer_ms) +
                "\nperiod_ms=" + std::to_string(audio.period_ms) +
                "\nhttp_stall_seconds=" + std::to_string(audio.http_stall_seconds) +
                "\nhttp_retries=" + std::to_string(audio.http_retries) + "\n";
    if (settings.mixer) {
        data += "mixer_name=" + settings.mixer->name +
                "\nmixer_index=" + std::to_string(settings.mixer->index) + "\n";
    }
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
    const auto pattern = path.string() + ".XXXXXX";
    std::vector<char> temp(pattern.begin(), pattern.end());
    temp.push_back(0);
    int fd = mkstemp(temp.data());
    if (fd < 0) io_error("Creating temporary settings file");
    try {
        std::string_view remaining(data);
        while (!remaining.empty()) {
            const auto count = write(fd, remaining.data(), remaining.size());
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) io_error("Writing settings");
            if (count == 0) throw std::runtime_error("Writing settings made no progress");
            remaining.remove_prefix(static_cast<std::size_t>(count));
        }
        if (fsync(fd) < 0) io_error("Syncing settings");
        const int result = close(fd);
        fd = -1;
        if (result < 0) io_error("Closing settings");
        std::filesystem::rename(temp.data(), path);
    } catch (...) {
        if (fd >= 0) close(fd);
        unlink(temp.data());
        throw;
    }
}

} // namespace sutge
