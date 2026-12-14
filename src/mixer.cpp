#include "mixer.hpp"

#include <alsa/asoundlib.h>
#include <alsa/control.h>

#include <cmath>
#include <memory>
#include <stdexcept>
#include <utility>

namespace sutge {
namespace {

void check(int result, std::string_view operation) {
    if (result < 0) throw std::runtime_error(std::string(operation) + ": " + snd_strerror(result));
}

std::string control_device(std::string_view pcm) {
    if (!pcm.starts_with("hw:")) throw std::invalid_argument("Mixer requires an ALSA hw: playback device");
    pcm.remove_prefix(3);
    std::string_view card;
    if (pcm.find('=') == pcm.npos) {
        card = pcm.substr(0, pcm.find(','));
    } else {
        for (;;) {
            const auto comma = pcm.find(',');
            const auto field = pcm.substr(0, comma);
            if (field.starts_with("CARD=")) {
                if (!card.empty()) throw std::invalid_argument("Duplicate ALSA card");
                card = field.substr(5);
            }
            if (comma == pcm.npos) break;
            pcm.remove_prefix(comma + 1);
        }
    }
    if (card.empty() || card.find_first_not_of(
            "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_-") != card.npos) {
        throw std::invalid_argument("Use hw:CARD=<card ID>,DEV=<device number> from aplay -l");
    }
    return "hw:CARD=" + std::string(card);
}

MixerElement describe(snd_mixer_elem_t* element, MixerRange raw) {
    MixerElement description{
        {snd_mixer_selem_get_name(element), snd_mixer_selem_get_index(element)}, raw,
        std::nullopt, snd_mixer_selem_has_playback_switch(element) != 0
    };
    MixerRange db{};
    if (snd_mixer_selem_get_playback_dB_range(element, &db.minimum, &db.maximum) >= 0) {
        if (db.minimum == SND_CTL_TLV_DB_GAIN_MUTE) {
            if (snd_mixer_selem_ask_playback_vol_dB(element, raw.minimum + 1, &db.minimum) < 0) {
                return description;
            }
        }
        if (db.minimum != SND_CTL_TLV_DB_GAIN_MUTE && db.minimum <= db.maximum) description.centidb = db;
    }
    return description;
}

struct Element {
    snd_mixer_elem_t* handle;
    MixerElement description;
};

class MixerHandle {
public:
    explicit MixerHandle(const std::string& device) {
        snd_mixer_t* mixer = nullptr;
        check(snd_mixer_open(&mixer, 0), "Opening ALSA mixer");
        mixer_.reset(mixer);
        check(snd_mixer_attach(mixer, device.c_str()), "Opening ALSA control " + device);
        check(snd_mixer_selem_register(mixer, nullptr, nullptr), "Registering ALSA mixer controls");
        check(snd_mixer_load(mixer), "Loading ALSA mixer controls");
    }

    std::vector<Element> elements() const {
        std::vector<Element> result;
        for (auto* element = snd_mixer_first_elem(mixer_.get()); element;
             element = snd_mixer_elem_next(element)) {
            if (snd_mixer_elem_get_type(element) != SND_MIXER_ELEM_SIMPLE ||
                !snd_mixer_selem_is_active(element) || !snd_mixer_selem_has_playback_volume(element)) {
                continue;
            }
            MixerRange range{};
            check(snd_mixer_selem_get_playback_volume_range(element, &range.minimum, &range.maximum),
                  "Reading ALSA mixer range");
            if (range.minimum < range.maximum) result.push_back({element, describe(element, range)});
        }
        return result;
    }

