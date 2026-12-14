#pragma once
#include "transport.hpp"
#include <string_view>
#include <string>
namespace sutge {
inline constexpr std::string_view play_mode="NORMAL";
inline int set_play_mode(std::string_view mode) noexcept { return mode==play_mode?0:712; }
inline std::string_view transport_state(State s) noexcept {
 switch(s){
 case State::empty:return "NO_MEDIA_PRESENT";
 case State::stopped:case State::failed:return "STOPPED";
 case State::buffering:case State::recovering:return "TRANSITIONING";
 case State::playing:return "PLAYING";
 case State::paused:return "PAUSED_PLAYBACK";
 }
 return "STOPPED";
}
inline std::string_view transport_status(State s) noexcept {
 return s==State::failed?"ERROR_OCCURRED":"OK";
}
// Only actions currently implemented by the transport core.
// Wire-level actions must additionally be supported by the audio backend.
inline std::string current_actions(const Snapshot& s){
 switch(s.state){
 case State::empty:return "";
 case State::stopped:case State::failed:return "Play";
 case State::buffering:case State::recovering:return "Stop";
 case State::playing:return "Stop,Pause";
 case State::paused:return "Play,Stop";
 }
 return "";
}
}
