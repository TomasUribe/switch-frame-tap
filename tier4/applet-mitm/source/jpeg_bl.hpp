/*
 * A baseline JPEG straight into a block-linear A8B8G8R8 picture: the console's
 * screen capture (caps:sc) into the buffer the VIC reads
 * (applet_mitm_uisource.cpp, the logos of a game that starts).
 *
 * Just what caps:sc writes: 8-bit baseline, three components, one scan, luma
 * sampled 1x1, 2x1 or 2x2 against the chroma. Anything else, or a file that
 * ends early, is refused or leaves the rest as it was; no read or write goes
 * past the ends given. No memory beyond the Decoder itself (~14 KB).
 *
 * No stratosphere here: test/jpeg_bl_test.cpp builds it on the PC.
 */
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

namespace ams::mitm::applet::jpegbl {

    constexpr uint32_t W = 1280, H = 720;
    constexpr uint32_t BlockRows = 128;               /* a block: 16 GOBs of 8 rows */
    constexpr size_t OutBytes = size_t(W) * 4 * 768;  /* 720 rows take six rows of blocks */

    /* where a pixel is: the x and y parts just add up */
    constexpr uint32_t OffX(uint32_t x) {
        const uint32_t b = x * 4, g = b & 63;
        return (b / 64) * 16 * 512 + (g / 32) * 256 + ((g & 31) / 16) * 32 + (g & 15);
    }
    constexpr uint32_t OffY(uint32_t y) {
        return (y / BlockRows) * (W * 4 / 64) * 16 * 512 + ((y / 8) & 15) * 512 + ((y & 7) / 2) * 64 + (y & 1) * 16;
    }

    class Decoder {
        private:
            struct Huff {
                uint16_t fast[512];                   /* 9 bits -> length << 8 | value, 0 = longer */
                int32_t  maxcode[18];
                int32_t  delta[17];
                uint8_t  val[256];
                bool     ok;
            };
            struct Comp { uint8_t h, v, tq, td, ta, id; int32_t pred; };

            Huff     m_dc[2], m_ac[2];
            uint16_t m_q[4][64];
            Comp     m_c[3];
            const uint8_t *m_p, *m_end;
            uint32_t m_bits;
            int32_t  m_nbits;
            bool     m_marker;
            uint8_t  m_y[4][64], m_cb[64], m_cr[64];

