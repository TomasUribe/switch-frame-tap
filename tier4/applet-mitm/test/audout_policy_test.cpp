#include "audout_policy.hpp"
#include <cassert>
#include <vector>

int main() {
    using namespace sft::audout;
    int queries=0;
    auto disabled=[&]{++queries;return Recording::Disabled;};
    assert(!ShouldProxy(false,true,false,false,true,disabled));
    assert(!ShouldProxy(true,false,true,true,true,disabled));
    assert(!ShouldProxy(true,true,false,false,false,disabled));
    assert(ShouldProxy(true,true,true,false,false,disabled));
    assert(ShouldProxy(true,true,false,true,false,disabled));
    assert(queries==0); // no NS work on original fast paths
    assert(ShouldProxy(true,true,false,false,true,disabled));
    assert(queries==1);
    for(auto mode:{Recording::Enabled,Recording::Unknown}) {
        assert(!ShouldProxy(true,true,false,false,true,[=]{return mode;}));
    }

    std::vector<std::uint8_t> nacp(0x4000);
    assert(RecordingFromNacp(nullptr,nacp.size())==Recording::Unknown);
    assert(RecordingFromNacp(nacp.data(),0x3036)==Recording::Unknown);
    assert(RecordingFromNacp(nacp.data(),nacp.size())==Recording::Disabled);
    for(unsigned value:{1,2}) {
        nacp[0x3035]=value;
        assert(RecordingFromNacp(nacp.data(),nacp.size())==Recording::Enabled);
    }
    nacp[0x3035]=255;
    assert(RecordingFromNacp(nacp.data(),nacp.size())==Recording::Unknown);

    RecordingCache cache;
    queries=0;
    auto error=[&]{++queries;return Recording::Unknown;};
    for(int i=0;i<20;i++) assert(cache.Get(10,100,error)==Recording::Unknown);
    assert(queries==1); // negative cache: repeated manager opens do not retry
    assert(cache.Get(11,100,disabled)==Recording::Disabled); // new process
    assert(cache.Get(11,101,error)==Recording::Unknown); // changed title
    assert(queries==3);
    for(unsigned i=0;i<8;i++) cache.Get(20+i,200+i,error);
    const int previous=queries;
    assert(cache.Get(10,100,disabled)==Recording::Disabled);
    assert(queries==previous+1); // bounded cache eviction
}
