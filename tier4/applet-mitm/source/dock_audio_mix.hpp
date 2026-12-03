#pragma once
#include <cstddef>
#include <cstdint>

namespace sft::mix {
struct Result { std::size_t accepted=0, overlap=0, extended=0, gap=0, late=0, full=0; };
inline std::int32_t Read(const std::uint8_t *p) {
    unsigned v=unsigned(p[0]) | (unsigned(p[1])<<8);
    return v>=32768 ? std::int32_t(v)-65536 : std::int32_t(v);
}
inline void Write(std::uint8_t *p, std::int32_t v) {
    if(v>32767)v=32767;
    if(v< -32768)v=-32768;
    const auto u=static_cast<std::uint16_t>(v);
    p[0]=static_cast<std::uint8_t>(u);p[1]=static_cast<std::uint8_t>(u>>8);
}
// All positions are absolute stereo byte offsets, aligned to four bytes.
// Borrow the existing ring: no extra PCM storage and no waiting for peers.
inline Result Mix(std::uint8_t *ring, std::size_t capacity, std::size_t tail,
                  std::size_t &head, std::size_t &cursor,
                  const std::uint8_t *pcm, std::size_t bytes) {
    Result out;
    bytes-=bytes%4;
    if(!ring || capacity<8 || capacity%4 || tail>head || head-tail>capacity-4)return out;
    std::size_t i=0;
    if(cursor<tail) {
        out.late=(tail-cursor)<bytes ? tail-cursor : bytes;
        cursor+=out.late;i+=out.late;
    }
    // A scheduling gap is silence on the existing timeline, not another
    // concatenated packet. Bound it by the existing ring capacity.
    if(cursor>head) {
        if(cursor-tail>=capacity-4){out.full=bytes-i;cursor+=bytes-i;return out;}
        for(;head<cursor;head+=4) {
            const auto at=head%capacity;
            ring[at]=ring[at+1]=ring[at+2]=ring[at+3]=0;
            out.gap+=4;
        }
    }
    for(;i<bytes;i+=4,cursor+=4) {
        if(cursor-tail>=capacity-4){out.full+=bytes-i;cursor+=bytes-i;break;}
        const std::size_t at=cursor%capacity;
        const bool overlap=cursor<head;
        for(unsigned c=0;c<4;c+=2) {
            const auto value=Read(pcm+i+c);
            if(overlap)Write(ring+at+c,Read(ring+at+c)+value);
            else {ring[at+c]=pcm[i+c];ring[at+c+1]=pcm[i+c+1];}
        }
        out.accepted+=4;
        if(overlap)out.overlap+=4;
        else {head=cursor+4;out.extended+=4;}
    }
    return out;
}
// Source positions follow sample counts between buffers. Reanchor to the
// common monotonic timeline after a discontinuity; never to the USB drain
// cursor, which may already be ahead of actual playback.
inline std::size_t Begin(std::size_t cursor, bool fresh, std::size_t clock,
                         std::size_t packet_bytes) {
    const std::size_t tolerance=packet_bytes>960 ? packet_bytes : 960;
    return fresh || (clock>cursor && clock-cursor>tolerance) ? clock : cursor;
}
inline std::size_t ClockBytes(std::uint64_t elapsed_ns) {
    return static_cast<std::size_t>((elapsed_ns/1000000000*48000 +
                (elapsed_ns%1000000000)*48000/1000000000)*4);
}
}
