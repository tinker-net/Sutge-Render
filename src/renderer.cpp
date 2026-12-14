#include "renderer.hpp"

#include <condition_variable>
#include <iostream>
#include <thread>
#include <utility>

namespace sutge {
namespace {

void validate_media(const Media& media) {
    if (!media.uri.empty() && !media.uri.starts_with("http://") && !media.uri.starts_with("https://")) {
        throw std::invalid_argument("Expected an HTTP(S) media URI");
    }
    if (media.uri.size() > 8192 || media.metadata.size() > 128 * 1024) {
        throw std::invalid_argument("Media URI or metadata exceeds the supported size");
    }
}

struct Playback {
    Playback(Settings output, AudioSource first)
        : settings(std::move(output)), session(settings.audio), source(std::move(first)) {}
    Settings settings;
    AudioSession session;
    AudioSource source;
    std::stop_source stop;
};

AudioSource audio_source(const Media& media, std::int64_t offset = 0) {
    return {media.uri, media.live, offset, media.id, std::make_shared<const std::string>(media.metadata)};
}

} // namespace

struct Renderer::Impl {
    std::filesystem::path configuration;
    std::mutex actions;
    mutable std::mutex mutex;
    std::condition_variable_any changed;
    RendererStatus snapshot;
    Media previous;
    std::uint64_t next_id = 0;
    std::int64_t pending_offset = 0;
    std::shared_ptr<Playback> active;
    std::shared_ptr<Playback> waiting;
    std::jthread worker;

    explicit Impl(std::filesystem::path config)
        : configuration(std::move(config)), worker([this](std::stop_token stop) { run(stop); }) {}

    ~Impl() {
        {
            std::lock_guard lock(mutex);
            cancel();
        }
        worker.request_stop();
    }

    // Caller holds mutex. The worker keeps the old session until it has stopped.
    void cancel() {
        if (active) active->stop.request_stop();
        active.reset();
    }

    void on_progress(const std::shared_ptr<Playback>& playback, const AudioProgress& progress) {
        std::lock_guard lock(mutex);
        if (active != playback) return;
        if (progress.track != snapshot.progress.track && progress.track > 1) {
            previous = snapshot.current;
            snapshot.has_previous = !previous.uri.empty();
            if (progress.source_id == snapshot.next.id && progress.source_id) {
                snapshot.current = std::exchange(snapshot.next, {});
            } else {
                snapshot.current = {progress.uri, progress.metadata ? *progress.metadata : "",
                                    progress.live, progress.source_id};
            }
        }
        snapshot.progress = progress;
        if (snapshot.state != State::paused) snapshot.state = State::playing;
    }

    void run(std::stop_token stop) {
        while (!stop.stop_requested()) {
            std::shared_ptr<Playback> playback;
            {
                std::unique_lock lock(mutex);
                if (!changed.wait(lock, stop, [&] { return waiting != nullptr; })) return;
                playback = std::exchange(waiting, nullptr);
            }
            if (playback->stop.stop_requested()) continue;
            std::string error;
            const auto result = playback->session.play(playback->source, playback->stop.get_token(),
                [&](const AudioProgress& progress) { on_progress(playback, progress); }, error);
            std::lock_guard lock(mutex);
            if (active != playback) continue;
            snapshot.state = result == AudioResult::error ? State::failed : State::stopped;
            if (result == AudioResult::error) std::cerr << "Sutge-Render audio: " << error << '\n';
            snapshot.error = std::move(error);
            active.reset();
        }
    }