    Element select(const std::optional<MixerElementId>& id) const {
        const auto controls = elements();
        if (id) {
            for (const auto& element : controls) {
                if (element.description.id == *id) return element;
            }
            throw std::runtime_error("ALSA playback volume control not found: " + id->name +
                                     "," + std::to_string(id->index));
        }
        if (controls.empty()) throw std::runtime_error("This ALSA card has no adjustable playback volume");
        if (controls.size() == 1) return controls.front();
        throw std::runtime_error("Several ALSA playback controls found; list them and select --control");
    }

private:
    std::unique_ptr<snd_mixer_t, decltype(&snd_mixer_close)> mixer_{nullptr, snd_mixer_close};
};

} // namespace

HardwareMixer::HardwareMixer(std::string_view pcm_device, std::optional<MixerElementId> element)
    : device_(control_device(pcm_device)), element_(std::move(element)) {}

std::vector<MixerElement> HardwareMixer::elements() const {
    std::lock_guard lock(mutex_);
    std::vector<MixerElement> result;
    const MixerHandle mixer(device_);
    for (auto& element : mixer.elements()) result.push_back(std::move(element.description));
    return result;
}

MixerState HardwareMixer::state() const {
    std::lock_guard lock(mutex_);
    const MixerHandle mixer(device_);
    const auto selected = mixer.select(element_);
    const auto& description = selected.description;
    auto* handle = selected.handle;
    std::optional<long> gain;
    bool same_gain = description.centidb.has_value();
    bool all_muted = true;
    long double sum = 0;
    unsigned channels = 0;
    for (int i = 0; i <= SND_MIXER_SCHN_LAST; ++i) {
        const auto channel = static_cast<snd_mixer_selem_channel_id_t>(i);
        if (!snd_mixer_selem_has_playback_channel(handle, channel)) continue;
        long raw = 0;
        check(snd_mixer_selem_get_playback_volume(handle, channel, &raw), "Reading ALSA playback volume");
        sum += static_cast<long double>(raw) - description.raw.minimum;
        if (same_gain) {
            long db = 0;
            check(snd_mixer_selem_get_playback_dB(handle, channel, &db), "Reading ALSA playback dB");
            same_gain = db != SND_CTL_TLV_DB_GAIN_MUTE && (!gain || *gain == db);
            gain = db;
        }
        if (description.mute) {
            int enabled = 0;
            check(snd_mixer_selem_get_playback_switch(handle, channel, &enabled), "Reading ALSA playback switch");
            all_muted &= !enabled;
        }
        ++channels;
    }
    if (channels == 0) throw std::runtime_error("ALSA mixer control has no playback channels");
    const auto width = static_cast<long double>(description.raw.maximum) - description.raw.minimum;
    const auto percent = static_cast<unsigned>(std::lround(100 * sum / (channels * width)));
    return {description, percent, same_gain ? gain : std::nullopt,
            description.mute ? std::optional(all_muted) : std::nullopt};
}

void HardwareMixer::set_volume(unsigned percent) {
    if (percent > 100) throw std::invalid_argument("Volume must be between 0 and 100");
    std::lock_guard lock(mutex_);
    const MixerHandle mixer(device_);
    const auto selected = mixer.select(element_);
    const auto [low, high] = selected.description.raw;
    const auto width = static_cast<long double>(high) - low;
    const auto raw = std::lround(low + width * percent / 100);
    check(snd_mixer_selem_set_playback_volume_all(selected.handle, raw), "Setting ALSA playback volume");
}

void HardwareMixer::set_centidb(long centidb) {
    std::lock_guard lock(mutex_);
    const MixerHandle mixer(device_);
    const auto selected = mixer.select(element_);
    const auto range = selected.description.centidb;
    if (!range) throw std::runtime_error("This ALSA control has no dB scale");
    if (centidb < range->minimum || centidb > range->maximum) {
        throw std::invalid_argument("Gain is outside the ALSA control's dB range");
    }
    check(snd_mixer_selem_set_playback_dB_all(selected.handle, centidb, 0), "Setting ALSA playback dB");
}

void HardwareMixer::set_mute(bool muted) {
    std::lock_guard lock(mutex_);
    const MixerHandle mixer(device_);
    const auto selected = mixer.select(element_);
    if (!selected.description.mute) throw std::runtime_error("This ALSA control has no playback mute switch");
    check(snd_mixer_selem_set_playback_switch_all(selected.handle, !muted), "Setting ALSA playback switch");
}

} // namespace sutge
