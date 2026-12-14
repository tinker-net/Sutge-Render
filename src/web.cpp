#include "web.hpp"

#include "panel.hpp"
#include "upnp.hpp"

#include <arpa/inet.h>
#include <microhttpd.h>
#include <pthread.h>
#include <sys/random.h>

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace sutge::web {
namespace {

using Fields = std::map<std::string, std::string, std::less<>>;

struct Server {
    std::filesystem::path config;
    std::string csrf;
    std::string authorization;
    bool local = true;
    Renderer* renderer = nullptr;
};

struct Request {
    std::string body;
    bool too_large = false;
};

std::string random_hex() {
    std::array<unsigned char, 16> bytes{};
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = getrandom(bytes.data() + offset, bytes.size() - offset, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw std::runtime_error("Could not obtain randomness for web panel access");
        offset += count;
    }
    constexpr std::string_view digits = "0123456789abcdef";
    std::string result;
    for (const auto byte : bytes) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 15]);
    }
    return result;
}

std::string basic_credentials(std::string_view credentials) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output("Basic ");
    for (std::size_t i = 0; i < credentials.size(); i += 3) {
        const auto a = static_cast<unsigned char>(credentials[i]);
        const auto b = i + 1 < credentials.size() ? static_cast<unsigned char>(credentials[i + 1]) : 0;
        const auto c = i + 2 < credentials.size() ? static_cast<unsigned char>(credentials[i + 2]) : 0;
        output += alphabet[a >> 2];
        output += alphabet[((a & 3) << 4) | (b >> 4)];
        output += i + 1 < credentials.size() ? alphabet[((b & 15) << 2) | (c >> 6)] : '=';
        output += i + 2 < credentials.size() ? alphabet[c & 63] : '=';
    }
    return output;
}

bool equal_secret(std::string_view given, std::string_view expected) {
    if (given.size() != expected.size()) return false;
    unsigned difference = 0;
    for (std::size_t i = 0; i < expected.size(); ++i) difference |= given[i] ^ expected[i];
    return difference == 0;
}

unsigned hex_digit(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    throw std::invalid_argument("Formulario inválido");
}

std::string decode_form(std::string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%') {
            if (i + 2 >= text.size()) throw std::invalid_argument("Formulario incompleto");
            const auto code = (hex_digit(text[i + 1]) << 4) | hex_digit(text[i + 2]);
            if (code == 0) throw std::invalid_argument("Formulario inválido");
            out += static_cast<char>(code);
            i += 2;
        } else {
            out += text[i] == '+' ? ' ' : text[i];
        }
    }
    return out;
}

Fields parse_form(std::string_view body) {
    Fields fields;
    while (!body.empty()) {
        const auto end = body.find('&');
        const auto field = body.substr(0, end);
        const auto sep = field.find('=');
        if (sep == field.npos || fields.size() >= 12 ||
            !fields.emplace(decode_form(field.substr(0, sep)), decode_form(field.substr(sep + 1))).second) {
            throw std::invalid_argument("Formulario inválido o campo duplicado");
        }
        if (end == body.npos) break;
        body.remove_prefix(end + 1);
    }
    return fields;
}

std::string_view field(const Fields& fields, std::string_view name) {
    const auto found = fields.find(name);
    if (found == fields.end()) throw std::invalid_argument("Falta el campo " + std::string(name));
    return found->second;
}

std::string_view header(MHD_Connection* connection, const char* name) {
    const auto* value = MHD_lookup_connection_value(connection, MHD_HEADER_KIND, name);
    return value ? value : "";
}

MHD_Result response(MHD_Connection* connection, unsigned status, std::string_view body,
                    bool html = false, const char* location = nullptr, bool script = false) {
    std::unique_ptr<MHD_Response, decltype(&MHD_destroy_response)> result(
        MHD_create_response_from_buffer(body.size(), const_cast<char*>(body.data()), MHD_RESPMEM_MUST_COPY),
        MHD_destroy_response);
    if (!result) return MHD_NO;
    MHD_add_response_header(result.get(), "Content-Type", script ? "text/javascript; charset=utf-8" :
                            html ? "text/html; charset=utf-8" : "text/plain; charset=utf-8");
    MHD_add_response_header(result.get(), "Cache-Control", "no-store");
    MHD_add_response_header(result.get(), "X-Content-Type-Options", "nosniff");
    MHD_add_response_header(result.get(), "Content-Security-Policy",
                            "default-src 'none'; style-src 'unsafe-inline'; script-src 'self'; connect-src 'self'; "
                            "frame-ancestors 'none'; form-action 'self'; base-uri 'none'");
    if (location) MHD_add_response_header(result.get(), "Location", location);
    if (status == MHD_HTTP_UNAUTHORIZED) {
        MHD_add_response_header(result.get(), "WWW-Authenticate", "Basic realm=\"Sutge-Render\", charset=\"UTF-8\"");
    }
    return MHD_queue_response(connection, status, result.get());
}

