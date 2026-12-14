#include "http.hpp"
#include <cstdlib>
using namespace sutge;
void check(bool b){if(!b) std::abort();}
int main(int argc,char** argv){
 check(argc==2); std::string base=argv[1];
 {HttpStream s(base+"/finite",HttpStream::Mode::finite,2);
 std::string data; for(;;){auto r=s.read(2); data.append(r.bytes.begin(),r.bytes.end()); if(r.status!=HttpStream::Status::running){check(r.status==HttpStream::Status::eof);break;}}
 check(data=="abcdef");}
 {HttpStream s(base+"/live",HttpStream::Mode::live,4,1,1);
 std::string data; bool gap=false; for(;;){auto r=s.read(3);data.append(r.bytes.begin(),r.bytes.end());gap|=r.discontinuity;if(r.status!=HttpStream::Status::running){check(r.status==HttpStream::Status::failed);break;}}
 check(data=="abcdef" && gap);}
 {HttpStream s(base+"/missing",HttpStream::Mode::live,4,3);
 auto r=s.read(4);check(r.status==HttpStream::Status::failed && r.bytes.empty());}
 {HttpStream s(base+"/finite",HttpStream::Mode::finite,1);s.cancel();check(s.read(1).status==HttpStream::Status::cancelled);}
}
