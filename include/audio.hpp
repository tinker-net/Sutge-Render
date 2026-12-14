#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>

namespace sutge {

enum class DsdOutput { disabled, native, dop };
enum class AudioResult { eof, cancelled, error };

struct AudioSource {
    std::string uri;
    bool live = false;
    std::int64_t start_us = 0;
    std::uint64_t id = 0;
    std::shared_ptr<const std::string> metadata{};
};

struct AudioOptions {
    std::string device;
    DsdOutput dsd = DsdOutput::disabled;
    unsigned buffer_ms = 220;
    unsigned period_ms = 20;
    unsigned http_stall_seconds = 10;
    unsigned http_retries = 5;
};

void validate_audio_options(const AudioOptions& options);

struct AudioOutputStatus {
    std::string device;
    std::string format;
    unsigned rate = 0;
    unsigned channels = 0;
    std::uint64_t buffer_frames = 0;
    std::uint64_t period_frames = 0;
    bool can_pause = false;
};

struct AudioProgress {
    std::string uri;
    std::uint64_t track = 0;
    std::int64_t elapsed_us = 0;
    std::int64_t duration_us = -1;
    unsigned xruns = 0;
    AudioOutputStatus output;
    bool live = false;
    std::uint64_t source_id = 0;
    std::shared_ptr<const std::string> metadata{};
};

// One audio output and one active playback thread. The caller runs play() on
// that thread and may replace the prefetched successor from another thread.
class AudioSession {
public:
    explicit AudioSession(AudioOptions options);
    ~AudioSession();

    AudioSession(const AudioSession&) = delete;
    AudioSession& operator=(const AudioSession&) = delete;

    void set_next(std::string uri);
    void set_next(AudioSource source);
    void set_paused(bool paused);
    AudioResult play(std::string uri, std::stop_token stop,
                     const std::function<void(const AudioProgress&)>& progress,
                     std::string& error);
    AudioResult play(AudioSource source, std::stop_token stop,
                     const std::function<void(const AudioProgress&)>& progress,
                     std::string& error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sutge
