#include "audio_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace sutge {
namespace {

using audio::Block;
using audio::Format;

constexpr auto position_interval = std::chrono::milliseconds(25);

struct Cancelled {};

class DecodedTrack {
public:
    explicit DecodedTrack(AudioSource source) : source_(std::move(source)) {}

    void start(const AudioOptions& options) {
        if (worker_.joinable()) return;
        worker_ = std::jthread([this, options](std::stop_token stop) {
            try {
                audio::decode(source_, options.dsd != DsdOutput::disabled, stop, [&](Block block) {
                    std::unique_lock lock(mutex_);
                    if (!changed_.wait(lock, stop, [&] { return has_room(); })) {
                        throw Cancelled{};
                    }
                    if (stop.stop_requested()) throw Cancelled{};
                    queued_us_ += block_us(block);
                    queue_.push_back(std::move(block));
                    changed_.notify_all();
                }, options.http_retries, options.http_stall_seconds);
            } catch (const Cancelled&) {
            } catch (...) {
                failure_ = std::current_exception();
            }
            {
                std::lock_guard lock(mutex_);
                done_ = true;
            }
            changed_.notify_all();
        });
    }

    const AudioSource& source() const { return source_; }
    void cancel() { worker_.request_stop(); }

    bool finished() {
        std::lock_guard lock(mutex_);
        return done_ && !failure_;
    }

    std::optional<Block> pop(std::stop_token stop, const std::function<void()>& while_waiting = {}) {
        std::unique_lock lock(mutex_);
        const auto ready = [&] { return done_ || !queue_.empty(); };
        if (while_waiting) {
            while (!stop.stop_requested() && !changed_.wait_for(lock, stop, position_interval, ready)) {
                if (stop.stop_requested()) break;
                lock.unlock();
                while_waiting();
                lock.lock();
            }
        } else {
            changed_.wait(lock, stop, ready);
        }
        if (stop.stop_requested()) throw Cancelled{};
        if (!queue_.empty()) {
            auto result = std::move(queue_.front());
            queue_.pop_front();
            queued_us_ -= block_us(result);
            changed_.notify_all();
            return result;
        }
        if (done_ && failure_) std::rethrow_exception(failure_);
        return std::nullopt;
    }

    // Size the queue by time, not blocks: a 4096-frame block lasts 93 ms
    // at 44.1 kHz but 1.5 ms at DSD512. The next track opens only after the
    // current HTTP response ends (Audirvana serves one stream at a time), so
    // this queue plus the ALSA buffer is the whole margin for opening it.
    static constexpr std::int64_t target_us = 2'000'000;
    static constexpr std::size_t min_blocks = 16;

private:
    static std::int64_t block_us(const Block& block) {
        const auto frame = block.format.frame_bytes();
        if (!frame || !block.format.rate) return 0;
        const auto frames = static_cast<std::int64_t>(block.samples.size() / frame);
        return frames * 1'000'000 / block.format.rate;
    }
    bool has_room() const { return queue_.size() < min_blocks || queued_us_ < target_us; }

    AudioSource source_;
    std::int64_t queued_us_ = 0;
    std::mutex mutex_;
    std::condition_variable_any changed_;
    std::deque<Block> queue_;
    std::exception_ptr failure_;
    bool done_ = false;
    std::jthread worker_;
};

struct Boundary {
    std::int64_t start;
    std::int64_t start_us;
    AudioProgress progress;
};

class Timeline {
public:
    explicit Timeline(const std::function<void(const AudioProgress&)>& report) : report_(report) {}

    void add(std::int64_t start, AudioProgress progress) {
        entries_.push_back({start, progress.elapsed_us, std::move(progress)});
    }

    void reset() {
        entries_.clear();
        reported_frames_ = 0;
        last_track_ = 0;
    }

    void update(std::int64_t rendered, unsigned rate, unsigned xruns, bool force = false) {
        while (entries_.size() > 1 && entries_[1].start <= rendered) {
            entries_.pop_front();
        }
        if (entries_.empty() || rendered < entries_.front().start) return;
        auto& current = entries_.front();
        const auto frames = rendered - current.start;
        const auto first = current.progress.track != last_track_;
        if (first || force || frames - reported_frames_ >= rate / 20) {
            reported_frames_ = frames;
            last_track_ = current.progress.track;
            current.progress.xruns = xruns;
            current.progress.elapsed_us = current.start_us + frames / rate * 1000000 + frames % rate * 1000000 / rate;
            if (report_) report_(current.progress);
        }
    }

private:
    const std::function<void(const AudioProgress&)>& report_;
    std::deque<Boundary> entries_;
    std::int64_t reported_frames_ = 0;
    std::uint64_t last_track_ = 0;
};

} // namespace

