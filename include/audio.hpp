#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <functional>
namespace sutge {
struct AudioProgress { int rate=0; std::int64_t frames=0; };
enum class AudioResult { eof, cancelled, error };
AudioResult play_pcm(const std::string& uri,const std::string& device,
 const std::atomic<bool>& cancel,const std::function<void(AudioProgress)>& progress,
 std::string& error);
}
