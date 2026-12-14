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
 t.load("current");
 check(t.set_next("next"));
 check(t.set_next(""));
 check(t.snapshot().next_uri.empty());
 check(t.play());
 auto a=t.snapshot().generation;
 check(t.play() && t.snapshot().generation==a);
 check(t.transition(a,State::buffering,State::playing));
 check(t.pause()); check(t.play());
 check(t.snapshot().generation==a);
 check(t.eos(a));
 check(t.snapshot().state==State::stopped);
 auto b=t.snapshot().generation;
 t.stop(); t.stop();
 check(t.snapshot().generation==b);
 check(!t.eos(a));
 check(t.set_next("next"));
 check(t.play());
 auto c=t.snapshot().generation;
 check(t.transition(c,State::buffering,State::playing));
 check(t.eos(c));
 check(t.snapshot().uri=="next" && t.snapshot().next_uri.empty());
 check(t.snapshot().state==State::buffering);
 auto d=t.snapshot().generation;
 t.load("");
 check(t.snapshot().state==State::empty && t.snapshot().next_uri.empty());
 check(!t.transition(d,State::buffering,State::playing));
 check(!t.set_next("orphan"));
 check(t.set_next(""));
}
