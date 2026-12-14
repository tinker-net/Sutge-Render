#include "http.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace sutge {
namespace {

using Offset = std::uint64_t;
struct Range { Offset first, last, total; };

std::string_view trim(std::string_view text) {
    constexpr auto whitespace = " \t\r\n";
    const auto first = text.find_first_not_of(whitespace);
    if (first == text.npos) return {};
    return text.substr(first, text.find_last_not_of(whitespace) - first + 1);
}

std::optional<Offset> number(std::string_view text) {
    if (text.empty()) return std::nullopt;
    Offset value;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end) return std::nullopt;
    return value;
}

std::optional<Range> parse_range(std::string_view text) {
    if (!text.starts_with("bytes ")) return std::nullopt;
    text.remove_prefix(6);
    const auto dash = text.find('-');
    const auto slash = text.find('/');
    if (dash == text.npos || slash == text.npos || dash >= slash) return std::nullopt;
    auto first = number(text.substr(0, dash));
    auto last = number(text.substr(dash + 1, slash - dash - 1));
    auto total = number(text.substr(slash + 1));
    if (!first || !last || !total || *first > *last || *last >= *total) return std::nullopt;
    return Range{*first, *last, *total};
}

bool strong_etag(std::string_view tag) {
    return tag.size() >= 2 && tag.front() == '"' && tag.back() == '"' &&
           std::ranges::all_of(tag.substr(1, tag.size() - 2), [](unsigned char ch) {
               return ch == 0x21 || (ch >= 0x23 && ch != 0x7f);
           });
}

bool transient(CURLcode rc, long status) {
    switch (status) {
    case 408: case 429: case 500: case 502: case 503: case 504: return true;
    }
    switch (rc) {
    case CURLE_OPERATION_TIMEDOUT: case CURLE_RECV_ERROR: case CURLE_SEND_ERROR:
    case CURLE_PARTIAL_FILE: case CURLE_COULDNT_CONNECT: case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_GOT_NOTHING: return true;
    default: return false;
    }
}

} // namespace

struct HttpStream::Impl {
    struct Response {
        Impl& stream;
        Offset start;
        long status = 0;
        std::optional<Offset> length;
        std::optional<Range> range;
        std::string etag;
        std::string effective_url;
        bool encoded = false;
        bool invalid_header = false;
        bool headers_complete = false;
        bool acceptable = false;

        Response(Impl& owner, Offset offset) : stream(owner), start(offset) {}

        bool validate() {
            if (encoded || invalid_header) return false;
            if (start == 0) {
                if (status != 200) return false;
                stream.total = length;
                stream.identity = strong_etag(etag) ? etag : "";
                stream.resource_url = effective_url;
                if (stream.mode == Mode::finite && length && !stream.identity.empty() && !effective_url.empty()) {
                    std::lock_guard lock(stream.mutex);
                    stream.published = Resource{*length, stream.identity, effective_url};
                }
                return true;
            }
            return status == 206 && range && stream.total &&
                   range->first == start && range->total == *stream.total &&
                   range->last == *stream.total - 1 &&
                   (!length || *length == *stream.total - start) &&
                   etag == stream.identity && effective_url == stream.resource_url;
        }
    };

    std::string uri;
    Mode mode;
    unsigned retries;
    long stall_seconds;
    std::vector<unsigned char> buffer;
    std::size_t head = 0;
    std::size_t used = 0;
    std::optional<std::size_t> before_discontinuity;
    Offset received = 0;
    std::optional<Offset> total;
    std::string identity;
    std::string resource_url;
    std::atomic<bool> cancelled = false;
    mutable std::mutex mutex;
    std::condition_variable_any changed;
    Status status = Status::running;
    std::string message;
    std::optional<Resource> published;
    std::thread worker;

    Impl(std::string url, Mode stream_mode, std::size_t capacity, unsigned attempts, long stall,
         std::optional<RangeRequest> range)
        : uri(std::move(url)), mode(stream_mode), retries(attempts), stall_seconds(stall), buffer(capacity) {
        if (capacity == 0 || stall <= 0) throw std::invalid_argument("Invalid HTTP buffer or timeout");
        if (range) {
            if (mode != Mode::finite || !range->offset || range->offset >= range->resource.size ||
                !strong_etag(range->resource.etag) || range->resource.effective_url.empty()) {
                throw std::invalid_argument("Invalid verified HTTP range");
            }
            received = range->offset;
            total = range->resource.size;
            identity = range->resource.etag;
            resource_url = range->resource.effective_url;
            published = std::move(range->resource);
        }
        static const auto init = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (init != CURLE_OK) throw std::runtime_error("libcurl initialization failed");
        worker = std::thread([this] {
            try {
                run();
            } catch (const std::exception& e) {
                finish(Status::failed, e.what());
            }
        });
    }

    ~Impl() {
        cancel();
        worker.join();
    }

