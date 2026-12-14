#pragma once
#include <mutex>
#include <cstdint>
#include <string>
namespace sutge {
enum class State { empty, stopped, buffering, playing, paused, recovering, failed };
struct Snapshot { State state=State::empty; std::uint64_t generation=0; std::string uri; };
class Transport {
 mutable std::mutex mutex_;
 Snapshot s_;
public:
 Snapshot snapshot() const { std::scoped_lock lock(mutex_); return s_; }
 void load(std::string uri) { std::scoped_lock lock(mutex_); ++s_.generation; s_.uri=std::move(uri); s_.state=s_.uri.empty()?State::empty:State::stopped; }
 bool play() { std::scoped_lock lock(mutex_); if(s_.uri.empty()) return false; if(s_.state==State::playing || s_.state==State::buffering) return true; ++s_.generation; s_.state=State::buffering; return true; }
 void stop() { std::scoped_lock lock(mutex_); ++s_.generation; s_.state=s_.uri.empty()?State::empty:State::stopped; }
 bool transition(std::uint64_t generation, State expected, State next) {
  std::scoped_lock lock(mutex_);
  if(s_.generation!=generation || s_.state!=expected) return false;
  s_.state=next; return true;
 }
};
}
