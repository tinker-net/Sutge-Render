#include "transport.hpp"
#include <cstdlib>
using namespace sutge;
void check(bool b) { if(!b) std::abort(); }
int main() {
 Transport t;
 check(!t.play());
 t.load("http://example.test/live");
 check(t.play());
 auto g=t.snapshot().generation;
 check(t.transition(g,State::buffering,State::playing));
 check(t.transition(g,State::playing,State::recovering));
 t.stop();
 check(!t.transition(g,State::recovering,State::playing));
 check(t.snapshot().state==State::stopped);
 check(t.play());
 auto h=t.snapshot().generation;
 t.load("http://example.test/next");
 check(!t.transition(h,State::buffering,State::playing));
}
