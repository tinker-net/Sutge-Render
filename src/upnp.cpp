#include "upnp.hpp"

#include <UpnpActionRequest.h>
#include <UpnpSubscriptionRequest.h>
#include <upnp.h>
#include <upnptools.h>

#include <unistd.h>

#include <array>
#include <condition_variable>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <thread>

namespace sutge::upnp {
namespace {

void check(int result, std::string_view action) {
    if (result != UPNP_E_SUCCESS) {
        throw std::runtime_error(std::string(action) + ": " + UpnpGetErrorMessage(result) +
                                 " (" + std::to_string(result) + ")");
    }
}

class Documents {
public:
    Documents() {
        char pattern[] = "/tmp/sutge-upnp-XXXXXX";
        const auto* path = mkdtemp(pattern);
        if (!path) throw std::runtime_error("Could not create UPnP description directory");
        path_ = path;
    }
    ~Documents() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

std::string udn(std::string identity) {
    std::ifstream machine("/etc/machine-id");
    std::string host;
    if (!std::getline(machine, host) || host.empty()) {
        char fallback[256]{};
        if (gethostname(fallback, sizeof fallback - 1) == 0) host = fallback;
    }
    identity = "Sutge-Render/" + host + "/" + identity;
    const auto hash = [](std::uint64_t initial, std::string_view text) {
        auto result = initial;
        for (auto byte : text) {
            result ^= static_cast<unsigned char>(byte);
            result *= 1099511628211ULL;
        }
        return result;
    };
    const auto high = hash(14695981039346656037ULL, identity);
    const auto low = hash(9807125824882730401ULL, identity);
    std::ostringstream out;
    out << "uuid:" << std::hex << std::setfill('0') << std::setw(8) << (high >> 32) << '-'
        << std::setw(4) << ((high >> 16) & 0xffff) << "-5" << std::setw(3) << (high & 0xfff)
        << "-8" << std::setw(3) << ((low >> 48) & 0xfff) << '-' << std::setw(12) << (low & 0xffffffffffffULL);
    return out.str();
}

Service identify(std::string_view id) {
    for (auto service : services) if (id == service_id(service)) return service;
    throw Fault(401, "Invalid Action");
}

Values arguments(IXML_Document* request) {
    if (!request) throw Fault(402, "Invalid Args");
    auto* action = ixmlNode_getFirstChild(reinterpret_cast<IXML_Node*>(request));
    while (action && ixmlNode_getNodeType(action) != eELEMENT_NODE) action = ixmlNode_getNextSibling(action);
    if (!action) throw Fault(402, "Invalid Args");
    Values result;
    for (auto* child = ixmlNode_getFirstChild(action); child; child = ixmlNode_getNextSibling(child)) {
        if (ixmlNode_getNodeType(child) != eELEMENT_NODE) continue;
        const auto* name = ixmlNode_getLocalName(child);
        if (!name) name = ixmlNode_getNodeName(child);
        std::string value;
        for (auto* content = ixmlNode_getFirstChild(child); content; content = ixmlNode_getNextSibling(content)) {
            const auto type = ixmlNode_getNodeType(content);
            if (type != eTEXT_NODE && type != eCDATA_SECTION_NODE) throw Fault(402, "Invalid Args");
            if (const auto* text = ixmlNode_getNodeValue(content)) value += text;
        }
        if (!name || result.size() >= 16) throw Fault(402, "Invalid Args");
        result.emplace_back(name, std::move(value));
    }
    return result;
}

using Dom = std::unique_ptr<IXML_Document, decltype(&ixmlDocument_free)>;

Dom parse(const std::string& xml) {
    Dom dom(ixmlParseBuffer(xml.c_str()), ixmlDocument_free);
    if (!dom) throw std::runtime_error("Could not construct UPnP XML");
    return dom;
}

} // namespace

struct Device::Impl {
    Renderer& renderer;
    Documents documents;
    std::string uid;
    std::string name;
    std::string address;
    UpnpDevice_Handle handle = -1;
    bool initialized = false;
    std::mutex events;
    std::condition_variable_any wake;
    std::jthread notifier;

    Impl(Renderer& playback, const std::string& interface, std::string identity)
        : renderer(playback), uid(udn(std::move(identity))), name(renderer.settings().name) {
        try {
            for (auto service : services) {
                const auto type = service_type(service);
                const auto first = type.find(":service:") + 9;
                const auto file = type.substr(first, type.find(':', first) - first) + ".xml";
                std::ofstream doc(documents.path() / file);
                doc.exceptions(std::ofstream::failbit | std::ofstream::badbit);
                doc << scpd(service);
                doc.close();
            }
            check(UpnpInit2(interface.empty() ? nullptr : interface.c_str(), 0), "Starting UPnP on network interface");
            initialized = true;
            check(UpnpSetMaxContentLength(256 * 1024), "Setting SOAP request size limit");
            check(UpnpSetWebServerRootDir(documents.path().c_str()), "Serving UPnP descriptions");
            address = UpnpGetServerIpAddress() ? UpnpGetServerIpAddress() : "";
            address += ':' + std::to_string(UpnpGetServerPort());
            const auto xml = description(name, uid);
            check(UpnpRegisterRootDevice2(UPNPREG_BUF_DESC, xml.c_str(), xml.size(), 1, callback, this, &handle),
                  "Registering the UPnP renderer");
            check(UpnpSendAdvertisement(handle, 1800), "Advertising the UPnP renderer");
            notifier = std::jthread([this](std::stop_token stop) { notify(stop); });
        } catch (...) {
            shutdown();
            throw;
        }
    }

