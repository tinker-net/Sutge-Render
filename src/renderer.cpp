#include "renderer.hpp"

#include <condition_variable>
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
    Playback(AudioOptions options, std::string first) : session(std::move(options)), uri(std::move(first)) {}
    AudioSession session;
    std::string uri;
    std::stop_source stop;
};

} // namespace

struct Renderer::Impl {
    std::filesystem::path configuration;
    std::mutex actions;
    mutable std::mutex mutex;
    std::condition_variable_any changed;
    RendererStatus snapshot;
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
            if (progress.uri == snapshot.next.uri) {
                snapshot.current = std::exchange(snapshot.next, {});
            } else {
                snapshot.current = {progress.uri, {}};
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
            const auto result = playback->session.play(playback->uri, playback->stop.get_token(),
                [&](const AudioProgress& progress) { on_progress(playback, progress); }, error);
            std::lock_guard lock(mutex);
            if (active != playback) continue;
            snapshot.state = result == AudioResult::error ? State::failed : State::stopped;
            snapshot.error = std::move(error);
            active.reset();
        }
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
    impl_->snapshot.current = std::move(media);
    if (!impl_->snapshot.current.uri.empty()) impl_->snapshot.state = State::stopped;
}

void Renderer::queue(Media media) {
    validate_media(media);
    if (media.uri.empty()) media.metadata.clear();
    std::lock_guard actions(impl_->actions);
    std::shared_ptr<Playback> playback;
    const auto uri = media.uri;
    {
        std::lock_guard lock(impl_->mutex);
        if (!uri.empty() && impl_->snapshot.current.uri.empty()) {
            throw std::invalid_argument("Load a current track before queuing the next one");
        }
        impl_->snapshot.next = std::move(media);
        playback = impl_->active;
    }
    if (playback) playback->session.set_next(uri);
}

bool Renderer::play() {
    std::lock_guard actions(impl_->actions);
    Media current, next;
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
    }
    if (current.uri.empty()) return false;
    auto playback = std::make_shared<Playback>(settings().audio, current.uri);
    if (!next.uri.empty()) playback->session.set_next(next.uri);
    std::shared_ptr<Playback> replaced;
    {
        std::lock_guard lock(impl_->mutex);
        impl_->snapshot.progress = {};
        impl_->snapshot.error.clear();
        impl_->snapshot.state = State::buffering;
        impl_->active = playback;
        replaced = std::exchange(impl_->waiting, playback);
    }
    impl_->changed.notify_all();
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

void Renderer::stop() {
    std::scoped_lock lock(impl_->actions, impl_->mutex);
    impl_->cancel();
    impl_->snapshot.state = impl_->snapshot.current.uri.empty() ? State::empty : State::stopped;
    impl_->snapshot.error.clear();
    impl_->snapshot.progress = {};
}

RendererStatus Renderer::status() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->snapshot;
}

Settings Renderer::settings() const { return load_settings(impl_->configuration); }

} // namespace sutge
