#pragma once
#include <mutex>
#include <cstdint>
#include <string>
#include <utility>
namespace sutge {
enum class State { empty, stopped, buffering, playing, paused, recovering, failed };
struct Snapshot { State state=State::empty; std::uint64_t generation=0; std::string uri, next_uri; };
class Transport {
 mutable std::mutex mutex_;
 Snapshot s_;
public:
 Snapshot snapshot() const { std::scoped_lock lock(mutex_); return s_; }
 void load(std::string uri) { std::scoped_lock lock(mutex_); ++s_.generation; s_.uri=std::move(uri); s_.next_uri.clear(); s_.state=s_.uri.empty()?State::empty:State::stopped; }
 bool set_next(std::string uri) { std::scoped_lock lock(mutex_); if(s_.uri.empty() && !uri.empty()) return false; s_.next_uri=std::move(uri); return true; }
 bool play() { std::scoped_lock lock(mutex_); if(s_.uri.empty()) return false; if(s_.state==State::playing || s_.state==State::buffering || s_.state==State::recovering) return true; if(s_.state==State::paused){s_.state=State::playing;return true;} ++s_.generation; s_.state=State::buffering; return true; }
 bool pause(){std::scoped_lock lock(mutex_); if(s_.state==State::paused)return true; if(s_.state!=State::playing)return false; s_.state=State::paused;return true;}
 void stop() { std::scoped_lock lock(mutex_); if(s_.state==State::empty || s_.state==State::stopped)return; ++s_.generation; s_.state=s_.uri.empty()?State::empty:State::stopped; }
 bool eos(std::uint64_t generation){
  std::scoped_lock lock(mutex_);
  if(s_.generation!=generation || s_.state!=State::playing)return false;
  ++s_.generation;
  if(s_.next_uri.empty())s_.state=State::stopped;
  else {s_.uri=std::move(s_.next_uri);s_.next_uri.clear();s_.state=State::buffering;}
  return true;
 }
 bool transition(std::uint64_t generation, State expected, State next) {
  std::scoped_lock lock(mutex_);
  if(s_.generation!=generation || s_.state!=expected) return false;
  s_.state=next; return true;
 }
};
}
