#include "dock_audio_mix.hpp"
#include <array>
#include <cassert>
#include <cstring>
#include <vector>
using namespace sft::mix;
int main() {
    std::array<std::uint8_t,64> ring{};
    std::uint8_t a[16],b[16];
    for(unsigned i=0;i<16;i+=2){Write(a+i,1000);Write(b+i,-250);}
    std::size_t head=0,c1=0,c2=0;
    auto x=Mix(ring.data(),ring.size(),0,head,c1,a,16);
    assert(head==16 && x.extended==16);
    auto y=Mix(ring.data(),ring.size(),0,head,c2,b,16);
    assert(head==16 && y.overlap==16 && y.extended==0);
    for(unsigned i=0;i<16;i+=2)assert(Read(ring.data()+i)==750);
    // One source remains bit-identical, including ring wrap.
    head=c1=60;
    x=Mix(ring.data(),ring.size(),60,head,c1,a,16);
    assert(head==76 && x.extended==16);
    for(unsigned i=0;i<16;i+=2)assert(Read(ring.data()+(60+i)%64)==1000);
    // Addition saturates rather than wrapping into the opposite polarity.
    std::uint8_t loud[4];Write(loud,32760);Write(loud+2,-32760);
    head=c1=c2=0;Mix(ring.data(),64,0,head,c1,loud,4);Mix(ring.data(),64,0,head,c2,loud,4);
    assert(Read(ring.data())==32767 && Read(ring.data()+2)==-32768);
    // Already-exported samples are discarded; they never replay at the tail.
    head=16;c1=0;x=Mix(ring.data(),64,8,head,c1,a,16);
    assert(x.late==8 && x.accepted==8 && head==16 && c1==16);
    // A scheduling hole is bounded silence, stale ring contents cannot leak.
    head=8;c1=16;x=Mix(ring.data(),64,8,head,c1,a,16);
    assert(x.gap==8 && head==32);
    for(unsigned i=8;i<16;i++)assert(ring[i]==0);
    head=60;c1=60;x=Mix(ring.data(),64,0,head,c1,a,16);
    assert(x.full==16 && x.accepted==0 && head==60);
    assert(ClockBytes(1000000000)==192000 && ClockBytes(10000000)==1920);
    assert(Begin(0,true,4096,4096)==4096);
    assert(Begin(1000,false,10000,1024)==10000);
    assert(Begin(8192,false,4096,4096)==8192);
    // Two realtime sources with different callback phases: the produced
    // duration follows the union of their timelines, never their sum.
    std::vector<std::uint8_t> big(65536),packet(4096,0);
    std::size_t end=0,tail=0,s1=0,s2=0;
    bool first1=true,first2=true;
    for(unsigned tick=0;tick<1000;tick++) {
        const auto clock=ClockBytes(std::uint64_t(tick)*1000000);
        if(tick%21==0){s1=Begin(s1,first1,clock,4096);first1=false;Mix(big.data(),big.size(),tail,end,s1,packet.data(),4096);}
        if(tick%21==7){s2=Begin(s2,first2,clock,4096);first2=false;Mix(big.data(),big.size(),tail,end,s2,packet.data(),4096);}
        if(tick%33==0)tail=end;
    }
    assert(end>=190000 && end<200000); // ~1 sec, not ~2 sec
    // Fast counterexample: sources joining a future USB drain position
    // instead of the common clock would make the timeline grow too fast.
}
