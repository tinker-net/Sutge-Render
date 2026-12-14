#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace sutge {

class HttpStream {
public:
    static constexpr std::size_t default_capacity = 4 * 1024 * 1024;

    enum class Mode { finite, live };
    enum class Status { running, eof, failed, cancelled };

    struct Read {
        std::vector<unsigned char> bytes;
        bool discontinuity = false;
        Status status = Status::running;
    };

    struct Resource {
        std::uint64_t size;
        std::string etag;
        std::string effective_url;
        bool operator==(const Resource&) const = default;
    };

    struct RangeRequest {
        Resource resource;
        std::uint64_t offset;
    };

    explicit HttpStream(std::string uri, Mode mode, std::size_t capacity = default_capacity,
                        unsigned retries = 5, long stall_seconds = 10,
                        std::optional<RangeRequest> range = std::nullopt);
    ~HttpStream();

    HttpStream(const HttpStream&) = delete;
    HttpStream& operator=(const HttpStream&) = delete;

    void cancel();
    Read read(std::size_t max, std::stop_token stop = {});
    std::string error() const;
    std::optional<Resource> resource() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sutge
