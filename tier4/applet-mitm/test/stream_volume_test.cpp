#include "stream_volume.hpp"
#include "applet_mitm_armfile.hpp"
#include <cassert>
#include <cstring>
int main() {
    using namespace sft::volume;
    assert(Parse("0")==0 && Parse("100")==100 && Parse("55")==55);
    assert(Parse("-5")==100 && Parse("9999999999999")==100 && Parse("bad")==100);
    unsigned char original[]={0,128,255,127,0,0,255,255,1,0};
    unsigned char pcm[sizeof original];
    std::memcpy(pcm,original,sizeof pcm);Apply(pcm,sizeof pcm,100);assert(!std::memcmp(pcm,original,sizeof pcm));
    Apply(pcm,sizeof pcm,50);assert(pcm[0]==0 && pcm[1]==192 && pcm[2]==255 && pcm[3]==63);
    Apply(pcm,sizeof pcm,0);for(auto b:pcm)assert(b==0);
    assert(Parse("54")==50 && Normalize(103)==100);
    unsigned char odd[]={0,128,0x55};Apply(odd,sizeof odd,0);assert(odd[0]==0 && odd[1]==0 && odd[2]==0x55);

    for(unsigned percent=0;percent<=100;percent+=5){
        const unsigned char input[]={0,128,255,127,255,255,1,0,0,0};
        unsigned char scaled[sizeof(input)];std::memcpy(scaled,input,sizeof(input));Apply(scaled,sizeof(scaled),percent);
        for(unsigned i=0;i<sizeof(input);i+=2){
            unsigned u=unsigned(input[i])|(unsigned(input[i+1])<<8);
            int value=u>=32768?int(u)-65536:int(u);
            unsigned v=unsigned(scaled[i])|(unsigned(scaled[i+1])<<8);
            int result=v>=32768?int(v)-65536:int(v);
            assert(result==value*int(percent)/100);
        }
    }
    char arm[1024];
    using namespace ams::mitm::applet::armfile;
    const char ini[]="audio = 1\nstream_volume = 35\n";
    auto n=BuildReleaseArm(ini,sizeof(ini)-1,arm,sizeof arm);
    assert(n && Number(arm,n,"streamvol",100)==35);
    const char missing[]="audio = 1\n";
    n=BuildReleaseArm(missing,sizeof(missing)-1,arm,sizeof arm);
    assert(n && Number(arm,n,"streamvol",100)==100);

    const char network[]="connection=network\nstream_volume=40\n";
    n=BuildReleaseArm(network,sizeof(network)-1,arm,sizeof arm);
    assert(n && Contains(arm,n,"net") && !Contains(arm,n,"usb") && Number(arm,n,"streamvol",100)==40);
    const char webcam[]="connection=webcam\nstream_volume=0\n";
    n=BuildReleaseArm(webcam,sizeof(webcam)-1,arm,sizeof arm);
    assert(n && Contains(arm,n,"uvc") && Contains(arm,n,"usb") && Number(arm,n,"streamvol",100)==0);
    const char invalid[]="stream_volume=oops\n";
    n=BuildReleaseArm(invalid,sizeof(invalid)-1,arm,sizeof arm);
    assert(n && Number(arm,n,"streamvol",100)==100);
}