void validate_audio_options(const AudioOptions& options) {
    if (!options.device.starts_with("hw:") || options.device.size() == 3) {
        throw std::invalid_argument("Selecciona un dispositivo ALSA hw:");
    }
    if (options.period_ms < 5 || options.period_ms > 200 ||
        options.buffer_ms < 20 || options.buffer_ms > 2000 ||
        options.buffer_ms < 2 * options.period_ms) {
        throw std::invalid_argument("El búfer debe estar entre 20 y 2000 ms y contener al menos dos períodos de 5 a 200 ms");
    }
    if (options.http_stall_seconds < 1 || options.http_stall_seconds > 60 || options.http_retries > 10) {
        throw std::invalid_argument("La espera HTTP debe estar entre 1 y 60 s y los reintentos entre 0 y 10");
    }
}

struct AudioSession::Impl {
    AudioOptions options;
    std::mutex mutex;
    std::mutex pause_mutex;
    std::condition_variable_any pause_changed;
    std::shared_ptr<DecodedTrack> current;
    std::shared_ptr<DecodedTrack> next;
    bool running = false;
    bool paused = false;

    explicit Impl(AudioOptions output) : options(std::move(output)) {
        validate_audio_options(options);
    }

    // Let the current decoder close its HTTP stream before opening the next
    // resource. The decoded queue and ALSA still hold the current track's tail.
    void prefetch() {
        if (current && next && !current->source().live && !next->source().live &&
            current->source().uri != next->source().uri && current->finished()) {
            next->start(options);
        }
    }

    struct ReadyTrack {
        std::shared_ptr<DecodedTrack> track;
        std::optional<Block> first;
    };

    ReadyTrack take_next(std::stop_token stop, const std::function<void()>& while_waiting) {
        for (;;) {
            std::shared_ptr<DecodedTrack> candidate;
            {
                std::lock_guard lock(mutex);
                current.reset();
                candidate = next;
                if (candidate) candidate->start(options);
            }
            if (!candidate) return {};
            std::optional<Block> first;
            std::exception_ptr error;
            try {
                first = candidate->pop(stop, while_waiting);
            } catch (const Cancelled&) {
                throw;
            } catch (...) {
                error = std::current_exception();
            }
            {
                std::lock_guard lock(mutex);
                if (candidate != next) continue;
                next.reset();
            }
            if (error) std::rethrow_exception(error);
            return {std::move(candidate), std::move(first)};
        }
    }

