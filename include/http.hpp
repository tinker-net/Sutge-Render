#pragma once
#include <curl/curl.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
namespace sutge {
class HttpStream {
public:
 enum class Mode { finite, live };
 enum class Status { running, eof, failed, cancelled };
 struct Read { std::vector<unsigned char> bytes; bool discontinuity=false; Status status=Status::running; };
 explicit HttpStream(std::string uri, Mode mode, size_t capacity=1024*1024,
                     unsigned retries=5, long stall_seconds=10)
 : uri_(std::move(uri)),mode_(mode),capacity_(capacity),retries_(retries),stall_(stall_seconds) {
  if(capacity_==0 || stall_<=0) throw std::invalid_argument("invalid HTTP options");
  static const auto init=curl_global_init(CURL_GLOBAL_DEFAULT);
  if(init!=CURLE_OK) throw std::runtime_error("curl initialization failed");
  worker_=std::thread([this]{ try { run(); } catch(...) { finish(Status::failed); } });
 }
 ~HttpStream(){ cancel(); if(worker_.joinable()) worker_.join(); }
 HttpStream(const HttpStream&)=delete;
 HttpStream& operator=(const HttpStream&)=delete;
 void cancel(){ cancelled_=true; cv_.notify_all(); }
 Read read(size_t max){
  if(!max) throw std::invalid_argument("zero read size");
  std::unique_lock lock(mu_);
  cv_.wait(lock,[&]{return cancelled_ || !queue_.empty() || status_!=Status::running;});
  Read out;
  if(cancelled_){out.status=Status::cancelled; return out;}
  while(!queue_.empty() && out.bytes.size()<max){
   auto v=queue_.front();
   if(v<0){if(!out.bytes.empty()) break; out.discontinuity=true; queue_.pop_front(); continue;}
   out.bytes.push_back(static_cast<unsigned char>(v)); queue_.pop_front();
  }
  out.status=queue_.empty()?status_:Status::running;
  cv_.notify_all(); return out;
 }
private:
 std::string uri_; Mode mode_; size_t capacity_; unsigned retries_; long stall_;
 std::atomic<bool> cancelled_{false};
 std::mutex mu_; std::condition_variable cv_; std::deque<int> queue_;
 Status status_=Status::running; std::thread worker_;
 void finish(Status s){std::lock_guard lock(mu_);status_=s;cv_.notify_all();}
 static size_t write(char* p,size_t size,size_t count,void* context) noexcept {
  auto& self=*static_cast<HttpStream*>(context);
  try {
   size_t n=size*count, i=0;
   std::unique_lock lock(self.mu_);
   while(i<n){
    self.cv_.wait(lock,[&]{return self.cancelled_ || self.queue_.size()<self.capacity_;});
    if(self.cancelled_) return 0;
    while(i<n && self.queue_.size()<self.capacity_) self.queue_.push_back(static_cast<unsigned char>(p[i++]));
    self.cv_.notify_all();
   }
   return n;
  } catch(...) {return 0;}
 }
 static int progress(void* p,curl_off_t,curl_off_t,curl_off_t,curl_off_t){
  return static_cast<HttpStream*>(p)->cancelled_?1:0;
 }
 void run(){
  for(unsigned attempt=0;;++attempt){
   if(cancelled_) break;
   CURL* c=curl_easy_init();
   if(!c){finish(Status::failed);return;}
   curl_easy_setopt(c,CURLOPT_URL,uri_.c_str());
   curl_easy_setopt(c,CURLOPT_PROTOCOLS_STR,"http,https");
   curl_easy_setopt(c,CURLOPT_REDIR_PROTOCOLS_STR,"http,https");
   curl_easy_setopt(c,CURLOPT_FOLLOWLOCATION,1L);
   curl_easy_setopt(c,CURLOPT_MAXREDIRS,5L);
   curl_easy_setopt(c,CURLOPT_FAILONERROR,1L);
   curl_easy_setopt(c,CURLOPT_NOSIGNAL,1L);
   curl_easy_setopt(c,CURLOPT_CONNECTTIMEOUT,5L);
   curl_easy_setopt(c,CURLOPT_LOW_SPEED_LIMIT,1L);
   curl_easy_setopt(c,CURLOPT_LOW_SPEED_TIME,stall_);
   curl_easy_setopt(c,CURLOPT_WRITEFUNCTION,&write);
   curl_easy_setopt(c,CURLOPT_WRITEDATA,this);
   curl_easy_setopt(c,CURLOPT_NOPROGRESS,0L);
   curl_easy_setopt(c,CURLOPT_XFERINFOFUNCTION,&progress);
   curl_easy_setopt(c,CURLOPT_XFERINFODATA,this);
   auto rc=curl_easy_perform(c);
   long code=0; curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,&code);
   curl_easy_cleanup(c);
   if(cancelled_) break;
   if(mode_==Mode::finite){finish(rc==CURLE_OK && code>=200 && code<300?Status::eof:Status::failed);return;}
   bool transient=(rc==CURLE_OK && code>=200 && code<300) || code==408 || code==429 || code>=500 ||
    rc==CURLE_OPERATION_TIMEDOUT || rc==CURLE_RECV_ERROR || rc==CURLE_SEND_ERROR ||
    rc==CURLE_PARTIAL_FILE || rc==CURLE_COULDNT_CONNECT || rc==CURLE_COULDNT_RESOLVE_HOST || rc==CURLE_GOT_NOTHING;
   if(!transient || attempt>=retries_){finish(Status::failed);return;}
   std::unique_lock lock(mu_);
   cv_.wait(lock,[&]{return cancelled_ || queue_.size()<capacity_;});
   if(cancelled_) break;
   queue_.push_back(-1); cv_.notify_all();
   cv_.wait_for(lock,std::chrono::milliseconds(250u << std::min(attempt,5u)),[&]{return cancelled_.load();});
  }
  finish(Status::cancelled);
 }
};
}
