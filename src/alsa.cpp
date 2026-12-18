#include "audio_internal.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace sutge::audio {
namespace {

void check(int result, std::string_view action) {
    if (result < 0) throw std::runtime_error(std::string(action) + ": " + snd_strerror(result));
}

int select_format(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, OutputFormat format,
                  const AudioOptions& options) {
    int result = snd_pcm_hw_params_any(pcm, params);
    if (result < 0) return result;
    result = snd_pcm_hw_params_set_rate_resample(pcm, params, 0);
    if (result < 0) return result;
    result = snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (result < 0) return result;
    result = snd_pcm_hw_params_set_format(pcm, params, format.alsa);
    if (result < 0) return result;
    result = snd_pcm_hw_params_set_channels(pcm, params, format.channels);
    if (result < 0) return result;
    result = snd_pcm_hw_params_set_rate(pcm, params, format.rate, 0);
    if (result < 0) return result;
    unsigned buffer_us = options.buffer_ms * 1000;
    unsigned period_us = options.period_ms * 1000;
    result = snd_pcm_hw_params_set_buffer_time_near(pcm, params, &buffer_us, nullptr);
    if (result < 0) return result;
    result = snd_pcm_hw_params_set_period_time_near(pcm, params, &period_us, nullptr);
    if (result < 0) return result;
    return snd_pcm_hw_params(pcm, params);
}

} // namespace

AlsaOutput::AlsaOutput(std::string device) : device_(std::move(device)) {}

AlsaOutput::~AlsaOutput() {
    if (pcm_) {
        snd_pcm_drop(pcm_);
        snd_pcm_close(pcm_);
    }
}

void AlsaOutput::configure(Format source, const AudioOptions& options) {
    if (pcm_) {
        snd_pcm_close(pcm_);
        pcm_ = nullptr;
    }
    const auto formats = output_formats(source, options.dsd);
    if (formats.empty()) throw std::runtime_error("No exact output format is available for this track");
    check(snd_pcm_open(&pcm_, device_.c_str(), SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK),
          "Opening ALSA device");
    snd_pcm_hw_params_t* params;
    snd_pcm_hw_params_alloca(&params);
    int result = -EINVAL;
    for (const auto& candidate : formats) {
        result = select_format(pcm_, params, candidate, options);
        if (result >= 0) {
            actual_ = candidate;
            break;
        }
    }
    check(result, "Selecting exact ALSA rate, format and channels");
    snd_pcm_uframes_t period, capacity;
    check(snd_pcm_get_params(pcm_, &capacity, &period), "Reading ALSA buffering");
    status_ = {device_, snd_pcm_format_name(actual_.alsa), actual_.rate, actual_.channels, capacity, period,
               snd_pcm_hw_params_can_pause(params) != 0};
    snd_pcm_sw_params_t* sw;
    snd_pcm_sw_params_alloca(&sw);
    check(snd_pcm_sw_params_current(pcm_, sw), "Reading ALSA software parameters");
    check(snd_pcm_sw_params_set_start_threshold(pcm_, sw, std::min(capacity, period * 2)),
          "Setting ALSA start threshold");
    check(snd_pcm_sw_params_set_avail_min(pcm_, sw, period), "Setting ALSA wake threshold");
    check(snd_pcm_sw_params(pcm_, sw), "Applying ALSA software parameters");
    check(snd_pcm_prepare(pcm_), "Preparing ALSA device");
    source_ = source;
    submitted_ = 0;
    played_ = 0;
    marker_ = false;
}

void AlsaOutput::write(std::span<const unsigned char> input, std::stop_token stop,
                       const std::function<void()>& on_write) {
    std::vector<unsigned char> bytes;
    if (actual_.packing != Packing::pcm32) {
        bytes = pack(input, source_, actual_, marker_);
        input = bytes;
    }
    const auto frame_bytes = actual_.sample_bytes * actual_.channels;
    auto frames = input.size() / frame_bytes;
    std::size_t offset = 0;
    while (frames && !stop.stop_requested()) {
        on_write();
        if (stop.stop_requested()) return;
        const auto written = snd_pcm_writei(pcm_, input.data() + offset * frame_bytes, frames);
        if (written == -EAGAIN || written == 0) {
            const auto ready = snd_pcm_wait(pcm_, 50);
            if (ready != -EPIPE && ready != -ESTRPIPE && ready != -EINTR) check(ready, "Waiting for ALSA");
        } else if (written == -EPIPE) {
            ++xruns_;
            // Surface every underrun in the service log; it is audible.
            std::cerr << "ALSA underrun #" << xruns_ << " on " << device_ << '\n';
            played_ = submitted_;
            check(snd_pcm_prepare(pcm_), "Recovering ALSA underrun");
        } else if (written == -ESTRPIPE) {
            int resumed;
            do {
                resumed = snd_pcm_resume(pcm_);
                if (resumed == -EAGAIN) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            } while (resumed == -EAGAIN && !stop.stop_requested());
            if (!stop.stop_requested()) check(resumed, "Resuming ALSA");
        } else if (written != -EINTR) {
            check(written, "Writing ALSA samples");
            offset += written;
            frames -= written;
            submitted_ += written;
            on_write();
        }
    }
}

bool AlsaOutput::pause() {
    if (snd_pcm_state(pcm_) != SND_PCM_STATE_RUNNING) return false;
    const auto result = snd_pcm_pause(pcm_, 1);
    if (result == -EPIPE) return false;
    check(result, "Pausing ALSA");
    return true;
}

void AlsaOutput::unpause() { check(snd_pcm_pause(pcm_, 0), "Resuming ALSA playback"); }

std::int64_t AlsaOutput::played() {
    snd_pcm_sframes_t delay = 0;
    if (snd_pcm_delay(pcm_, &delay) >= 0) {
        played_ = std::max(played_, submitted_ - std::max<snd_pcm_sframes_t>(0, delay));
    } else if (snd_pcm_state(pcm_) == SND_PCM_STATE_XRUN) {
        played_ = submitted_;
    }
    return played_;
}

void AlsaOutput::drain(std::stop_token stop, const std::function<void()>& on_wait) {
    while (!stop.stop_requested()) {
        const auto result = snd_pcm_drain(pcm_);
        if (result == 0) return;
        if (result != -EAGAIN && result != -EINTR) check(result, "Draining ALSA");
        // The device is opened non-blocking: the kernel then answers -EAGAIN
        // while draining and still after the stream has drained to SETUP.
        // Completion must be read from the state, or this never returns.
        if (result == -EAGAIN && snd_pcm_state(pcm_) != SND_PCM_STATE_DRAINING) return;
        on_wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

} // namespace sutge::audio
