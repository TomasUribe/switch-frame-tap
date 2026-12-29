/* The live console log: the newest log lines in a ring, sent to a viewer that
 * asked for them ("SFTV") as they are written. Every line goes in, viewer or
 * not, so one that connects also gets what came just before. Lines nobody
 * fetched in time are overwritten, the oldest first, and the reader is told.
 * No locking here (applet_mitm_log.cpp has it). */
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace sft {

    template<size_t Size>
    class LiveLog {
        private:
            char m_buf[Size] = {};
            uint64_t m_head = 0;   /* bytes ever written */
            uint64_t m_tail = 0;   /* bytes sent, or given up */

            char At(uint64_t pos) const { return m_buf[pos % Size]; }
        public:
            void Put(const char *p, size_t n) {
                for (size_t k = 0; k < n; ++k) { m_buf[(m_head + k) % Size] = p[k]; }
                m_head += n;
            }

            /* the next bytes into out, up to cap (at least 64); *next goes to
             * Sent once they are out - a failed send is read again */
            size_t Peek(char *out, size_t cap, uint64_t *next) const {
                uint64_t from = m_tail;
                size_t n = 0;
                if (m_head - from > Size) {
                    /* overwritten: on from the first whole line still there */
                    from = m_head - Size;
                    while (from < m_head && At(from) != '\n') { ++from; }
                    if (from < m_head) { ++from; }
                    const int t = std::snprintf(out, cap, "(%llu bytes of log not sent in time)\n", static_cast<unsigned long long>(from - m_tail));
                    if (t > 0) { n = std::min(static_cast<size_t>(t), cap - 1); }
                }
                while (n < cap && from < m_head) { out[n++] = At(from++); }
                *next = from;
                return n;
            }

            void Sent(uint64_t next) { m_tail = next; }
    };

}
