#include "audio.hpp"
#include <atomic>
#include <csignal>
#include <iostream>
static std::atomic<bool> cancelled{false};
static_assert(std::atomic<bool>::is_always_lock_free);
static void stop(int){cancelled.store(true);}
int main(int argc,char** argv){
 if(argc!=3){std::cerr<<"Usage: sutge-play hw:CARD=...,DEV=0 http://...\n";return 2;}
 std::signal(SIGINT,stop);std::signal(SIGTERM,stop);
 std::string error;long long last=-1;
 auto result=sutge::play_pcm(argv[2],argv[1],cancelled,[&](sutge::AudioProgress p){
  if(p.rate>0&&p.frames/p.rate!=last){last=p.frames/p.rate;std::cerr<<"PCM "<<p.rate<<" Hz, "<<last<<" s\n";}
 },error);
 if(result==sutge::AudioResult::error){std::cerr<<error<<"\n";return 1;}
 return 0;
}
