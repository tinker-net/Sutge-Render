#pragma once

#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sutge {

struct MixerElementId {
    std::string name;
    unsigned index = 0;

    bool operator==(const MixerElementId&) const = default;
};

struct MixerRange {
    long minimum;
    long maximum;
};

struct MixerElement {
    MixerElementId id;
    MixerRange raw;
    std::optional<MixerRange> centidb;
    bool mute = false;
};

struct MixerState {
    MixerElement element;
    unsigned percent;
    // Unavailable when the card has no dB scale, the channels differ, or gain is -∞.
    std::optional<long> centidb;
    std::optional<bool> muted;
};

class HardwareMixer {
public:
    // The PCM selector also fixes the ALSA control card. Only the card
    // component is used for control operations; the PCM is never opened here.
    explicit HardwareMixer(std::string_view pcm_device,
                           std::optional<MixerElementId> element = std::nullopt);

    std::vector<MixerElement> elements() const;
    MixerState state() const;
    void set_volume(unsigned percent);
    void set_centidb(long centidb);
    void set_mute(bool muted);

private:
    std::string device_;
    std::optional<MixerElementId> element_;
    mutable std::mutex mutex_;
};

} // namespace sutge