    void run(AudioSource source, std::stop_token stop,
             const std::function<void(const AudioProgress&)>& report) {
        audio::AlsaOutput output(options.device);
        Timeline timeline(report);
        std::optional<Format> active_format;
        auto track = std::make_shared<DecodedTrack>(std::move(source));
        track->start(options);
        auto first = track->pop(stop);
        std::uint64_t sequence = 0;
        std::chrono::steady_clock::time_point next_report{};

        const auto report_position = [&] {
            const auto now = std::chrono::steady_clock::now();
            if (now >= next_report && output.submitted() > 0) {
                timeline.update(output.played(), output.rate(), output.xruns());
                next_report = now + position_interval;
            }
        };
        const std::function<void()> pump_output = [&] {
            std::unique_lock lock(pause_mutex);
            if (paused && !stop.stop_requested()) {
                const bool suspended = output.pause();
                pause_changed.wait(lock, stop, [&] { return !paused; });
                if (suspended && !stop.stop_requested()) output.unpause();
            }
            lock.unlock();
            report_position();
        };
        const auto drain = [&] {
            pump_output();
            output.drain(stop, report_position);
            if (stop.stop_requested()) throw Cancelled{};
            timeline.update(output.submitted(), output.rate(), output.xruns(), true);
        };

        while (track && !stop.stop_requested()) {
            if (!first) throw std::runtime_error("No decoded audio frames");
            auto format = first->format;
            if (active_format != format) {
                if (active_format) drain();
                output.configure(format, options);
                active_format = format;
                timeline.reset();
            }
            next_report = {};
            timeline.add(output.submitted(),
                         {track->source().uri, ++sequence, first->start_us, first->duration_us,
                          output.xruns(), output.status(), track->source().live,
                          track->source().id, track->source().metadata});
            {
                std::lock_guard lock(mutex);
                current = track;
                prefetch();
            }

            std::array<unsigned char, 8> partial{};
            std::size_t carried = 0;
            const auto pop = [&] {
                try {
                    auto block = track->pop(stop, pump_output);
                    if (block && track->finished()) {
                        std::lock_guard lock(mutex);
                        prefetch();
                    }
                    return block;
                } catch (const Cancelled&) {
                    throw;
                } catch (...) {
                    const auto failure = std::current_exception();
                    // Finish the already valid tail even when transport or
                    // decoding fails after the last block was submitted.
                    try {
                        drain();
                    } catch (const Cancelled&) {
                        throw;
                    } catch (...) {
                    }
                    std::rethrow_exception(failure);
                }
            };
            for (auto block = std::move(first); block; block = pop()) {
                if (block->discontinuity) {
                    if (carried || block->format != format) {
                        drain();
                        format = block->format;
                        output.configure(format, options);
                        active_format = format;
                        timeline.reset();
                        timeline.add(0, {track->source().uri, sequence, 0, -1,
                                         output.xruns(), output.status(), true,
                                         track->source().id, track->source().metadata});
                    }
                    carried = 0;
                }
                if (block->format != format) throw std::runtime_error("Audio format changed within track");
                const auto alignment = output.group() * format.frame_bytes();
                if (alignment == 0 || alignment > partial.size()) {
                    throw std::runtime_error("Unsupported device frame alignment");
                }
                auto samples = std::span<const unsigned char>(block->samples);
                if (carried) {
                    const auto fill = std::min(alignment - carried, samples.size());
                    std::copy_n(samples.begin(), fill, partial.begin() + carried);
                    carried += fill;
                    if (carried != alignment) continue;
                    output.write(std::span(partial).first(alignment), stop, pump_output);
                    samples = samples.subspan(fill);
                }
                const auto aligned = samples.size() / alignment * alignment;
                if (aligned) output.write(samples.first(aligned), stop, pump_output);
                const auto tail = samples.subspan(aligned);
                std::copy(tail.begin(), tail.end(), partial.begin());
                carried = tail.size();
                if (stop.stop_requested()) throw Cancelled{};
            }
            if (carried) {
                if (format.encoding != audio::Encoding::dsd || carried % format.channels) {
                    throw std::runtime_error("Track ends with an incomplete source frame");
                }
                // Finish the final hardware word with DSD silence, without
                // altering any received sample or consuming the next track.
                const auto size = output.group() * format.channels;
                if (snd_pcm_format_set_silence(SND_PCM_FORMAT_DSD_U8, partial.data() + carried,
                                               size - carried) < 0) {
                    throw std::runtime_error("Could not complete the final DSD output word");
                }
                output.write(std::span(partial).first(size), stop, pump_output);
            }
            ReadyTrack successor;
            try {
                successor = take_next(stop, pump_output);
            } catch (const Cancelled&) {
                throw;
            } catch (...) {
                // A failed preload must not discard the current track's audible tail.
                drain();
                throw;
            }
            if (!successor.track) {
                // NextURI can arrive while the current hardware buffer drains.
                drain();
                active_format.reset();
                successor = take_next(stop, {});
            }
            track = std::move(successor.track);
            first = std::move(successor.first);
        }
        if (stop.stop_requested()) throw Cancelled{};
        if (active_format) drain();
    }
};

AudioSession::AudioSession(AudioOptions options) : impl_(std::make_unique<Impl>(std::move(options))) {}
AudioSession::~AudioSession() = default;

void AudioSession::set_next(std::string uri) {
    set_next(AudioSource{std::move(uri)});
}

void AudioSession::set_next(AudioSource source) {
    auto successor = source.uri.empty() ? nullptr : std::make_shared<DecodedTrack>(std::move(source));
    {
        std::lock_guard lock(impl_->mutex);
        std::swap(impl_->next, successor);
        if (successor) successor->cancel();
        impl_->prefetch();
    }
}

void AudioSession::set_paused(bool paused) {
    {
        std::lock_guard lock(impl_->pause_mutex);
        impl_->paused = paused;
    }
    impl_->pause_changed.notify_all();
}

AudioResult AudioSession::play(std::string uri, std::stop_token stop,
                               const std::function<void(const AudioProgress&)>& progress,
                               std::string& error) {
    return play(AudioSource{std::move(uri)}, stop, progress, error);
}

AudioResult AudioSession::play(AudioSource source, std::stop_token stop,
                               const std::function<void(const AudioProgress&)>& progress,
                               std::string& error) {
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->running) {
            error = "An audio session is already running";
            return AudioResult::error;
        }
        set_paused(false);
        impl_->running = true;
    }

    error.clear();
    auto result = AudioResult::eof;
    try {
        if (stop.stop_requested()) throw Cancelled{};
        impl_->run(std::move(source), stop, progress);
    } catch (const Cancelled&) {
        result = AudioResult::cancelled;
    } catch (const std::exception& e) {
        error = e.what();
        result = stop.stop_requested() ? AudioResult::cancelled : AudioResult::error;
    } catch (...) {
        error = "Unhandled audio callback failure";
        result = AudioResult::error;
    }
    std::shared_ptr<DecodedTrack> current, pending;
    {
        std::lock_guard lock(impl_->mutex);
        current = std::move(impl_->current);
        pending = std::move(impl_->next);
        impl_->running = false;
    }
    if (current) current->cancel();
    if (pending) pending->cancel();
    return result;
}

} // namespace sutge