    void cancel() {
        {
            std::lock_guard lock(mutex);
            cancelled = true;
        }
        changed.notify_all();
    }

    void finish(Status result, std::string detail = {}) {
        {
            std::lock_guard lock(mutex);
            status = result;
            message = std::move(detail);
        }
        changed.notify_all();
    }

    struct Transfer {
        CURL* curl;
        Response response;
        std::chrono::steady_clock::time_point last_data = std::chrono::steady_clock::now();
        bool stalled = false;
    };

    static size_t headers(char* data, size_t size, size_t count, void* context) noexcept {
        auto& transfer = *static_cast<Transfer*>(context);
        auto& response = transfer.response;
        transfer.last_data = std::chrono::steady_clock::now();
        try {
            std::string_view line(data, size * count);
            if (line.starts_with("HTTP/")) {
                const auto space = line.find(' ');
                response.status = space == line.npos ? 0 : number(line.substr(space + 1, 3)).value_or(0);
                response.length.reset();
                response.range.reset();
                response.etag.clear();
                response.encoded = false;
                response.invalid_header = false;
                response.headers_complete = false;
                response.acceptable = false;
            } else if (trim(line).empty()) {
                response.headers_complete = true;
            } else if (!response.headers_complete) {
                const auto colon = line.find(':');
                if (colon != line.npos) {
                    std::string name(line.substr(0, colon));
                    for (auto& ch : name) {
                        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
                    }
                    const auto value = trim(line.substr(colon + 1));
                    if (name == "content-length") {
                        auto length = number(value);
                        response.invalid_header |= !length || (response.length && response.length != length);
                        response.length = length;
                    } else if (name == "content-range") {
                        response.invalid_header |= response.range.has_value();
                        response.range = parse_range(value);
                        response.invalid_header |= !response.range;
                    } else if (name == "etag") {
                        response.invalid_header |= !response.etag.empty();
                        response.etag = value;
                    } else if (name == "content-encoding") {
                        response.encoded |= value != "identity";
                    }
                }
            }
            return size * count;
        } catch (...) {
            return 0;
        }
    }

    static size_t write(char* data, size_t size, size_t count, void* context) noexcept {
        auto& transfer = *static_cast<Transfer*>(context);
        auto& response = transfer.response;
        auto& stream = response.stream;
        try {
            const auto length = size * count;
            transfer.last_data = std::chrono::steady_clock::now();
            if (response.status < 200 || response.status >= 300) return length;
            if (!response.acceptable) {
                char* url = nullptr;
                curl_easy_getinfo(transfer.curl, CURLINFO_EFFECTIVE_URL, &url);
                if (url) response.effective_url = url;
                response.acceptable = response.headers_complete && response.validate();
                if (!response.acceptable) return 0;
            }
            if (stream.total && length > *stream.total - stream.received) return 0;
            std::size_t written = 0;
            std::unique_lock lock(stream.mutex);
            while (written < length) {
                stream.changed.wait(lock, [&] {
                    return stream.cancelled || stream.used < stream.buffer.size();
                });
                if (stream.cancelled) return 0;
                const auto tail = (stream.head + stream.used) % stream.buffer.size();
                const auto available = stream.buffer.size() - stream.used;
                const auto copy = std::min({available, stream.buffer.size() - tail, length - written});
                std::memcpy(stream.buffer.data() + tail, data + written, copy);
                written += copy;
                stream.used += copy;
                stream.received += copy;
                stream.changed.notify_all();
            }
            // libcurl is blocked on this callback while the consumer queue is
            // full. That pause is backpressure, not origin inactivity.
            transfer.last_data = std::chrono::steady_clock::now();
            return length;
        } catch (...) {
            return 0;
        }
    }