    // Transport commands serialize through actions; audio callbacks only take mutex.
    void start(Media current, Media next, Media prior, Settings settings, std::int64_t offset) {
        auto playback = std::make_shared<Playback>(std::move(settings), audio_source(current, offset));
        std::shared_ptr<Playback> replaced;
        {
            std::lock_guard lock(mutex);
            cancel();
            snapshot.current = std::move(current);
            snapshot.next = next;
            previous = std::move(prior);
            snapshot.has_previous = !previous.uri.empty();
            pending_offset = 0;
            snapshot.progress = {};
            snapshot.progress.elapsed_us = offset;
            snapshot.error.clear();
            snapshot.state = State::buffering;
            active = playback;
        }
        try {
            if (!next.uri.empty()) playback->session.set_next(audio_source(next));
        } catch (...) {
            std::lock_guard lock(mutex);
            cancel();
            snapshot.state = State::failed;
            snapshot.error = "Unable to start next-track prefetch";
            throw;
        }
        {
            std::lock_guard lock(mutex);
            replaced = std::exchange(waiting, playback);
        }
        changed.notify_all();
    }
};

Renderer::Renderer(std::filesystem::path configuration)
    : impl_(std::make_unique<Impl>(std::move(configuration))) {}
Renderer::~Renderer() = default;

void Renderer::load(Media media) {
    validate_media(media);
    if (media.uri.empty()) media.metadata.clear();
    std::scoped_lock lock(impl_->actions, impl_->mutex);
    impl_->cancel();
    impl_->snapshot = {};
    impl_->previous = {};
    impl_->pending_offset = 0;
    if (!media.uri.empty()) media.id = ++impl_->next_id;
    impl_->snapshot.current = std::move(media);
    if (!impl_->snapshot.current.uri.empty()) impl_->snapshot.state = State::stopped;
}

void Renderer::queue(Media media) {
    validate_media(media);
    if (media.uri.empty()) media.metadata.clear();
    std::lock_guard actions(impl_->actions);
    std::shared_ptr<Playback> playback;
    AudioSource source;
    {
        std::lock_guard lock(impl_->mutex);
        if (!media.uri.empty() && impl_->snapshot.current.uri.empty()) {
            throw std::invalid_argument("Load a current track before queuing the next one");
        }
        if (!media.uri.empty()) media.id = ++impl_->next_id;
        source = audio_source(media);
        impl_->snapshot.next = std::move(media);
        playback = impl_->active;
    }
    if (playback) playback->session.set_next(source);
}

bool Renderer::play() {
    std::lock_guard actions(impl_->actions);
    Media current, next, prior;
    std::int64_t offset;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->active) {
            if (impl_->snapshot.state == State::paused) {
                impl_->active->session.set_paused(false);
                impl_->snapshot.state = State::playing;
            }
            return true;
        }
        current = impl_->snapshot.current;
        next = impl_->snapshot.next;
        prior = impl_->previous;
        offset = impl_->pending_offset;
    }
    if (current.uri.empty()) return false;
    impl_->start(std::move(current), std::move(next), std::move(prior), settings(), offset);
    return true;
}

bool Renderer::pause() {
    std::scoped_lock lock(impl_->actions, impl_->mutex);
    if (impl_->snapshot.state == State::paused) return true;
    if (!impl_->active || impl_->snapshot.state != State::playing ||
        !impl_->snapshot.progress.output.can_pause) return false;
    impl_->active->session.set_paused(true);
    impl_->snapshot.state = State::paused;
    return true;
}

SeekResult Renderer::seek(std::int64_t target_us) {
    std::lock_guard actions(impl_->actions);
    RendererStatus state;
    Media prior;
    std::optional<Settings> active_options;
    {
        std::lock_guard lock(impl_->mutex);
        state = impl_->snapshot;
        if (state.current.uri.empty()) return SeekResult::no_track;
        if (state.current.live) return SeekResult::unsupported;
        if (target_us < 0 || (target_us > 0 && state.progress.duration_us >= 0 &&
                             target_us >= state.progress.duration_us)) return SeekResult::out_of_range;
        if (!impl_->active || state.state == State::paused) {
            impl_->cancel();
            impl_->pending_offset = target_us;
            impl_->snapshot.progress.elapsed_us = target_us;
            return SeekResult::accepted;
        }
        prior = impl_->previous;
        active_options = impl_->active->settings;
    }
    impl_->start(std::move(state.current), std::move(state.next), std::move(prior), std::move(*active_options), target_us);
    return SeekResult::accepted;
}

bool Renderer::skip(bool backwards) {
    std::lock_guard actions(impl_->actions);
    Media target, next, prior;
    std::optional<Settings> active_options;
    {
        std::lock_guard lock(impl_->mutex);
        auto& state = impl_->snapshot;
        target = backwards ? impl_->previous : state.next;
        if (target.uri.empty()) return false;
        if (backwards) next = state.current;
        else prior = state.current;
        if (!impl_->active || state.state == State::paused) {
            impl_->cancel();
            state.current = std::move(target);
            state.next = std::move(next);
            impl_->previous = std::move(prior);
            state.has_previous = !impl_->previous.uri.empty();
            impl_->pending_offset = 0;
            state.progress = {};
            state.error.clear();
            if (state.state != State::paused) state.state = State::stopped;
            return true;
        }
        active_options = impl_->active->settings;
    }
    impl_->start(std::move(target), std::move(next), std::move(prior), std::move(*active_options), 0);
    return true;
}

void Renderer::stop() {
    std::scoped_lock lock(impl_->actions, impl_->mutex);
    impl_->cancel();
    impl_->snapshot.state = impl_->snapshot.current.uri.empty() ? State::empty : State::stopped;
    impl_->snapshot.error.clear();
    impl_->snapshot.progress = {};
    impl_->pending_offset = 0;
}

RendererStatus Renderer::status() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->snapshot;
}

Settings Renderer::settings() const { return load_settings(impl_->configuration); }

Settings Renderer::control_settings() const {
    auto configured = settings();
    std::lock_guard lock(impl_->mutex);
    if (impl_->active && impl_->active->settings.audio.device != configured.audio.device) {
        return impl_->active->settings;
    }
    return configured;
}

} // namespace sutge
