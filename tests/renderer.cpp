#include "upnp.hpp"
#include "server.hpp"

#include <UpnpEvent.h>
#include <upnp.h>
#include <curl/curl.h>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>

using namespace sutge;
using namespace sutge::upnp;
using namespace std::chrono_literals;

namespace {

std::string value(const Values& output, std::string_view key) {
    for (const auto& [name, text] : output) if (name == key) return text;
    return {};
}

template <typename F>
void fault(int code, F call) {
    try {
        call();
    } catch (const Fault& error) {
        check(error.code == code);
        return;
    }
    check(false);
}

std::string wave() {
    constexpr unsigned size = 48000 * 4 / 4;
    std::string content = "RIFF";
    const auto word = [&](unsigned value, unsigned bytes) {
        for (unsigned offset = 0; offset < bytes; ++offset) content += static_cast<char>(value >> (offset * 8));
    };
    word(size + 36, 4);
    content += "WAVEfmt ";
    word(16, 4);
    word(1, 2);
    word(2, 2);
    word(48000, 4);
    word(192000, 4);
    word(4, 2);
    word(16, 2);
    content += "data";
    word(size, 4);
    for (unsigned i = 0; i < size; ++i) content += static_cast<char>(i * 13);
    return content;
}

void test_output(const std::filesystem::path& directory) {
    const auto capture = directory / "capture.raw";
    const auto card = directory / "alsa.conf";
    std::ofstream(card) <<
        "pcm.hw { @args [ CARD DEV ] @args.CARD { type string } @args.DEV { type integer }\n"
        " type file slave.pcm { type null } format raw file \"" << capture.string() << "\" }\n";
    check(setenv("ALSA_CONFIG_PATH", card.c_str(), 1) == 0);
}

void controls(const std::filesystem::path& directory) {
    test_output(directory);
    const auto config = directory / "settings.conf";
    const auto capture = directory / "capture.raw";
    Settings settings;
    settings.audio.device = "hw:CARD=TEST,DEV=0";
    settings.name = "Sala & DAC";
    save_settings(config, settings);
    Renderer renderer(config);
    const auto call = [&](std::string_view action, Values args = {}) {
        args.emplace_back("InstanceID", "0");
        return dispatch(renderer, Service::transport, action, args);
    };
    check(value(call("GetTransportInfo"), "CurrentTransportState") == "NO_MEDIA_PRESENT");
    fault(701, [&] { call("Play", {{"Speed", "1"}}); });
    fault(701, [&] { call("Pause"); });
    fault(718, [&] { dispatch(renderer, Service::transport, "Stop", {{"InstanceID", "1"}}); });
    fault(402, [&] { call("SetPlayMode", {{"Unrelated", "NORMAL"}}); });
    fault(712, [&] { call("SetPlayMode", {{"NewPlayMode", "SHUFFLE"}}); });
    call("SetPlayMode", {{"NewPlayMode", "NORMAL"}});
    check(value(dispatch(renderer, Service::rendering, "ListPresets", {{"InstanceID", "0"}}),
                "CurrentPresetNameList") == "FactoryDefaults");
    check(description(settings.name, "uuid:example").find("Sala &amp; DAC") != std::string::npos);

    const auto sink = [&] { return value(dispatch(renderer, Service::connection, "GetProtocolInfo", {}), "Sink"); };
    check(sink().find("audio/wav") != std::string::npos && sink().find("audio/dff") == std::string::npos);
    for (const auto mode : {DsdOutput::native, DsdOutput::dop}) {
        settings.audio.dsd = mode;
        save_settings(config, settings);
        check(sink().find("http-get:*:audio/dff:*") != std::string::npos);
        check(event(renderer, Service::connection).find("http-get:*:audio/dff:*") != std::string::npos);
    }
    settings.audio.dsd = DsdOutput::disabled;
    save_settings(config, settings);
    check(sink().find("audio/dff") == std::string::npos);
    check(value(dispatch(renderer, Service::rendering, "GetVolume",
                         {{"InstanceID", "0"}, {"Channel", "Master"}}), "CurrentVolume") == "100");
    fault(501, [&] { dispatch(renderer, Service::rendering, "SetVolume",
                               {{"InstanceID", "0"}, {"Channel", "Master"}, {"DesiredVolume", "30"}}); });

    const auto fixture = wave();
    HttpServer http([&](int client, const std::string& request) {
        if (request.starts_with("GET /pending.wav ")) std::this_thread::sleep_for(250ms);
        HttpServer::ok(client, fixture);
    });
    const auto uri = http.base() + "/test.wav";
    call("SetAVTransportURI", {{"CurrentURI", uri}, {"CurrentURIMetaData", "<title>A &amp; B</title>"}});
    check(event(renderer, Service::transport).find("A &amp;amp;amp; B") != std::string::npos);
    call("SetNextAVTransportURI", {{"NextURI", http.base() + "/next.wav"}, {"NextURIMetaData", "queued"}});
    check(value(call("GetMediaInfo"), "NextURIMetaData") == "queued");
    call("Next");
    check(value(call("GetMediaInfo"), "CurrentURIMetaData") == "queued");
    call("Previous");
    check(value(call("GetMediaInfo"), "CurrentURI") == uri);
    call("SetNextAVTransportURI", {{"NextURI", ""}, {"NextURIMetaData", ""}});
    fault(710, [&] { call("Seek", {{"Unit", "TRACK_NR"}, {"Target", "1"}}); });
    fault(711, [&] { call("Seek", {{"Unit", "REL_TIME"}, {"Target", "00:00:60"}}); });
    call("Seek", {{"Unit", "REL_TIME"}, {"Target", "00:00:00.125"}});
    check(value(call("GetPositionInfo"), "RelTime") == "00:00:00.125");
    call("Play", {{"Speed", "1"}});
    for (unsigned i = 0; i < 100 && renderer.status().state != State::stopped &&
         renderer.status().state != State::failed; ++i) std::this_thread::sleep_for(15ms);
    const auto status = renderer.status();
    if (!status.error.empty()) std::cerr << status.error << '\n';
    check(status.state == State::stopped);
    check(status.progress.output.rate == 48000 && status.progress.output.format == "S16_LE");
    check(status.progress.output.buffer_frames >= status.progress.output.period_frames);
    check(status.progress.elapsed_us == 250000);
    check(std::filesystem::file_size(capture) == (fixture.size() - 44) / 2);
    call("Stop");
    call("Stop");
    call("SetAVTransportURI", {{"CurrentURI", http.base() + "/pending.wav"}, {"CurrentURIMetaData", "old"}});
    call("Play", {{"Speed", "1"}});
    call("Stop");
    call("SetNextAVTransportURI", {{"NextURI", ""}, {"NextURIMetaData", ""}});
    call("SetAVTransportURI", {{"CurrentURI", ""}, {"CurrentURIMetaData", ""}});
    check(value(call("GetTransportInfo"), "CurrentTransportState") == "NO_MEDIA_PRESENT");
    call("SetAVTransportURI", {{"CurrentURI", uri}, {"CurrentURIMetaData", "replacement"}});
    call("Play", {{"Speed", "1"}});
    for (unsigned i = 0; i < 100 && renderer.status().state != State::stopped &&
         renderer.status().state != State::failed; ++i) std::this_thread::sleep_for(15ms);
    const auto replacement = renderer.status();
    check(replacement.state == State::stopped && replacement.current.uri == uri &&
          replacement.current.metadata == "replacement" && replacement.progress.elapsed_us == 250000);
}

std::string request(const std::string& url, const std::string& soap = {}, const std::string& action = {}) {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    auto* handle = curl.get();
    check(handle);
    std::string output;
    curl_easy_setopt(handle, CURLOPT_NOPROXY, "*");
    curl_easy_setopt(handle, CURLOPT_TIMEOUT, 4L);
    curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &output);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, +[](char* in, std::size_t z, std::size_t n, void* out) {
        static_cast<std::string*>(out)->append(in, z * n);
        return z * n;
    });
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    if (!soap.empty()) {
        auto* list = curl_slist_append(nullptr, "Content-Type: text/xml; charset=utf-8");
        list = curl_slist_append(list, ("SOAPAction: \"" + action + '"').c_str());
        headers.reset(list);
        curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers.get());
        curl_easy_setopt(handle, CURLOPT_POSTFIELDS, soap.c_str());
    }
    const auto result = curl_easy_perform(handle);
    if (result != CURLE_OK) std::cerr << url << ' ' << curl_easy_strerror(result) << '\n';
    check(result == CURLE_OK);
    long status = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
    if (status != 200) std::cerr << status << ' ' << output << '\n';
    check(status == 200);
    return output;
}