            static constexpr uint8_t ZigZag[64] = {
                0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
                35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

            static uint8_t Clamp(int32_t v) { return v < 0 ? 0 : v > 255 ? 255 : static_cast<uint8_t>(v); }

            static bool Build(Huff &h, const uint8_t *counts, const uint8_t *vals, uint32_t n) {
                h = {};
                std::memcpy(h.val, vals, n);
                int32_t code = 0;
                uint32_t k = 0;
                for (uint32_t len = 1; len <= 16; ++len) {
                    h.delta[len] = static_cast<int32_t>(k) - code;
                    for (uint32_t i = 0; i < counts[len - 1]; ++i, ++k, ++code) {
                        if (code >= (1 << len)) { return false; }
                        if (len <= 9) {
                            for (uint32_t f = 0; f < (1u << (9 - len)); ++f) {
                                h.fast[(static_cast<uint32_t>(code) << (9 - len)) + f] = static_cast<uint16_t>(len << 8 | vals[k]);
                            }
                        }
                    }
                    h.maxcode[len] = counts[len - 1] != 0 ? code : -1;   /* one past the last of this length */
                    code <<= 1;
                }
                h.ok = true;
                return true;
            }

            void Fill() {
                while (m_nbits <= 24) {
                    uint32_t b = 0;
                    if (!m_marker && m_p < m_end) {
                        b = *m_p++;
                        if (b == 0xFF) {
                            if (m_p < m_end && *m_p == 0) { ++m_p; }
                            else { --m_p; m_marker = true; b = 0; }   /* zeros from here on */
                        }
                    }
                    m_bits |= b << (24 - m_nbits);
                    m_nbits += 8;
                }
            }
            void Drop(int32_t n) { m_bits = n >= 32 ? 0 : m_bits << n; m_nbits -= n; }

            int32_t Symbol(const Huff &h) {
                if (m_nbits < 16) { Fill(); }
                const uint16_t f = h.fast[m_bits >> 23];
                if (f != 0) { Drop(f >> 8); return f & 0xFF; }
                for (int32_t len = 10; len <= 16; ++len) {
                    const int32_t code = static_cast<int32_t>(m_bits >> (32 - len));
                    if (h.maxcode[len] >= 0 && code < h.maxcode[len]) {
                        const int32_t i = code + h.delta[len];
                        if (i < 0 || i > 255) { return -1; }
                        Drop(len);
                        return h.val[i];
                    }
                }
                return -1;
            }
            int32_t Extend(int32_t n) {
                if (n == 0) { return 0; }
                if (m_nbits < n) { Fill(); }
                const int32_t v = static_cast<int32_t>(m_bits >> (32 - n));
                Drop(n);
                return v < (1 << (n - 1)) ? v - (1 << n) + 1 : v;
            }

            /* one 8x8 block, decoded and transformed; false: broken data */
            bool Block(Comp &c, uint8_t *out) {
                int32_t d[64];
                const int32_t t = Symbol(m_dc[c.td]);
                if (t < 0 || t > 11) { return false; }
                c.pred += Extend(t);
                const uint16_t *q = m_q[c.tq];
                bool ac = false;
                d[0] = c.pred * q[0];
                for (uint32_t k = 1; k < 64;) {
                    const int32_t rs = Symbol(m_ac[c.ta]);
                    if (rs < 0) { return false; }
                    const uint32_t r = static_cast<uint32_t>(rs) >> 4, s = rs & 15;
                    if (s == 0) {
                        if (r != 15) { break; }
                        k += 16;
                        continue;
                    }
                    if (s > 10) { return false; }
                    k += r;
                    if (k > 63) { return false; }
                    if (!ac) { ac = true; std::memset(d + 1, 0, sizeof(d) - sizeof(d[0])); }
                    d[ZigZag[k]] = Extend(static_cast<int32_t>(s)) * q[k];
                    ++k;
                }
                if (!ac) { std::memset(out, Clamp(((d[0] + 4) >> 3) + 128), 64); return true; }
                Idct(d, out);
                return true;
            }

            /* the usual integer inverse DCT (Loeffler, 12-bit constants) */
            static void Pass(const int32_t s[8], int32_t o[8], int32_t round, int32_t shift) {
                const int32_t p1 = (s[2] + s[6]) * 2217, t2 = p1 - s[6] * 7567, t3 = p1 + s[2] * 3135;
                const int32_t t0 = (s[0] + s[4]) * 4096, t1 = (s[0] - s[4]) * 4096;
                const int32_t x0 = t0 + t3 + round, x3 = t0 - t3 + round, x1 = t1 + t2 + round, x2 = t1 - t2 + round;
                int32_t a0 = s[7], a1 = s[5], a2 = s[3], a3 = s[1];
                const int32_t p5 = (a0 + a2 + a1 + a3) * 4816;
                const int32_t q3 = p5 - (a0 + a2) * 8034, q4 = p5 - (a1 + a3) * 1597;
                const int32_t q1 = -(a0 + a3) * 3685, q2 = -(a1 + a2) * 10497;
                a0 = a0 * 1223 + q1 + q3; a1 = a1 * 8410 + q2 + q4; a2 = a2 * 12586 + q2 + q3; a3 = a3 * 6149 + q1 + q4;
                o[0] = (x0 + a3) >> shift; o[7] = (x0 - a3) >> shift; o[1] = (x1 + a2) >> shift; o[6] = (x1 - a2) >> shift;
                o[2] = (x2 + a1) >> shift; o[5] = (x2 - a1) >> shift; o[3] = (x3 + a0) >> shift; o[4] = (x3 - a0) >> shift;
            }
            static void Idct(const int32_t *d, uint8_t *out) {
                int32_t m[64];
                for (uint32_t x = 0; x < 8; ++x) {
                    int32_t s[8], o[8];
                    for (uint32_t k = 0; k < 8; ++k) {   /* no valid block goes past this; broken data must not overflow */
                        const int32_t v = d[k * 8 + x];
                        s[k] = v < -16384 ? -16384 : v > 16383 ? 16383 : v;
                    }
                    Pass(s, o, 512, 10);
                    for (uint32_t k = 0; k < 8; ++k) { m[k * 8 + x] = o[k] < -65535 ? -65535 : o[k] > 65535 ? 65535 : o[k]; }
                }
                for (uint32_t y = 0; y < 8; ++y) {
                    int32_t s[8], o[8];
                    for (uint32_t k = 0; k < 8; ++k) { s[k] = m[y * 8 + k] < -16384 ? -16384 : m[y * 8 + k] > 16383 ? 16383 : m[y * 8 + k]; }
                    Pass(s, o, 65536, 17);
                    for (uint32_t k = 0; k < 8; ++k) { out[y * 8 + k] = Clamp(o[k] + 128); }
                }
            }

            /* one 8x8 luma block with its chroma, into the picture */
            void Put(uint8_t *out, uint32_t px, uint32_t py, const uint8_t *yb, uint32_t cx, uint32_t cy, uint32_t sx, uint32_t sy) const {
                for (uint32_t y = 0; y < 8 && py + y < H; ++y) {
                    uint8_t *row = out + OffY(py + y);
                    const uint8_t *cbr = m_cb + ((cy + y) >> sy) * 8, *crr = m_cr + ((cy + y) >> sy) * 8;
                    for (uint32_t x = 0; x < 8 && px + x < W; ++x) {
                        const int32_t l = (yb[y * 8 + x] << 16) + 32768;
                        const int32_t cb = cbr[(cx + x) >> sx] - 128, cr = crr[(cx + x) >> sx] - 128;
                        const uint32_t p = Clamp((l + 91881 * cr) >> 16) | static_cast<uint32_t>(Clamp((l - 22554 * cb - 46802 * cr) >> 16)) << 8 |
                                           static_cast<uint32_t>(Clamp((l + 116130 * cb) >> 16)) << 16 | 0xFF000000u;
                        std::memcpy(row + OffX(px + x), std::addressof(p), 4);
                    }
                }
            }

        public:
            /* out: OutBytes. False: not such a JPEG, or it broke off */
            bool Decode(const uint8_t *in, size_t n, uint8_t *out) {
                if (n < 4 || in[0] != 0xFF || in[1] != 0xD8) { return false; }
                for (Huff *h : { m_dc, m_dc + 1, m_ac, m_ac + 1 }) { h->ok = false; }
                std::memset(m_q, 0, sizeof(m_q));
                const uint8_t *p = in + 2, *end = in + n;
                uint32_t restart = 0;
                bool frame = false;
                for (;;) {
                    if (end - p < 4 || p[0] != 0xFF) { return false; }
                    const uint8_t mk = p[1];
                    if (mk == 0xFF) { ++p; continue; }
                    const size_t len = static_cast<size_t>(p[2]) << 8 | p[3];
                    if (len < 2 || static_cast<size_t>(end - p) < 2 + len) { return false; }
                    const uint8_t *s = p + 4, *e = p + 2 + len;
                    p = e;
                    if (mk == 0xDB) {
                        while (s < e) {
                            const uint32_t t = *s & 15, wide = *s >> 4;
                            ++s;
                            if (t > 3 || wide > 1 || e - s < static_cast<ptrdiff_t>(64 << wide)) { return false; }
                            for (uint32_t k = 0; k < 64; ++k) { m_q[t][k] = wide ? static_cast<uint16_t>(s[k * 2] << 8 | s[k * 2 + 1]) : s[k]; }
                            s += 64 << wide;
                        }
                    } else if (mk == 0xC4) {
                        while (s < e) {
                            if (e - s < 17) { return false; }
                            const uint32_t cls = *s >> 4, t = *s & 15;
                            uint32_t cnt = 0;
                            for (uint32_t k = 0; k < 16; ++k) { cnt += s[1 + k]; }
                            if (cls > 1 || t > 1 || cnt > 256 || e - s < static_cast<ptrdiff_t>(17 + cnt)) { return false; }
                            if (!Build(cls ? m_ac[t] : m_dc[t], s + 1, s + 17, cnt)) { return false; }
                            s += 17 + cnt;
                        }
                    } else if (mk == 0xC0) {
                        if (e - s < 15 || s[0] != 8 || (s[1] << 8 | s[2]) != static_cast<int>(H) || (s[3] << 8 | s[4]) != static_cast<int>(W) || s[5] != 3) { return false; }
                        for (uint32_t k = 0; k < 3; ++k) {
                            const uint8_t *c = s + 6 + k * 3;
                            m_c[k] = { static_cast<uint8_t>(c[1] >> 4), static_cast<uint8_t>(c[1] & 15), c[2], 0, 0, c[0], 0 };
                            if (c[2] > 3) { return false; }
                        }
                        if (m_c[0].h < 1 || m_c[0].h > 2 || m_c[0].v < 1 || m_c[0].v > 2) { return false; }
                        for (uint32_t k = 1; k < 3; ++k) { if (m_c[k].h != 1 || m_c[k].v != 1) { return false; } }
                        frame = true;
                    } else if (mk == 0xDD) {
                        if (len < 4) { return false; }
                        restart = static_cast<uint32_t>(s[0]) << 8 | s[1];
                    } else if (mk == 0xDA) {
                        if (!frame || e - s < 7 || s[0] != 3) { return false; }
                        for (uint32_t k = 0; k < 3; ++k) {
                            if (s[1 + k * 2] != m_c[k].id) { return false; }
                            m_c[k].td = s[2 + k * 2] >> 4; m_c[k].ta = s[2 + k * 2] & 15;
                            if (m_c[k].td > 1 || m_c[k].ta > 1 || !m_dc[m_c[k].td].ok || !m_ac[m_c[k].ta].ok) { return false; }
                        }
                        break;
                    } else if ((mk >= 0xC1 && mk <= 0xCF) || mk == 0xD9) {
                        return false;   /* progressive and the like */
                    }
                }

                m_p = p; m_end = end; m_bits = 0; m_nbits = 0; m_marker = false;
                const uint32_t hs = m_c[0].h, vs = m_c[0].v, mw = 8 * hs, mh = 8 * vs;
                uint32_t left = restart;
                for (uint32_t my = 0; my < H; my += mh) {
                    for (uint32_t mx = 0; mx < W; mx += mw) {
                        if (restart != 0 && left == 0) {
                            /* RSTn: whole bytes, the next marker, fresh predictions */
                            while (m_end - m_p >= 2 && !(m_p[0] == 0xFF && m_p[1] >= 0xD0 && m_p[1] <= 0xD7)) { ++m_p; }
                            if (m_end - m_p < 2) { return false; }
                            m_p += 2;
                            m_bits = 0; m_nbits = 0; m_marker = false;
                            for (Comp &c : m_c) { c.pred = 0; }
                            left = restart;
                        }
                        --left;
                        for (uint32_t k = 0; k < hs * vs; ++k) { if (!Block(m_c[0], m_y[k])) { return false; } }
                        if (!Block(m_c[1], m_cb) || !Block(m_c[2], m_cr)) { return false; }
                        /* the data is over and the picture is not */
                        if (m_nbits < 0 || (m_marker && m_p + 1 < m_end && m_p[1] == 0xD9 && my + mh < H && m_nbits <= 0)) { return false; }
                        for (uint32_t v = 0; v < vs; ++v) {
                            for (uint32_t h = 0; h < hs; ++h) { Put(out, mx + h * 8, my + v * 8, m_y[v * hs + h], h * 8, v * 8, hs - 1, vs - 1); }
                        }
                    }
                }
                return true;
            }
    };

}
