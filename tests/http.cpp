#include "http.hpp"
#include "server.hpp"

#include <atomic>
#include <chrono>
#include <stop_token>

using namespace sutge;
using namespace std::chrono_literals;

struct Received {
    std::string bytes;
    bool gap = false;
    HttpStream::Status status;
};

Received read_all(HttpStream& stream) {
    Received out;
    do {
        const auto read = stream.read(3);
        out.bytes.append(read.bytes.begin(), read.bytes.end());
        out.gap |= read.discontinuity;
        out.status = read.status;
    } while (out.status == HttpStream::Status::running);
    return out;
}

int main() {
    std::atomic<int> live_attempts = 0;
    std::atomic<bool> stalled_socket_closed = false;
    HttpServer server([&](int client, const std::string& request) {
        const auto path = request.substr(4, request.find(' ', 4) - 4);
        const auto send = [=](std::string_view text) { HttpServer::send_text(client, text); };
        if (path == "/finite") {
            HttpServer::ok(client, "abcdef");
        } else if (path == "/missing") {
            send("HTTP/1.1 404 Not Found\r\nContent-Length: 6\r\n\r\nignore");
        } else if (path == "/redirect") {
            send("HTTP/1.1 302 Found\r\nLocation: /finite\r\nContent-Length: 6\r\n\r\nignore");
        } else if (path == "/live") {
            const auto attempt = ++live_attempts;
            if (attempt == 1) {
                send("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nabc");
                std::this_thread::sleep_for(2200ms);
            } else {
                HttpServer::ok(client, "def");
            }
        } else if (request.find("Range: bytes=3-") != request.npos) {
            check(request.find("If-Range: \"old\"") != request.npos);
            if (path == "/stall") check(!stalled_socket_closed);
            if (path == "/ignored") {
                HttpServer::ok(client, "abcdef");
                return;
            }
            const auto range = path == "/bad-offset" ? "2-4/6" : "3-5/6";
            const auto tag = path == "/changed" ? "\"new\"" : "\"old\"";
            send(std::string("HTTP/1.1 206 Partial Content\r\nContent-Length: 3\r\nContent-Range: bytes ") +
                 range + "\r\nETag: " + tag + "\r\n\r\ndef");
        } else {
            const std::string tag = path == "/weak" ? "W/\"old\"" : "\"old\"";
            send("HTTP/1.1 200 OK\r\nContent-Length: 6\r\nETag: " + tag + "\r\n\r\nabc");
            if (path == "/stall") {
                std::this_thread::sleep_for(3s);
                stalled_socket_closed = true;
            }
        }
    });
    const auto get = [&](std::string path, HttpStream::Mode mode = HttpStream::Mode::finite) {
        HttpStream stream(server.base() + path, mode, 2, 1, 1);
        return read_all(stream);
    };
    for (const auto* path : {"/finite", "/resumed", "/redirect", "/stall"}) {
        const auto result = get(path);
        check(result.status == HttpStream::Status::eof && result.bytes == "abcdef" && !result.gap);
    }
    for (const auto* path : {"/changed", "/ignored", "/bad-offset", "/weak"}) {
        const auto result = get(path);
        check(result.status == HttpStream::Status::failed && result.bytes == "abc");
    }
    const auto missing = get("/missing");
    check(missing.status == HttpStream::Status::failed && missing.bytes.empty());
    const auto live = get("/live", HttpStream::Mode::live);
    check(live.status == HttpStream::Status::failed && live.gap && live.bytes == "abcdef");

    HttpStream backpressure(server.base() + "/finite", HttpStream::Mode::finite, 1, 0, 1);
    check(backpressure.read(1).bytes == std::vector<unsigned char>{'a'});
    std::this_thread::sleep_for(1250ms);
    const auto rest = read_all(backpressure);
    check(rest.status == HttpStream::Status::eof && rest.bytes == "bcdef");

    HttpStream cancelled(server.base() + "/finite", HttpStream::Mode::finite, 1);
    cancelled.cancel();
    check(cancelled.read(1).status == HttpStream::Status::cancelled);

    std::stop_source stop;
    stop.request_stop();
    HttpStream interrupted(server.base() + "/finite", HttpStream::Mode::finite);
    check(interrupted.read(1, stop.get_token()).status == HttpStream::Status::cancelled);
}