const char* apply(const Server& server, const Settings& saved, std::string_view route, const Fields& fields) {
    if (route == "/settings") {
        auto updated = saved;
        auto& audio = updated.audio;
        if (const auto name = fields.find("name"); name != fields.end()) updated.name = name->second;
        audio.device = field(fields, "device");
        if (audio.device.empty()) {
            if (const auto manual = fields.find("custom_device"); manual != fields.end()) audio.device = manual->second;
        }
        audio.dsd = parse_dsd_mode(field(fields, "dsd"));
        audio.buffer_ms = parse_unsigned(field(fields, "buffer_ms"), "búfer ALSA");
        audio.period_ms = parse_unsigned(field(fields, "period_ms"), "período ALSA");
        audio.http_stall_seconds = parse_unsigned(field(fields, "http_stall_seconds"), "espera HTTP");
        audio.http_retries = parse_unsigned(field(fields, "http_retries"), "reintentos");
        if (audio.device != saved.audio.device) updated.mixer.reset();
        save_settings(server.config, updated);
        return "/?saved=settings";
    }
    if (saved.audio.device.empty()) throw std::invalid_argument("Guarda primero el dispositivo de salida");
    if (field(fields, "device") != saved.audio.device || field(fields, "target") != mixer_value(saved.mixer)) {
        throw std::invalid_argument("La salida o el control del mixer ha cambiado. Recarga el panel.");
    }
    if (route == "/mixer-select") {
        auto updated = saved;
        const auto value = field(fields, "element");
        updated.mixer.reset();
        if (!value.empty()) {
            const auto sep = value.find(':');
            if (sep == value.npos) throw std::invalid_argument("Control ALSA inválido");
            updated.mixer = MixerElementId{std::string(value.substr(sep + 1)),
                                           parse_unsigned(value.substr(0, sep), "índice del control")};
            HardwareMixer(updated.audio.device, updated.mixer).state();
        }
        save_settings(server.config, updated);
        return "/?saved=mixer";
    }
    HardwareMixer mixer(saved.audio.device, saved.mixer);
    if (route == "/volume") {
        mixer.set_volume(parse_unsigned(field(fields, "volume"), "volumen"));
        return "/?saved=volume";
    }
    const auto mute = field(fields, "mute");
    if (mute != "0" && mute != "1") throw std::invalid_argument("Estado de silencio inválido");
    mixer.set_mute(mute == "1");
    return "/?saved=mute";
}

constexpr std::string_view status_script = R"(
async function updateStatus() {
    try {
        const reply = await fetch('/status', {cache: 'no-store'});
        if (reply.ok) document.querySelector('#runtime').innerHTML = await reply.text();
    } finally {
        setTimeout(updateStatus, 1000);
    }
}
setTimeout(updateStatus, 1000);
)";

MHD_Result request(void* context, MHD_Connection* connection, const char* url,
                   const char* verb, const char*, const char* upload, std::size_t* size, void** state) noexcept {
    const auto& server = *static_cast<const Server*>(context);
    try {
        if (!*state) {
            *state = new Request;
            return MHD_YES;
        }
        auto& pending = *static_cast<Request*>(*state);
        if (*size) {
            constexpr std::size_t max_body = 4096;
            if (*size > max_body - pending.body.size()) pending.too_large = true;
            if (!pending.too_large) pending.body.append(upload, *size);
            *size = 0;
            return MHD_YES;
        }
        if (server.local) {
            const auto host = header(connection, "Host");
            const auto hostname = host.substr(0, host.find(':'));
            if (hostname != "127.0.0.1" && hostname != "localhost") {
                return response(connection, MHD_HTTP_FORBIDDEN, "Host inválido");
            }
        } else if (!equal_secret(header(connection, "Authorization"), server.authorization)) {
            return response(connection, MHD_HTTP_UNAUTHORIZED, "Identifícate para acceder a Sutge-Render");
        }
        const std::string_view route(url), method(verb);
        const auto status = server.renderer ? std::optional(server.renderer->status()) : std::nullopt;
        if (method == "GET" && route == "/status" && status) {
            return response(connection, MHD_HTTP_OK, render_status(*status), true);
        }
        if (method == "GET" && route == "/status.js" && server.renderer) {
            return response(connection, MHD_HTTP_OK, status_script, false, nullptr, true);
        }
        if (method == "GET" && route == "/") {
            const auto settings = load_settings(server.config);
            const auto* saved = MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, "saved");
            std::string_view message;
            const std::string_view action = saved ? saved : "";
            if (action == "settings") message = "Ajustes guardados.";
            if (action == "mixer") message = "Control del mixer guardado.";
            if (action == "volume") message = "Nivel aplicado al dispositivo.";
            if (action == "mute") message = "Silencio actualizado.";
            return response(connection, MHD_HTTP_OK,
                            render_panel(settings, server.csrf, message, false, status ? &*status : nullptr), true);
        }
        if (method != "POST" || (route != "/settings" && route != "/mixer-select" &&
                                 route != "/volume" && route != "/mute")) {
            return response(connection, MHD_HTTP_NOT_FOUND, "Página no disponible");
        }
        if (pending.too_large) return response(connection, 413, "Formulario demasiado grande");
        const auto type = header(connection, "Content-Type");
        if (type.substr(0, type.find(';')) != "application/x-www-form-urlencoded") {
            return response(connection, MHD_HTTP_UNSUPPORTED_MEDIA_TYPE, "Formato de formulario inválido");
        }
        const auto saved = load_settings(server.config);
        try {
            const auto fields = parse_form(pending.body);
            const auto csrf = fields.find("csrf");
            if (csrf == fields.end() || !equal_secret(csrf->second, server.csrf)) {
                return response(connection, MHD_HTTP_FORBIDDEN, "Recarga el panel y vuelve a intentarlo");
            }
            return response(connection, MHD_HTTP_SEE_OTHER, "", false, apply(server, saved, route, fields));
        } catch (const std::exception& e) {
            return response(connection, MHD_HTTP_BAD_REQUEST,
                            render_panel(saved, server.csrf, e.what(), true, status ? &*status : nullptr), true);
        }
    } catch (const std::exception& e) {
        return response(connection, MHD_HTTP_INTERNAL_SERVER_ERROR, e.what());
    } catch (...) {
        return MHD_NO;
    }
}

