#include "audio.hpp"
#include <alsa/asoundlib.h>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/samplefmt.h>
#include <libavutil/error.h>
}
#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <vector>
#include <thread>
namespace sutge {
namespace {
std::string av_error(int rc){char b[AV_ERROR_MAX_STRING_SIZE]; av_strerror(rc,b,sizeof b);return b;}
void avcheck(int rc){if(rc<0)throw std::runtime_error(av_error(rc));}
void alsacheck(int rc){if(rc<0)throw std::runtime_error(snd_strerror(rc));}
struct Input { AVFormatContext* p=nullptr; ~Input(){avformat_close_input(&p);} };
struct Codec { AVCodecContext* p=nullptr; ~Codec(){avcodec_free_context(&p);} };
struct Packet { AVPacket* p=av_packet_alloc(); ~Packet(){av_packet_free(&p);} };
struct Frame { AVFrame* p=av_frame_alloc(); ~Frame(){av_frame_free(&p);} };
struct Pcm {
 snd_pcm_t* p=nullptr; int rate=0, channels=0; AVSampleFormat format=AV_SAMPLE_FMT_NONE;
 ~Pcm(){if(p){snd_pcm_drop(p);snd_pcm_close(p);}}
 void open(const std::string& device,int r,int ch, AVSampleFormat fmt){
  if(p){if(rate!=r||channels!=ch||format!=fmt)throw std::runtime_error("PCM format changed within track");return;}
  if(ch<1||ch>2||r<=0)throw std::runtime_error("Unsupported PCM layout");
  snd_pcm_format_t af;
  if(fmt==AV_SAMPLE_FMT_S16)af=SND_PCM_FORMAT_S16_LE;
  else if(fmt==AV_SAMPLE_FMT_S32)af=SND_PCM_FORMAT_S32_LE;
  else throw std::runtime_error("Only signed integer PCM is supported; no implicit conversion");
  alsacheck(snd_pcm_open(&p,device.c_str(),SND_PCM_STREAM_PLAYBACK,SND_PCM_NONBLOCK));
  snd_pcm_hw_params_t* hw; snd_pcm_hw_params_alloca(&hw);
  alsacheck(snd_pcm_hw_params_any(p,hw));
  alsacheck(snd_pcm_hw_params_set_rate_resample(p,hw,0));
  alsacheck(snd_pcm_hw_params_set_access(p,hw,SND_PCM_ACCESS_RW_INTERLEAVED));
  alsacheck(snd_pcm_hw_params_set_format(p,hw,af));
  alsacheck(snd_pcm_hw_params_set_channels(p,hw,ch));
  alsacheck(snd_pcm_hw_params_set_rate(p,hw,r,0));
  unsigned buffer=100000,period=20000;
  alsacheck(snd_pcm_hw_params_set_buffer_time_near(p,hw,&buffer,nullptr));
  alsacheck(snd_pcm_hw_params_set_period_time_near(p,hw,&period,nullptr));
  alsacheck(snd_pcm_hw_params(p,hw));
  alsacheck(snd_pcm_prepare(p));rate=r;channels=ch;format=fmt;
 }
};
}
AudioResult play_pcm(const std::string& uri,const std::string& device,const std::atomic<bool>& cancel,
 const std::function<void(AudioProgress)>& progress,std::string& error){
 try {
  if(device.rfind("hw:",0)!=0)throw std::runtime_error("Explicit ALSA hw: device required");
  if(uri.rfind("http://",0)!=0&&uri.rfind("https://",0)!=0)throw std::runtime_error("HTTP(S) URI required");
  Input in;in.p=avformat_alloc_context();if(!in.p)throw std::bad_alloc();
  in.p->interrupt_callback={[](void* p)->int{return static_cast<const std::atomic<bool>*>(p)->load()?1:0;},const_cast<std::atomic<bool>*>(&cancel)};
  AVDictionary* options=nullptr;
  av_dict_set(&options,"rw_timeout","10000000",0);
  av_dict_set(&options,"protocol_whitelist","http,https,tcp,tls",0);
  int rc=avformat_open_input(&in.p,uri.c_str(),nullptr,&options);av_dict_free(&options);avcheck(rc);
  avcheck(avformat_find_stream_info(in.p,nullptr));
  int stream=av_find_best_stream(in.p,AVMEDIA_TYPE_AUDIO,-1,-1,nullptr,0);avcheck(stream);
  auto* par=in.p->streams[stream]->codecpar;
  if(par->codec_id==AV_CODEC_ID_DSD_LSBF||par->codec_id==AV_CODEC_ID_DSD_MSBF||
     par->codec_id==AV_CODEC_ID_DSD_LSBF_PLANAR||par->codec_id==AV_CODEC_ID_DSD_MSBF_PLANAR)
    throw std::runtime_error("Native DSD not yet enabled");
  auto* decoder=avcodec_find_decoder(par->codec_id);if(!decoder)throw std::runtime_error("No decoder");
  Codec codec;codec.p=avcodec_alloc_context3(decoder);if(!codec.p)throw std::bad_alloc();
  avcheck(avcodec_parameters_to_context(codec.p,par));avcheck(avcodec_open2(codec.p,decoder,nullptr));
  Packet packet;Frame frame;if(!packet.p||!frame.p)throw std::bad_alloc();
  Pcm pcm;std::int64_t written=0;
  auto receive=[&]{
   while(!cancel){
    int n=avcodec_receive_frame(codec.p,frame.p);
    if(n==AVERROR(EAGAIN)||n==AVERROR_EOF)return;
    avcheck(n);
    auto fmt=static_cast<AVSampleFormat>(frame.p->format);
    auto packed=av_get_packed_sample_fmt(fmt);
    int ch=frame.p->ch_layout.nb_channels,rate=frame.p->sample_rate;
    pcm.open(device,rate,ch,packed);
    int bytes=av_get_bytes_per_sample(packed);
    std::vector<unsigned char> interleaved;
    const unsigned char* data=frame.p->extended_data[0];
    if(av_sample_fmt_is_planar(fmt)){
     interleaved.resize(static_cast<size_t>(frame.p->nb_samples)*ch*bytes);
     for(int i=0;i<frame.p->nb_samples;++i)for(int c=0;c<ch;++c)
      std::memcpy(interleaved.data()+(static_cast<size_t>(i)*ch+c)*bytes,frame.p->extended_data[c]+static_cast<size_t>(i)*bytes,bytes);
     data=interleaved.data();
    }
    int offset=0;
    while(offset<frame.p->nb_samples&&!cancel){
     auto w=snd_pcm_writei(pcm.p,data+static_cast<size_t>(offset)*ch*bytes,frame.p->nb_samples-offset);
     if(w==-EAGAIN||w==0){snd_pcm_wait(pcm.p,50);continue;}
     if(w<0)throw std::runtime_error(std::string("ALSA output interrupted: ")+snd_strerror(static_cast<int>(w)));
     offset+=static_cast<int>(w);written+=w;
     snd_pcm_sframes_t delay=0;if(snd_pcm_delay(pcm.p,&delay)<0)delay=0;
     progress({rate,std::max<std::int64_t>(0,written-std::max<snd_pcm_sframes_t>(0,delay))});
    }
    av_frame_unref(frame.p);
   }
  };
  while(!cancel){
   rc=av_read_frame(in.p,packet.p);
   if(rc==AVERROR_EOF)break;avcheck(rc);
   if(packet.p->stream_index==stream){avcheck(avcodec_send_packet(codec.p,packet.p));receive();}
   av_packet_unref(packet.p);
  }
  if(cancel)return AudioResult::cancelled;
  avcheck(avcodec_send_packet(codec.p,nullptr));receive();
  if(cancel)return AudioResult::cancelled;
  if(!pcm.p)throw std::runtime_error("No PCM frames");
  while(!cancel){
   rc=snd_pcm_drain(pcm.p);
   if(rc==0)break;
   if(rc==-EAGAIN){std::this_thread::sleep_for(std::chrono::milliseconds(20));continue;}
   alsacheck(rc);
  }
  if(cancel)return AudioResult::cancelled;
  progress({pcm.rate,written});return AudioResult::eof;
 }catch(const std::exception& e){error=e.what();return cancel?AudioResult::cancelled:AudioResult::error;}
}
}
