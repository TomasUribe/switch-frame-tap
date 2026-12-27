/*
 * The 720p/1080p check's reading of one slot (applet_mitm_nv.cpp, SizeCheck),
 * kept free of IPC so test/size_vote_test.cpp can run it on a PC.
 *
 * A game that keeps 1920x1080 buffers draws its handheld picture into the
 * top-left 1280x720 (the corner). 140 points outside the corner and 64 inside
 * are compared with the same slot's last check, 4 times a second.
 *
 * v0.7.27 (#114, #159): a stream of the corner went to 1080p when the outside
 * changed ONCE. Fire Emblem: Three Houses fills it with blue for a critical
 * hit's few seconds: each of its three slots went black -> blue, that counted
 * as three movements, and the stream restarted at 1080p and back (about 2 s
 * of frozen picture each time, and a small picture on blue in between). So,
 * for a stream of the corner:
 *  - one flat colour outside is no evidence, however long it stays;
 *  - black (or flat) -> a picture is noted, not counted; movement after it is
 *    (a docked game moves out there: three checks later than before at most);
 *  - a picture out there that then stands still counts after ArrivedChecks.
 * A slot that was black all over (loading) has no corner picture to protect:
 * its change counts at once, as before.
 */
#pragma once
#include <cstdint>

namespace sft::sizevote {

    struct Probe { bool ok, outside_black, outside_flat, inside_black; std::uint32_t outside_hash, inside_hash; };

    enum Vote : int {
        Vote_None  = -1,   /* no evidence */
        Vote_1080  = 0,
        Vote_720   = 1,    /* black outside */
        Vote_Stale = 2,    /* 720p: an old picture stands still outside */
        Vote_Still = 3,    /* a picture came up outside the corner and stands still */
    };

    constexpr std::uint32_t ArrivedChecks = 20;   /* 5 s */

    class Reader {
        private:
            bool m_corner;
            Probe m_last[8] = {};
            bool m_arrived[8] = {};
        public:
            explicit Reader(bool corner) : m_corner(corner) {}

            Vote Read(unsigned slot, const Probe &now, bool crop_full, bool stale_ok) {
                const Probe prev = m_last[slot & 7];
                bool &arrived = m_arrived[slot & 7];
                m_last[slot & 7] = now;
                if (!now.ok)  { return Vote_None; }
                if (crop_full) { return Vote_1080; }
                if (now.outside_black) { arrived = false; return now.inside_black ? Vote_None : Vote_720; }
                const bool moved_in  = prev.ok && now.inside_hash != prev.inside_hash;
                const bool moved_out = prev.ok && now.outside_hash != prev.outside_hash;
                if (m_corner) {
                    if (now.outside_flat) { arrived = false; return Vote_None; }
                    const bool was_corner_picture = prev.ok && !(prev.outside_black && prev.inside_black);
                    if (was_corner_picture && (prev.outside_black || prev.outside_flat)) { arrived = true; return Vote_None; }
                    if (!moved_out && arrived) { return Vote_Still; }
                }
                if (moved_out) { return Vote_1080; }
                return moved_in && stale_ok ? Vote_Stale : Vote_None;
            }
    };

}