    static int progress(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept {
        auto& transfer = *static_cast<Transfer*>(context);
        const auto& stream = transfer.response.stream;
        if (stream.cancelled) return 1;
        if (std::chrono::steady_clock::now() - transfer.last_data >= std::chrono::seconds(stream.stall_seconds)) {
            transfer.stalled = true;
            return 1;
        }
        return 0;
    }

    void run() {
        for (unsigned attempt = 0; !cancelled; ++attempt) {
            const auto connected_at = std::chrono::steady_clock::now();
            std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
            if (!curl) throw std::runtime_error("Could not allocate HTTP transfer");
            std::array<char, CURL_ERROR_SIZE> detail{};
            auto* handle = curl.get();
            Transfer transfer{handle, {*this, received}};
            curl_easy_setopt(handle, CURLOPT_URL, uri.c_str());
            curl_easy_setopt(handle, CURLOPT_PROTOCOLS_STR, "http,https");
            curl_easy_setopt(handle, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
            curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(handle, CURLOPT_MAXREDIRS, 5L);
            curl_easy_setopt(handle, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
            curl_easy_setopt(handle, CURLOPT_FAILONERROR, 1L);
            curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 5L);
            curl_easy_setopt(handle, CURLOPT_ERRORBUFFER, detail.data());
            curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, &headers);
            curl_easy_setopt(handle, CURLOPT_HEADERDATA, &transfer);
            curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, &write);
            curl_easy_setopt(handle, CURLOPT_WRITEDATA, &transfer);
            curl_easy_setopt(handle, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(handle, CURLOPT_XFERINFOFUNCTION, &progress);
            curl_easy_setopt(handle, CURLOPT_XFERINFODATA, &transfer);

            std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> request_headers(nullptr, curl_slist_free_all);
            if (received) {
                const auto range = std::to_string(received) + "-";
                curl_easy_setopt(handle, CURLOPT_RANGE, range.c_str());
                request_headers.reset(curl_slist_append(nullptr, ("If-Range: " + identity).c_str()));
                if (!request_headers) throw std::bad_alloc();
                curl_easy_setopt(handle, CURLOPT_HTTPHEADER, request_headers.get());
            }
            const auto result = curl_easy_perform(handle);
            const auto code = transfer.response.status;
            if (cancelled) break;
            if (result == CURLE_OK && code == 200 && transfer.response.headers_complete &&
                !received && !transfer.response.acceptable) {
                transfer.response.acceptable = transfer.response.validate();
            }
            const bool complete = result == CURLE_OK && transfer.response.acceptable &&
                                  (!total || received == *total);
            if (mode == Mode::finite && complete) {
                finish(Status::eof);
                return;
            }

            // An established broadcast gets a fresh recovery budget after a
            // later disconnect. Short failing responses still exhaust retries.
            if (mode == Mode::live && received >= 64 * 1024 && retries > 0 &&
                std::chrono::steady_clock::now() - connected_at >= std::chrono::seconds(30)) {
                attempt = 0;
            }
            const bool can_resume = mode == Mode::live || !received ||
                                    (total && received < *total && !identity.empty());
            if (attempt >= retries || !can_resume ||
                (!transfer.stalled && !transient(result, code) && !(mode == Mode::live && complete))) {
                auto failure = "HTTP " + std::to_string(code) + " at byte " + std::to_string(received);
                if (transfer.stalled) failure += ": no data for " + std::to_string(stall_seconds) + " s";
                else if (detail[0]) failure += ": " + std::string(detail.data());
                finish(Status::failed, std::move(failure));
                return;
            }

            std::unique_lock lock(mutex);
            if (mode == Mode::live && received) {
                changed.wait(lock, [&] { return cancelled || !before_discontinuity; });
                if (cancelled) break;
                before_discontinuity = used;
                received = 0;
                total.reset();
                changed.notify_all();
            }
            changed.wait_for(lock, std::chrono::milliseconds(250u << std::min(attempt, 5u)),
                             [&] { return cancelled.load(); });
        }
        finish(Status::cancelled);
    }
};

HttpStream::HttpStream(std::string uri, Mode mode, std::size_t capacity,
                       unsigned retries, long stall_seconds, std::optional<RangeRequest> range)
    : impl_(std::make_unique<Impl>(std::move(uri), mode, capacity, retries, stall_seconds, std::move(range))) {}

HttpStream::~HttpStream() = default;

void HttpStream::cancel() { impl_->cancel(); }

std::string HttpStream::error() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->message;
}

std::optional<HttpStream::Resource> HttpStream::resource() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->published;
}

HttpStream::Read HttpStream::read(std::size_t max, std::stop_token stop) {
    if (!max) throw std::invalid_argument("Zero byte HTTP read");
    auto& stream = *impl_;
    std::unique_lock lock(stream.mutex);
    stream.changed.wait(lock, stop, [&] {
        return stream.cancelled || stream.used || stream.before_discontinuity ||
               stream.status != Status::running;
    });

    Read result;
    if (stop.stop_requested() || stream.cancelled) {
        result.status = Status::cancelled;
        return result;
    }
    if (stream.before_discontinuity == 0) {
        result.discontinuity = true;
        stream.before_discontinuity.reset();
    }
    const auto count = std::min({max, stream.used, stream.before_discontinuity.value_or(stream.used)});
    const auto first = std::min(count, stream.buffer.size() - stream.head);
    result.bytes.resize(count);
    if (count) {
        std::memcpy(result.bytes.data(), stream.buffer.data() + stream.head, first);
        std::memcpy(result.bytes.data() + first, stream.buffer.data(), count - first);
    }
    stream.head = (stream.head + count) % stream.buffer.size();
    stream.used -= count;
    if (stream.before_discontinuity) *stream.before_discontinuity -= count;
    if (!stream.used && !stream.before_discontinuity) result.status = stream.status;
    stream.changed.notify_all();
    return result;
}

} // namespace sutge
