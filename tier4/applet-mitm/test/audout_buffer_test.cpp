#include "audout_buffer.hpp"
#include <cassert>
#include <initializer_list>
#include <cstdint>
int main() {
    using namespace sft::audout;
    Buffer b{0,0x5148479000ULL,4096,4096,0};
    for(auto offset:{std::uint64_t{0},std::uint64_t{39},UINT64_MAX,std::uint64_t{288836550656000}}){
        b.data_offset=offset;b.next=UINT64_MAX;assert(ValidSamples(b));
        assert(b.buffer==0x5148479000ULL); // PCM always starts here
    }
    b={0,0x515419c000ULL,12288,12288,9830200888000512ULL};assert(ValidSamples(b));
    b.buffer=0;assert(!ValidSamples(b));
    b={0,0x1000,4096,4097,0};assert(!ValidSamples(b));
    b={0,UINT64_MAX-3,4096,4,0};assert(!ValidSamples(b));
    b={0,0x1000,0x80000,0x80000,0};assert(!ValidSamples(b));
    b={0,0x1000,4096,0,0};assert(!ValidSamples(b));
    b={0,0x1000,0x40000,0x40000,0};assert(ValidSamples(b));
}