void discover(const Device& device) {
    const auto address = device.address();
    const auto colon = address.find(':');
    in_addr selected{};
    check(inet_pton(AF_INET, address.substr(0, colon).c_str(), &selected) == 1);
    const auto fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    check(fd >= 0);
    check(setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &selected, sizeof selected) == 0);
    sockaddr_in multicast{};
    multicast.sin_family = AF_INET;
    multicast.sin_port = htons(1900);
    check(inet_pton(AF_INET, "239.255.255.250", &multicast.sin_addr) == 1);
    const std::string query = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\n"
        "MX: 1\r\nST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n";
    check(sendto(fd, query.data(), query.size(), 0, reinterpret_cast<sockaddr*>(&multicast), sizeof multicast) ==
          static_cast<ssize_t>(query.size()));
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    std::string location;
    while (std::chrono::steady_clock::now() < deadline) {
        pollfd listener{fd, POLLIN, 0};
        if (poll(&listener, 1, 200) <= 0) continue;
        char data[4096];
        const auto count = recv(fd, data, sizeof data, 0);
        const std::string reply(data, count > 0 ? count : 0);
        if (reply.find("http://" + address) == reply.npos) continue;
        const auto begin = reply.find("http://" + address);
        location = reply.substr(begin, reply.find("\r\n", begin) - begin);
        break;
    }
    close(fd);
    check(!location.empty());
    check(request(location).find("MediaRenderer:1") != std::string::npos);
}

