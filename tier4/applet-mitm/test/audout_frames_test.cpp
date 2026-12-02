#include "audout_frames.hpp"
#include <cassert>
#include <cstdint>
#include <vector>
int main() {
    using namespace sft::audout;
    assert(ReadBytes(12288,4096,6)==4092);
    assert(ReadBytes(12288,4096,2)==4096);
    assert(ReadBytes(11,4096,6)==0);
    assert(ReadBytes(4096,4096,0)==0 && ReadBytes(4096,4096,9)==0);
    for(unsigned channels=1;channels<=8;++channels){
        const std::size_t frames=1800,frame=channels*2;
        std::vector<std::uint16_t> pcm(frames*channels);
        for(std::size_t f=0;f<frames;++f)for(unsigned c=0;c<channels;++c)pcm[f*channels+c]=f*10+c;
        std::size_t offset=0,seen=0;
        while(offset<pcm.size()*2){
            const auto n=ReadBytes(pcm.size()*2-offset,4096,channels);
            assert(n && n%frame==0 && offset%frame==0);
            for(std::size_t i=0;i<n;i+=frame){
                for(unsigned c=0;c<channels;++c)assert(pcm[(offset+i)/2+c]==seen*10+c);
                ++seen;
            }
            offset+=n;
        }
        assert(seen==frames);
    }
}
