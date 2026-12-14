#pragma once

#include "settings.hpp"
#include "transport.hpp"

#include <filesystem>
#include <memory>

namespace sutge {

struct Media {
    std::string uri;
    std::string metadata;
};

struct RendererStatus {
    State state = State::empty;
    Media current;
    Media next;
    AudioProgress progress;
    std::string error;
};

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
    void stop();
    RendererStatus status() const;
    Settings settings() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sutge