void wire(const std::filesystem::path& directory) {
    test_output(directory);
    const auto config = directory / "wire.conf";
    Settings settings;
    settings.audio.device = "hw:CARD=TEST,DEV=0";
    save_settings(config, settings);
    Renderer renderer(config);
    Device device(renderer, "", "test-wire");
    discover(device);
    const auto url = "http://" + device.address();
    check(request(url + "/AVTransport.xml").find("SetNextAVTransportURI") != std::string::npos);
    const auto type = service_type(Service::connection);
    const auto reply = request(url + "/ConnectionManager/control",
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body><u:GetProtocolInfo xmlns:u=\"" +
        type + "\"/></s:Body></s:Envelope>", type + "#GetProtocolInfo");
    check(reply.find("http-get:*:audio/wav:*") != std::string::npos);

    struct Notifications {
        std::mutex mutex;
        std::condition_variable changed;
        std::vector<std::string> events;
    } notifications;
    UpnpClient_Handle client;
    const auto callback = [](Upnp_EventType type, const void* input, void* context) -> int {
        if (type != UPNP_EVENT_RECEIVED) return 0;
        auto& notifications = *static_cast<Notifications*>(context);
        const auto* event = static_cast<const UpnpEvent*>(input);
        const auto* doc = UpnpEvent_get_ChangedVariables(event);
        char* xml = doc ? ixmlPrintDocument(const_cast<IXML_Document*>(doc)) : nullptr;
        if (!xml) return 0;
        {
            std::lock_guard lock(notifications.mutex);
            notifications.events.emplace_back(xml);
        }
        ixmlFreeDOMString(xml);
        notifications.changed.notify_all();
        return 0;
    };
    check(UpnpRegisterClient(callback, &notifications, &client) == UPNP_E_SUCCESS);
    Upnp_SID sid{};
    int timeout = 60;
    check(UpnpSubscribe(client, (url + "/AVTransport/event").c_str(), &timeout, sid) == UPNP_E_SUCCESS);
    const auto await_event = [&](std::string_view expected) {
        std::unique_lock lock(notifications.mutex);
        check(notifications.changed.wait_for(lock, 3s, [&] {
            for (const auto& event : notifications.events) {
                if (event.find("LastChange") != event.npos && event.find(expected) != event.npos) return true;
            }
            return false;
        }));
    };
    await_event("NO_MEDIA_PRESENT");
    const auto av = service_type(Service::transport);
    const auto action = [&](const std::string& name, const std::string& arguments) {
        return request(url + "/AVTransport/control",
            "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body><u:" + name +
            " xmlns:u=\"" + av + "\"><InstanceID>0</InstanceID>" + arguments +
            "</u:" + name + "></s:Body></s:Envelope>", av + '#' + name);
    };
    const auto fixture = wave();
    HttpServer http([&](int client, const std::string&) { HttpServer::ok(client, fixture); });
    const auto set = action("SetAVTransportURI", "<CurrentURI>" + http.base() +
        "/library.wav</CurrentURI><CurrentURIMetaData></CurrentURIMetaData>");
    check(set.find("SetAVTransportURIResponse") != std::string::npos);
    await_event("STOPPED");
    check(action("Play", "<Speed>1</Speed>").find("PlayResponse") != std::string::npos);
    for (unsigned i = 0; i < 100 && renderer.status().state != State::stopped &&
         renderer.status().state != State::failed; ++i) std::this_thread::sleep_for(15ms);
    const auto status = renderer.status();
    if (!status.error.empty()) std::cerr << status.error << '\n';
    check(status.state == State::stopped && status.progress.elapsed_us == 250000);
    std::ifstream capture(directory / "capture.raw", std::ios::binary);
    const std::string samples((std::istreambuf_iterator<char>(capture)), std::istreambuf_iterator<char>());
    check(samples == fixture.substr(44));
    check(action("GetPositionInfo", "").find("<RelTime>00:00:00.250</RelTime>") != std::string::npos);
    check(UpnpRenewSubscription(client, &timeout, sid) == UPNP_E_SUCCESS);
    check(UpnpUnSubscribe(client, sid) == UPNP_E_SUCCESS);
    check(UpnpUnRegisterClient(client) == UPNP_E_SUCCESS);
}

} // namespace

int main(int argc, char** argv) {
    char directory[] = "/tmp/sutge-renderer-test-XXXXXX";
    check(mkdtemp(directory));
    check(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    int status = 0;
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--wire") wire(directory);
        else controls(directory);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        status = !std::getenv("SUTGE_REQUIRE_UPNP_WIRE") && std::string_view(error.what()).starts_with(
            "Starting UPnP on network interface") ? 77 : 1;
    }
    curl_global_cleanup();
    std::filesystem::remove_all(directory);
    return status;
}
