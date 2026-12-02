#include "audio_downmix.hpp"
#include <cassert>
#include <cstdint>
#include <cstring>
int main() {
    using namespace sft::pcm;
    std::uint8_t frame[16]{},out[4]{};
    auto set=[&](unsigned ch,int v){auto u=static_cast<std::uint16_t>(v);frame[ch*2]=u;frame[ch*2+1]=u>>8;};
    set(2,10000);StereoFrame(frame,6,out);
    assert(ReadS16(out)==7070 && ReadS16(out+2)==7070);
    set(2,-10000);StereoFrame(frame,6,out);
    assert(ReadS16(out)==-7070 && ReadS16(out+2)==-7070);
    set(0,32767);set(1,-32768);set(2,32767);StereoFrame(frame,6,out);
    assert(ReadS16(out)==32767 && ReadS16(out+2)<0);
    set(2,-32768);StereoFrame(frame,6,out);assert(ReadS16(out+2)==-32768);
    // With no center, front samples remain bit exact at both signed limits.
    set(2,0);StereoFrame(frame,6,out);assert(!std::memcmp(frame,out,4));
    // Stereo, mono and other multichannel layouts retain former mapping.
    for(unsigned ch=1;ch<=8;++ch)if(ch!=6){
        set(0,1234);set(1,-2345);set(2,30000);StereoFrame(frame,ch,out);
        assert(ReadS16(out)==1234 && ReadS16(out+2)==(ch==1?1234:-2345));
    }
}
