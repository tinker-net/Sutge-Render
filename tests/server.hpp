#pragma once

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <functional>
#include <iostream>
#include <source_location>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

inline void check(bool result, std::source_location location = std::source_location::current()) {
    if (!result) {
        std::cerr << location.file_name() << ':' << location.line() << " check failed\n";
        std::abort();
    }
}

class HttpServer {
public:
    using Handler = std::function<void(int, const std::string&)>;

    explicit HttpServer(Handler handler) : handler_(std::move(handler)) {
        fd_ = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        check(fd_ >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        check(bind(fd_, reinterpret_cast<const sockaddr*>(&address), sizeof address) == 0);
        check(listen(fd_, 8) == 0);
        socklen_t size = sizeof address;
        check(getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &size) == 0);
        base_ = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
        worker_ = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                pollfd listener{fd_, POLLIN, 0};
                if (poll(&listener, 1, 50) <= 0) continue;
                const auto client = accept(fd_, nullptr, nullptr);
                if (client < 0) continue;
                clients_.emplace_back([this, client] {
                    std::string request;
                    char data[4096];
                    for (;;) {
                        const auto n = recv(client, data, sizeof data, 0);
                        if (n <= 0) break;
                        request.append(data, static_cast<std::size_t>(n));
                        if (request.find("\r\n\r\n") != request.npos) {
                            handler_(client, request);
                            break;
                        }
                    }
                    close(client);
                });
            }
        });
    }

    ~HttpServer() {
        worker_.request_stop();
        worker_.join();
        close(fd_);
    }

    const std::string& base() const { return base_; }

    static void send_text(int fd, std::string_view text) {
        while (!text.empty()) {
            const auto sent = send(fd, text.data(), text.size(), MSG_NOSIGNAL);
            if (sent <= 0) return;
            text.remove_prefix(static_cast<std::size_t>(sent));
        }
    }

    static void ok(int fd, std::string_view data) {
        send_text(fd, "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(data.size()) +
                      "\r\nConnection: close\r\n\r\n");
        send_text(fd, data);
    }

private:
    Handler handler_;
    int fd_ = -1;
    std::string base_;
    std::vector<std::jthread> clients_;
    std::jthread worker_;
};
