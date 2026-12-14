#pragma once

#include <condition_variable>
#include <cstddef>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace sutge {

class HttpStream {
public:
    enum class Mode { finite, live };
    enum class Status { running, eof, failed, cancelled };

    struct Read {
        std::vector<unsigned char> bytes;
        bool discontinuity = false;
        Status status = Status::running;
    };

    explicit HttpStream(std::string uri, Mode mode, std::size_t capacity = 1024 * 1024,
                        unsigned retries = 5, long stall_seconds = 10);
    ~HttpStream();

    HttpStream(const HttpStream&) = delete;
    HttpStream& operator=(const HttpStream&) = delete;

    void cancel();
    Read read(std::size_t max, std::stop_token stop = {});
    std::string error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sutge
