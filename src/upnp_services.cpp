#include "upnp.hpp"

#include <ixml.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <memory>
#include <map>
#include <optional>
#include <sstream>

namespace sutge::upnp {
namespace {

constexpr Argument instance{"InstanceID", "A_ARG_TYPE_InstanceID"};
constexpr Argument channel{"Channel", "A_ARG_TYPE_Channel"};
constexpr Argument connection{"ConnectionID", "A_ARG_TYPE_ConnectionID"};
constexpr auto normal_play_mode = "NORMAL";

const Action transport[] = {
    {"SetAVTransportURI", {instance, {"CurrentURI", "AVTransportURI"}, {"CurrentURIMetaData", "AVTransportURIMetaData"}}, {}},
    {"SetNextAVTransportURI", {instance, {"NextURI", "NextAVTransportURI"}, {"NextURIMetaData", "NextAVTransportURIMetaData"}}, {}},
    {"Play", {instance, {"Speed", "TransportPlaySpeed"}}, {}},
    {"Pause", {instance}, {}},
    {"Seek", {instance, {"Unit", "A_ARG_TYPE_SeekMode"}, {"Target", "A_ARG_TYPE_SeekTarget"}}, {}},
    {"Next", {instance}, {}},
    {"Previous", {instance}, {}},
    {"Stop", {instance}, {}},
    {"GetTransportInfo", {instance}, {{"CurrentTransportState", "TransportState"},
        {"CurrentTransportStatus", "TransportStatus"}, {"CurrentSpeed", "TransportPlaySpeed"}}},
    {"GetPositionInfo", {instance}, {{"Track", "CurrentTrack"}, {"TrackDuration", "CurrentTrackDuration"},
        {"TrackMetaData", "CurrentTrackMetaData"}, {"TrackURI", "CurrentTrackURI"}, {"RelTime", "RelativeTimePosition"},
        {"AbsTime", "AbsoluteTimePosition"}, {"RelCount", "RelativeCounterPosition"}, {"AbsCount", "AbsoluteCounterPosition"}}},
    {"GetMediaInfo", {instance}, {{"NrTracks", "NumberOfTracks"}, {"MediaDuration", "CurrentMediaDuration"},
        {"CurrentURI", "AVTransportURI"}, {"CurrentURIMetaData", "AVTransportURIMetaData"},
        {"NextURI", "NextAVTransportURI"}, {"NextURIMetaData", "NextAVTransportURIMetaData"},
        {"PlayMedium", "PlaybackStorageMedium"}, {"RecordMedium", "RecordStorageMedium"}, {"WriteStatus", "RecordMediumWriteStatus"}}},
    {"GetTransportSettings", {instance}, {{"PlayMode", "CurrentPlayMode"}, {"RecQualityMode", "CurrentRecordQualityMode"}}},
    {"GetDeviceCapabilities", {instance}, {{"PlayMedia", "PossiblePlaybackStorageMedia"},
        {"RecMedia", "PossibleRecordStorageMedia"}, {"RecQualityModes", "PossibleRecordQualityModes"}}},
    {"GetCurrentTransportActions", {instance}, {{"Actions", "CurrentTransportActions"}}},
    {"SetPlayMode", {instance, {"NewPlayMode", "CurrentPlayMode"}}, {}}
};

const Action rendering[] = {
    {"ListPresets", {instance}, {{"CurrentPresetNameList", "PresetNameList"}}},
    {"SelectPreset", {instance, {"PresetName", "A_ARG_TYPE_PresetName"}}, {}},
    {"GetVolume", {instance, channel}, {{"CurrentVolume", "Volume"}}},
    {"SetVolume", {instance, channel, {"DesiredVolume", "Volume"}}, {}},
    {"GetVolumeDB", {instance, channel}, {{"CurrentVolume", "VolumeDB"}}},
    {"SetVolumeDB", {instance, channel, {"DesiredVolume", "VolumeDB"}}, {}},
    {"GetVolumeDBRange", {instance, channel}, {{"MinValue", "VolumeDB"}, {"MaxValue", "VolumeDB"}}},
    {"GetMute", {instance, channel}, {{"CurrentMute", "Mute"}}},
    {"SetMute", {instance, channel, {"DesiredMute", "Mute"}}, {}}
};

const Action connections[] = {
    {"GetProtocolInfo", {}, {{"Source", "SourceProtocolInfo"}, {"Sink", "SinkProtocolInfo"}}},
    {"GetCurrentConnectionIDs", {}, {{"ConnectionIDs", "CurrentConnectionIDs"}}},
    {"GetCurrentConnectionInfo", {connection}, {{"RcsID", "A_ARG_TYPE_RcsID"}, {"AVTransportID", "A_ARG_TYPE_AVTransportID"},
        {"ProtocolInfo", "A_ARG_TYPE_ProtocolInfo"}, {"PeerConnectionManager", "A_ARG_TYPE_ConnectionManager"},
        {"PeerConnectionID", "A_ARG_TYPE_ConnectionID"}, {"Direction", "A_ARG_TYPE_Direction"}, {"Status", "A_ARG_TYPE_ConnectionStatus"}}}
};

std::string_view service_name(Service service) {
    switch (service) {
    case Service::transport: return "AVTransport";
    case Service::rendering: return "RenderingControl";
    case Service::connection: return "ConnectionManager";
    }
    throw std::invalid_argument("Unknown UPnP service");
}

std::string_view type(std::string_view name) {
    if (name == instance.variable || name == "CurrentTrack" || name == "NumberOfTracks") return "ui4";
    if (name == "Volume") return "ui2";
    if (name == "VolumeDB") return "i2";
    if (name == "Mute") return "boolean";
    if (name == connection.variable || name == "A_ARG_TYPE_RcsID" || name == "A_ARG_TYPE_AVTransportID" ||
        name == "RelativeCounterPosition" || name == "AbsoluteCounterPosition") return "i4";
    if (name.ends_with("URI")) return "uri";
    return "string";
}

std::string constraints(std::string_view name) {
    if (name == "Volume") {
        return "<allowedValueRange><minimum>0</minimum><maximum>100</maximum><step>1</step></allowedValueRange>";
    }
    const auto list = [](std::initializer_list<std::string_view> values) {
        std::string result = "<allowedValueList>";
        for (auto value : values) result += "<allowedValue>" + std::string(value) + "</allowedValue>";
        return result + "</allowedValueList>";
    };
    if (name == channel.variable) return list({"Master"});
    if (name == "CurrentPlayMode") return list({normal_play_mode});
    if (name == "TransportPlaySpeed") return list({"1"});
    if (name == "A_ARG_TYPE_SeekMode") return list({"REL_TIME", "ABS_TIME"});
    if (name == "TransportState") return list({"STOPPED", "PLAYING", "PAUSED_PLAYBACK", "TRANSITIONING", "NO_MEDIA_PRESENT"});
    if (name == "TransportStatus") return list({"OK", "ERROR_OCCURRED"});
    if (name == "A_ARG_TYPE_Direction") return list({"Input"});
    return {};
}

const std::string& value(const Values& input, std::string_view name) {
    const auto found = std::ranges::find(input, name, &Values::value_type::first);
    if (found == input.end()) throw Fault(402, "Invalid Args");
    return found->second;
}

int integer(const std::string& text) {
    int value;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end) throw Fault(402, "Invalid Args");
    return value;
}

std::string time_string(std::int64_t microseconds, bool fraction = false) {
    if (microseconds < 0) return "NOT_IMPLEMENTED";
    const auto seconds = microseconds / 1000000;
    std::ostringstream result;
    result << std::setfill('0') << std::setw(2) << seconds / 3600 << ':' << std::setw(2) << seconds / 60 % 60
           << ':' << std::setw(2) << seconds % 60;
    if (fraction) result << '.' << std::setw(3) << microseconds / 1000 % 1000;
    return result.str();
}

std::int64_t seek_time(std::string_view text) {
    const auto first = text.find(':');
    const auto second = first == text.npos ? text.npos : text.find(':', first + 1);
    if (first == text.npos || second != first + 3 || text.size() < second + 3) {
        throw Fault(711, "Illegal seek target");
    }
    const int hours = integer(std::string(text.substr(0, first)));
    const int minutes = integer(std::string(text.substr(first + 1, 2)));
    const int seconds = integer(std::string(text.substr(second + 1, 2)));
    if (hours < 0 || hours > 999999 || minutes < 0 || minutes > 59 || seconds < 0 || seconds > 59) {
        throw Fault(711, "Illegal seek target");
    }
    auto rest = text.substr(second + 3);
    std::int64_t fraction = 0;
    if (!rest.empty()) {
        if (rest.front() != '.' || rest.size() == 1) throw Fault(711, "Illegal seek target");
        rest.remove_prefix(1);
        std::int64_t scale = 100000;
        for (auto digit : rest) {
            if (digit < '0' || digit > '9') throw Fault(711, "Illegal seek target");
            fraction += (digit - '0') * scale;
            scale /= 10;
        }
    }
    return (std::int64_t(hours) * 3600 + minutes * 60 + seconds) * 1000000 + fraction;
}

std::string_view transport_state(State state) {
    switch (state) {
    case State::empty: return "NO_MEDIA_PRESENT";
    case State::stopped:
    case State::failed: return "STOPPED";
    case State::buffering: return "TRANSITIONING";
    case State::playing: return "PLAYING";
    case State::paused: return "PAUSED_PLAYBACK";
    }
    return "STOPPED";
}

std::string_view transport_status(State state) {
    return state == State::failed ? "ERROR_OCCURRED" : "OK";
}

bool live_metadata(const std::string& metadata) {
    if (metadata.empty() || metadata.size() > 128 * 1024) return false;
    std::unique_ptr<IXML_Document, decltype(&ixmlDocument_free)> document(
        ixmlParseBuffer(metadata.c_str()), ixmlDocument_free);
    if (!document) return false;
    std::unique_ptr<IXML_NodeList, decltype(&ixmlNodeList_free)> entries(
        ixmlDocument_getElementsByTagNameNS(document.get(), "urn:schemas-upnp-org:metadata-1-0/upnp/", "class"),
        ixmlNodeList_free);
    if (!entries) return false;
    for (unsigned i = 0; i < ixmlNodeList_length(entries.get()); ++i) {
        const auto* node = ixmlNode_getFirstChild(ixmlNodeList_item(entries.get(), i));
        if (node) {
            const auto* name = ixmlNode_getNodeValue(const_cast<IXML_Node*>(node));
            const std::string_view category = name ? name : "";
            if (category == "object.item.audioItem.audioBroadcast" ||
                category.starts_with("object.item.audioItem.audioBroadcast.")) return true;
        }
    }
    return false;
}

std::string available_actions(const RendererStatus& current) {
    if (current.current.uri.empty()) return "";
    std::string result;
    if (current.state == State::playing) result = current.progress.output.can_pause ? "Stop,Pause" : "Stop";
    else if (current.state == State::buffering) result = "Stop";
    else if (current.state == State::paused) result = "Play,Stop";
    else result = "Play";
    if (!current.current.live) result += ",Seek";
    if (!current.next.uri.empty()) result += ",Next";
    if (current.has_previous) result += ",Previous";
    return result;
}

std::string sink(Renderer& renderer) {
    std::string result = "http-get:*:audio/wav:*,http-get:*:audio/x-wav:*,http-get:*:audio/flac:*";
    if (renderer.settings().audio.dsd != DsdOutput::disabled) result += ",http-get:*:audio/dff:*";
    return result;
}

Values av_transport(Renderer& renderer, std::string_view action, const Values& input) {
    if (action == "SetAVTransportURI" || action == "SetNextAVTransportURI") {
        try {
            const bool current = action == "SetAVTransportURI";
            const auto& meta = value(input, current ? "CurrentURIMetaData" : "NextURIMetaData");
            Media media{value(input, current ? "CurrentURI" : "NextURI"), meta, live_metadata(meta)};
            if (current) renderer.load(std::move(media));
            else renderer.queue(std::move(media));
        } catch (const std::invalid_argument&) {
            throw Fault(714, "Illegal MIME-type or URI");
        }
        return {};
    }
    if (action == "Play") {
        if (value(input, "Speed") != "1") throw Fault(717, "Play speed not supported");
        if (!renderer.play()) throw Fault(701, "Transition not available");
        return {};
    }
    if (action == "Stop") {
        renderer.stop();
        return {};
    }
    if (action == "Pause") {
        if (!renderer.pause()) throw Fault(701, "Transition not available");
        return {};
    }
    if (action == "Seek") {
        const auto& unit = value(input, "Unit");
        if (unit != "REL_TIME" && unit != "ABS_TIME") throw Fault(710, "Seek mode not supported");
        switch (renderer.seek(seek_time(value(input, "Target")))) {
        case SeekResult::accepted: return {};
        case SeekResult::no_track: throw Fault(701, "Transition not available");
        case SeekResult::unsupported: throw Fault(710, "Seek mode not supported for this resource");
        case SeekResult::out_of_range: throw Fault(711, "Illegal seek target");
        }
    }
    if (action == "Next" || action == "Previous") {
        if (!renderer.skip(action == "Previous")) throw Fault(711, "Illegal seek target");
        return {};
    }
    if (action == "SetPlayMode") {
        if (value(input, "NewPlayMode") != normal_play_mode) throw Fault(712, "Play mode not supported");
        return {};
    }
    const auto state = renderer.status();
    const auto duration = time_string(state.progress.duration_us);
    const auto position = time_string(state.progress.elapsed_us, true);
    const auto loaded = state.current.uri.empty() ? "0" : "1";
    if (action == "GetTransportInfo") return {{"CurrentTransportState", std::string(transport_state(state.state))},
        {"CurrentTransportStatus", std::string(transport_status(state.state))}, {"CurrentSpeed", "1"}};
    if (action == "GetTransportSettings") return {{"PlayMode", normal_play_mode}, {"RecQualityMode", "NOT_IMPLEMENTED"}};
    if (action == "GetDeviceCapabilities") return {{"PlayMedia", "NETWORK"},
        {"RecMedia", "NOT_IMPLEMENTED"}, {"RecQualityModes", "NOT_IMPLEMENTED"}};
    if (action == "GetCurrentTransportActions") return {{"Actions", available_actions(state)}};
    if (action == "GetPositionInfo") return {{"Track", loaded}, {"TrackDuration", duration},
        {"TrackMetaData", state.current.metadata}, {"TrackURI", state.current.uri}, {"RelTime", position},
        {"AbsTime", position}, {"RelCount", "2147483647"}, {"AbsCount", "2147483647"}};
    return {{"NrTracks", loaded}, {"MediaDuration", duration}, {"CurrentURI", state.current.uri},
        {"CurrentURIMetaData", state.current.metadata}, {"NextURI", state.next.uri}, {"NextURIMetaData", state.next.metadata},
        {"PlayMedium", state.current.uri.empty() ? "NONE" : "NETWORK"}, {"RecordMedium", "NOT_IMPLEMENTED"},
        {"WriteStatus", "NOT_IMPLEMENTED"}};
}

std::optional<MixerState> mixer_state(const Settings& settings) {
    if (settings.audio.device.empty()) return std::nullopt;
    try {
        return HardwareMixer(settings.audio.device, settings.mixer).state();
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::string wire_db(long centidb) {
    return std::to_string(std::clamp(std::lround(centidb * 256.0 / 100.0), -32768l, 32767l));
}

Values rendering_control(Renderer& renderer, std::string_view action, const Values& input) {
    if (action == "ListPresets") return {{"CurrentPresetNameList", "FactoryDefaults"}};
    if (action == "SelectPreset") {
        if (value(input, "PresetName") != "FactoryDefaults") throw Fault(701, "Invalid preset name");
        // The renderer owns no signal transform. An external DAC's gain and
        // mute are user controls, and remain independent of renderer presets.
        return {};
    }
    if (value(input, "Channel") != "Master") throw Fault(402, "Invalid Args");
    const auto settings = renderer.control_settings();
    const auto state = mixer_state(settings);
    if (action == "GetVolume") return {{"CurrentVolume", state ? std::to_string(state->percent) : "100"}};
    if (action == "GetMute") return {{"CurrentMute", state && state->muted.value_or(false) ? "1" : "0"}};
    if (!state) throw Fault(501, "Hardware volume unavailable");
    HardwareMixer mixer(settings.audio.device, settings.mixer);
    if (action == "SetVolume") {
        const auto percent = integer(value(input, "DesiredVolume"));
        if (percent < 0 || percent > 100) throw Fault(402, "Invalid Args");
        mixer.set_volume(percent);
    } else if (action == "SetMute") {
        const auto mute = value(input, "DesiredMute");
        if (mute != "0" && mute != "1" && mute != "true" && mute != "false") throw Fault(402, "Invalid Args");
        mixer.set_mute(mute == "1" || mute == "true");
    } else {
        const auto range = state->element.centidb;
        if (!range) throw Fault(501, "Hardware dB scale unavailable");
        if (action == "GetVolumeDBRange") return {{"MinValue", wire_db(range->minimum)}, {"MaxValue", wire_db(range->maximum)}};
        if (action == "GetVolumeDB") {
            if (!state->centidb) throw Fault(501, "Current hardware gain unavailable");
            return {{"CurrentVolume", wire_db(*state->centidb)}};
        }
        const auto desired = integer(value(input, "DesiredVolume"));
        if (desired < -32768 || desired > 32767) throw Fault(402, "Invalid Args");
        mixer.set_centidb(std::lround(desired * 100.0 / 256.0));
    }
    return {};
}

std::string property(std::string_view name, std::string_view value) {
    return "<e:property><" + std::string(name) + '>' + escape(value) + "</" + std::string(name) + "></e:property>";
}

std::string variable(std::string_view name, std::string_view value, bool master = false) {
    return "<" + std::string(name) + " val=\"" + escape(value) + (master ? "\" channel=\"Master\"/>" : "\"/>");
}

} // namespace

std::span<const Action> actions(Service service) {
    if (service == Service::transport) return transport;
    if (service == Service::rendering) return rendering;
    return connections;
}

std::string service_type(Service service) {
    return "urn:schemas-upnp-org:service:" + std::string(service_name(service)) + ":1";
}

std::string service_id(Service service) {
    return "urn:upnp-org:serviceId:" + std::string(service_name(service));
}

std::string escape(std::string_view text) {
    std::string escaped;
    for (auto ch : text) {
        switch (ch) {
        case '<': escaped += "&lt;"; break;
        case '>': escaped += "&gt;"; break;
        case '&': escaped += "&amp;"; break;
        case '"': escaped += "&quot;"; break;
        case '\'': escaped += "&apos;"; break;
        default: escaped += ch;
        }
    }
    return escaped;
}

std::string description(std::string_view name, std::string_view udn) {
    std::string xml = "<?xml version=\"1.0\"?><root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
        "<specVersion><major>1</major><minor>0</minor></specVersion><device>"
        "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType><friendlyName>" + escape(name) +
        "</friendlyName><manufacturer>Sutge</manufacturer><modelName>Sutge-Render</modelName><UDN>" + escape(udn) +
        "</UDN><serviceList>";
    for (auto service : services) {
        const auto name = std::string(service_name(service));
        xml += "<service><serviceType>" + service_type(service) + "</serviceType><serviceId>" + service_id(service) +
               "</serviceId><SCPDURL>/" + name + ".xml</SCPDURL><controlURL>/" + name +
               "/control</controlURL><eventSubURL>/" + name + "/event</eventSubURL></service>";
    }
    return xml + "</serviceList></device></root>";
}

std::string scpd(Service service) {
    std::map<std::string_view, bool> variables;
    if (service == Service::connection) {
        variables.emplace("SourceProtocolInfo", true);
        variables.emplace("SinkProtocolInfo", true);
        variables.emplace("CurrentConnectionIDs", true);
    } else variables.emplace("LastChange", true);
    std::string xml = "<?xml version=\"1.0\"?><scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
                      "<specVersion><major>1</major><minor>0</minor></specVersion><actionList>";
    for (const auto& action : actions(service)) {
        xml += "<action><name>" + std::string(action.name) + "</name>";
        if (!action.inputs.empty() || !action.outputs.empty()) {
            xml += "<argumentList>";
            const auto add = [&](const std::vector<Argument>& arguments, const char* direction) {
                for (const auto& argument : arguments) {
                    variables.try_emplace(argument.variable, false);
                    xml += "<argument><name>" + std::string(argument.name) + "</name><direction>" + direction +
                           "</direction><relatedStateVariable>" + std::string(argument.variable) + "</relatedStateVariable></argument>";
                }
            };
            add(action.inputs, "in");
            add(action.outputs, "out");
            xml += "</argumentList>";
        }
        xml += "</action>";
    }
    xml += "</actionList><serviceStateTable>";
    for (auto [name, evented] : variables) {
        xml += std::string("<stateVariable sendEvents=\"") + (evented ? "yes" : "no") + "\"><name>" +
               std::string(name) + "</name><dataType>" + std::string(type(name)) + "</dataType>" +
               constraints(name) + "</stateVariable>";
    }
    return xml + "</serviceStateTable></scpd>";
}

Values dispatch(Renderer& renderer, Service service, std::string_view action, const Values& input) {
    const auto supported = actions(service);
    const auto found = std::ranges::find(supported, action, &Action::name);
    if (found == supported.end()) throw Fault(401, "Invalid Action");
    if (found->inputs.size() != input.size()) throw Fault(402, "Invalid Args");
    for (const auto& arg : found->inputs) value(input, arg.name);
    if (service != Service::connection && integer(value(input, "InstanceID")) != 0) {
        if (service == Service::rendering) throw Fault(702, "Invalid InstanceID");
        throw Fault(718, "Invalid InstanceID");
    }
    if (service == Service::transport) return av_transport(renderer, action, input);
    if (service == Service::rendering) return rendering_control(renderer, action, input);
    if (action == "GetProtocolInfo") return {{"Source", ""}, {"Sink", sink(renderer)}};
    if (action == "GetCurrentConnectionIDs") return {{"ConnectionIDs", "0"}};
    if (integer(value(input, "ConnectionID")) != 0) throw Fault(706, "Invalid connection reference");
    return {{"RcsID", "0"}, {"AVTransportID", "0"}, {"ProtocolInfo", ""}, {"PeerConnectionManager", ""},
            {"PeerConnectionID", "-1"}, {"Direction", "Input"}, {"Status", "OK"}};
}

std::string event(Renderer& renderer, Service service) {
    const std::string start = "<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">";
    const std::string end = "</e:propertyset>";
    if (service == Service::connection) {
        return start + property("SourceProtocolInfo", "") + property("SinkProtocolInfo", sink(renderer)) +
               property("CurrentConnectionIDs", "0") + end;
    }
    std::string change;
    if (service == Service::transport) {
        const auto status = renderer.status();
        change = "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/AVT/\"><InstanceID val=\"0\">" +
                 variable("TransportState", transport_state(status.state)) +
                 variable("TransportStatus", transport_status(status.state)) +
                 variable("CurrentTransportActions", available_actions(status)) +
                 variable("AVTransportURI", status.current.uri) + variable("AVTransportURIMetaData", status.current.metadata) +
                 variable("CurrentTrackURI", status.current.uri) + variable("CurrentTrackMetaData", status.current.metadata) +
                 variable("CurrentPlayMode", normal_play_mode) +
                 variable("CurrentTrack", status.current.uri.empty() ? "0" : "1") +
                 variable("NumberOfTracks", status.current.uri.empty() ? "0" : "1") +
                 variable("CurrentTrackDuration", time_string(status.progress.duration_us)) +
                 variable("CurrentMediaDuration", time_string(status.progress.duration_us)) +
                 variable("NextAVTransportURI", status.next.uri) +
                 variable("NextAVTransportURIMetaData", status.next.metadata);
    } else {
        const auto state = mixer_state(renderer.control_settings());
        change = "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/RCS/\"><InstanceID val=\"0\">" +
                 variable("Volume", state ? std::to_string(state->percent) : "100", true) +
                 variable("Mute", state && state->muted.value_or(false) ? "1" : "0", true) +
                 variable("PresetNameList", "FactoryDefaults");
        if (state && state->centidb) change += variable("VolumeDB", wire_db(*state->centidb), true);
    }
    return start + property("LastChange", change + "</InstanceID></Event>") + end;
}

} // namespace sutge::upnp
