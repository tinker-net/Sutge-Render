#include <alsa/asoundlib.h>
#include <alsa/control_external.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <memory>
#include <string_view>

namespace {

constexpr std::array names{"USB Output Playback Volume", "USB Output Playback Switch",
                           "Line Out  Playback Volume"};
constexpr unsigned db_scale[] = {SND_CTL_TLVT_DB_SCALE, 8, static_cast<unsigned>(-6000), 100};
std::array<std::array<long, 2>, names.size()> values{{{42, 42}, {1, 1}, {30, 30}}};

struct Card {
    snd_ctl_ext_t control{};
    unsigned count = 2;
};

Card& card(snd_ctl_ext_t* control) { return *static_cast<Card*>(control->private_data); }

const auto callbacks = [] {
    snd_ctl_ext_callback_t table{};
    table.close = [](snd_ctl_ext_t* ext) { delete &card(ext); };
    table.elem_count = [](snd_ctl_ext_t* ext) { return static_cast<int>(card(ext).count); };
    table.elem_list = [](snd_ctl_ext_t*, unsigned offset, snd_ctl_elem_id_t* id) {
        snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
        snd_ctl_elem_id_set_name(id, names.at(offset));
        return 0;
    };
    table.find_elem = [](snd_ctl_ext_t* ext, const snd_ctl_elem_id_t* id) -> snd_ctl_ext_key_t {
        for (unsigned index = 0; index < card(ext).count; ++index) {
            if (std::string_view(snd_ctl_elem_id_get_name(id)) == names[index]) return index;
        }
        return SND_CTL_EXT_KEY_NOT_FOUND;
    };
    table.get_attribute = [](snd_ctl_ext_t*, snd_ctl_ext_key_t key, int* type, unsigned* access, unsigned* count) {
        *type = key == 1 ? SND_CTL_ELEM_TYPE_BOOLEAN : SND_CTL_ELEM_TYPE_INTEGER;
        *access = SND_CTL_EXT_ACCESS_READWRITE;
        if (key == 0) *access |= SND_CTL_EXT_ACCESS_TLV_READ;
        *count = 2;
        return 0;
    };
    table.get_integer_info = [](snd_ctl_ext_t*, snd_ctl_ext_key_t key, long* min, long* max, long* step) {
        *min = key == 2 ? 10 : 0;
        *max = key == 1 ? 1 : 60;
        *step = 1;
        return 0;
    };
    table.read_integer = [](snd_ctl_ext_t*, snd_ctl_ext_key_t key, long* out) {
        const auto& data = values.at(key);
        out[0] = data[0];
        out[1] = data[1];
        return 0;
    };
    table.write_integer = [](snd_ctl_ext_t*, snd_ctl_ext_key_t key, long* in) {
        auto& data = values.at(key);
        const bool changed = data[0] != in[0] || data[1] != in[1];
        data = {in[0], in[1]};
        return static_cast<int>(changed);
    };
    return table;
}();

} // namespace

extern "C" {

SND_CTL_PLUGIN_DEFINE_FUNC(sutge_test) {
    (void)root;
    snd_config_t* option = nullptr;
    const char* profile = nullptr;
    if (snd_config_search(conf, "card", &option) < 0 || snd_config_get_string(option, &profile) < 0) {
        return -EINVAL;
    }

    auto state = std::make_unique<Card>();
    const std::string_view requested(profile);
    if (requested == "MULTI") state->count = 3;
    if (requested == "ABSENT") state->count = 0;
    auto& control = state->control;
    control.version = SND_CTL_EXT_VERSION;
    std::strcpy(control.id, "SUTGE");
    std::strcpy(control.driver, "sutge-test");
    std::strcpy(control.name, "Sutge test");
    std::strcpy(control.longname, "Sutge ALSA mixer test fixture");
    std::strcpy(control.mixername, "Sutge test");
    control.poll_fd = -1;
    control.callback = &callbacks;
    control.private_data = state.get();
    control.tlv.p = db_scale;
    const auto ret = snd_ctl_ext_create(&control, name, mode);
    if (ret < 0) return ret;
    *handlep = control.handle;
    state.release();
    return 0;
}

SND_CTL_PLUGIN_SYMBOL(sutge_test)

} // extern "C"