    ~Impl() { shutdown(); }

    void shutdown() {
        if (notifier.joinable()) {
            notifier.request_stop();
            notifier.join();
        }
        if (handle >= 0) UpnpUnRegisterRootDevice(handle);
        if (initialized) UpnpFinish();
    }

    void notify(std::stop_token stop) {
        std::array<std::string, 3> previous;
        std::chrono::steady_clock::time_point next_capabilities{};
        while (!stop.stop_requested()) {
            {
                std::unique_lock lock(events);
                wake.wait_for(lock, stop, std::chrono::milliseconds(400), [] { return false; });
            }
            if (stop.stop_requested()) return;
            const auto time = std::chrono::steady_clock::now();
            const bool check_capabilities = time >= next_capabilities;
            if (check_capabilities) next_capabilities = time + std::chrono::seconds(1);
            for (std::size_t i = 0; i < std::size(services); ++i) {
                try {
                    const auto service = services[i];
                    if (service != Service::transport && !check_capabilities) continue;
                    auto xml = event(renderer, service);
                    if (xml == previous[i]) continue;
                    const auto dom = parse(xml);
                    // Serialize the initial state and change events for new subscriptions.
                    std::lock_guard lock(events);
                    const auto latest = event(renderer, service);
                    if (latest != xml) continue;
                    if (UpnpNotifyExt(handle, uid.c_str(), service_id(service).c_str(), dom.get()) == UPNP_E_SUCCESS) {
                        previous[i] = std::move(xml);
                    }
                } catch (const std::exception&) {
                    // A disappearing card or transient settings read is retried on the next poll.
                }
            }
        }
    }

    static int callback(Upnp_EventType type, const void* input, void* context) noexcept {
        auto& self = *static_cast<Impl*>(context);
        if (!input) return 0;
        if (type == UPNP_CONTROL_ACTION_REQUEST) {
            auto* action = const_cast<UpnpActionRequest*>(static_cast<const UpnpActionRequest*>(input));
            try {
                const auto service = identify(UpnpActionRequest_get_ServiceID_cstr(action));
                const std::string name = UpnpActionRequest_get_ActionName_cstr(action);
                const auto values = dispatch(self.renderer, service, name,
                                              arguments(UpnpActionRequest_get_ActionRequest(action)));
                std::string xml = "<u:" + name + "Response xmlns:u=\"" + service_type(service) + "\">";
                for (const auto& [key, value] : values) {
                    xml += '<' + key + '>' + escape(value) + "</" + key + '>';
                }
                xml += "</u:" + name + "Response>";
                UpnpActionRequest_set_ActionResult(action, parse(xml).release());
                UpnpActionRequest_set_ErrCode(action, UPNP_E_SUCCESS);
            } catch (const Fault& error) {
                UpnpActionRequest_set_ErrCode(action, error.code);
                UpnpActionRequest_strcpy_ErrStr(action, error.what());
            } catch (const std::exception& error) {
                std::cerr << "UPnP Action failed: " << error.what() << '\n';
                UpnpActionRequest_set_ErrCode(action, 501);
                UpnpActionRequest_strcpy_ErrStr(action, "Action Failed");
            }
        } else if (type == UPNP_EVENT_SUBSCRIPTION_REQUEST) {
            const auto* request = static_cast<const UpnpSubscriptionRequest*>(input);
            try {
                const auto service = identify(UpnpSubscriptionRequest_get_ServiceId_cstr(request));
                std::lock_guard lock(self.events);
                const auto dom = parse(event(self.renderer, service));
                UpnpAcceptSubscriptionExt(self.handle, self.uid.c_str(), service_id(service).c_str(), dom.get(),
                                          UpnpSubscriptionRequest_get_SID_cstr(request));
            } catch (const std::exception& error) {
                std::cerr << "UPnP subscription failed: " << error.what() << '\n';
            }
        }
        return 0;
    }
};

Device::Device(Renderer& renderer, const std::string& interface, std::string identity)
    : impl_(std::make_unique<Impl>(renderer, interface, std::move(identity))) {}
Device::~Device() = default;
std::string Device::name() const { return impl_->name; }
std::string Device::address() const { return impl_->address; }

} // namespace sutge::upnp
