#pragma once

#include "settings.hpp"
#include "transport.hpp"

#include <filesystem>
#include <memory>

namespace sutge {

struct Media {
    std::string uri;
    std::string metadata;
    bool live = false;
    std::uint64_t id = 0;
};

struct RendererStatus {
    State state = State::empty;
    Media current;
    Media next;
    AudioProgress progress;
    std::string error;
    bool has_previous = false;
};

enum class SeekResult { accepted, no_track, unsupported, out_of_range };

class Renderer {
public:
    explicit Renderer(std::filesystem::path configuration);
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    void load(Media media);
    void queue(Media media);
    bool play();
    bool pause();
    SeekResult seek(std::int64_t target_us);
    bool skip(bool backwards);
    void stop();
    RendererStatus status() const;
    Settings settings() const;
    Settings control_settings() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sutge