void completed(void*, MHD_Connection*, void** state, MHD_RequestTerminationCode) noexcept {
    delete static_cast<Request*>(*state);
    *state = nullptr;
}

} // namespace

int command(std::span<char*> arguments, const std::filesystem::path& config, bool renderer) {
    std::string_view bind = renderer ? "0.0.0.0" : "127.0.0.1";
    std::string interface;
    unsigned port = 8080;
    while (!arguments.empty()) {
        const std::string_view option = arguments.front();
        if (arguments.size() < 2) throw std::invalid_argument("Use web [--bind IPv4] [--port PORT]");
        if (option == "--bind") bind = arguments[1];
        else if (option == "--port") port = parse_unsigned(arguments[1], "puerto");
        else if (option == "--interface" && renderer) interface = arguments[1];
        else throw std::invalid_argument("Use web [--bind IPv4] [--port PORT]");
        arguments = arguments.subspan(2);
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    if (port > 65535 || inet_pton(AF_INET, std::string(bind).c_str(), &address.sin_addr) != 1) {
        throw std::invalid_argument("Indica una IPv4 y un puerto válidos");
    }
    address.sin_port = htons(port);
    Server server{config, random_hex(), {}, address.sin_addr.s_addr == htonl(INADDR_LOOPBACK)};
    std::string generated_password;
    if (!server.local) {
        const auto* custom = std::getenv("SUTGE_WEB_PASSWORD");
        if (!custom || !*custom) generated_password = random_hex();
        server.authorization = basic_credentials("sutge:" +
            (generated_password.empty() ? std::string(custom) : generated_password));
    }

    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0) {
        throw std::runtime_error("Could not configure signal handling");
    }
    std::unique_ptr<Renderer> playback;
    std::unique_ptr<upnp::Device> upnp_device;
    if (renderer) {
        playback = std::make_unique<Renderer>(config);
        upnp_device = std::make_unique<upnp::Device>(*playback, interface, std::filesystem::absolute(config).string());
        server.renderer = playback.get();
        std::cerr << "UPnP renderer: " << upnp_device->name() << " (" << upnp_device->address() << ")\n";
    }
    std::unique_ptr<MHD_Daemon, decltype(&MHD_stop_daemon)> daemon(
        MHD_start_daemon(MHD_USE_INTERNAL_POLLING_THREAD, static_cast<std::uint16_t>(port),
                         nullptr, nullptr, request, &server,
                         MHD_OPTION_SOCK_ADDR, reinterpret_cast<sockaddr*>(&address),
                         MHD_OPTION_CONNECTION_LIMIT, 16u,
                         MHD_OPTION_CONNECTION_TIMEOUT, 10u,
                         MHD_OPTION_NOTIFY_COMPLETED, completed, static_cast<void*>(nullptr),
                         MHD_OPTION_END),
        MHD_stop_daemon);
    if (!daemon) throw std::runtime_error("No se pudo abrir la dirección del panel");
    const auto* info = MHD_get_daemon_info(daemon.get(), MHD_DAEMON_INFO_BIND_PORT);
    std::cerr << "Panel Sutge-Render en http://" << bind << ':' << (info ? info->port : port) << '\n';
    if (!generated_password.empty()) std::cerr << "Usuario: sutge   Contraseña: " << generated_password << '\n';
    int signal = 0;
    if (sigwait(&signals, &signal) != 0) throw std::runtime_error("Could not wait for shutdown");
    return 0;
}

} // namespace sutge::web
