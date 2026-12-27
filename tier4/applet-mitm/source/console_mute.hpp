/*
 * v0.7.27: "Mute console while streaming" - the decisions, kept free of IPC so
 * test/console_mute_test.cpp can run them on a PC. applet_mitm_main.cpp reads
 * audctl (IsTargetMute, GetTargetVolume) for the speaker and the headphone
 * jack every 250 ms and applies what Step asks for.
 *
 *  - A stream starts: each target that is not muted already is muted, once.
 *    One that was muted before is not ours, and is left as it is.
 *  - The user unmutes (the target is unmuted by something else) or presses
 *    the volume buttons (a muted target's volume moves): every target still
 *    muted by us is unmuted, and nothing is muted again until the next stream
 *    (applet_mitm_main.cpp: a viewer that leaves ends the stream at once).
 *  - The stream ends (or the setting is turned off): the targets still muted
 *    by us are unmuted.
 */
#pragma once
#include <cstdint>

namespace sft::consolemute {

    constexpr int Targets = 2;   /* the speaker, the headphone jack */

    struct Reading {
        bool ok;                 /* both reads succeeded */
        bool muted;
        std::int32_t volume;
    };

    class Follower {
        private:
            bool m_active = false;
            bool m_user_override = false;
            bool m_owned[Targets] = {};
            std::int32_t m_volume[Targets] = {};

            template<typename Apply>
            void ReleaseAll(Apply &apply) {
                for (int i = 0; i < Targets; ++i) {
                    if (m_owned[i]) { static_cast<void>(apply(i, false)); m_owned[i] = false; }
                }
            }
        public:
            /* apply(target, mute) -> bool: set the target's mute, true if it took */
            template<typename Apply>
            void Step(bool want, const Reading (&r)[Targets], Apply apply) {
                if (!want) {
                    if (m_active) { ReleaseAll(apply); }
                    m_active = false;
                    m_user_override = false;
                    return;
                }
                if (!m_active) {
                    m_active = true;
                    for (int i = 0; i < Targets; ++i) {
                        if (r[i].ok && !r[i].muted && apply(i, true)) {
                            m_owned[i] = true;
                            m_volume[i] = r[i].volume;
                        }
                    }
                    return;
                }
                if (m_user_override) { return; }
                for (int i = 0; i < Targets; ++i) {
                    if (!m_owned[i] || !r[i].ok) { continue; }
                    if (!r[i].muted) { m_owned[i] = false; m_user_override = true; }
                    else if (r[i].volume != m_volume[i]) { m_user_override = true; }
                }
                if (m_user_override) { ReleaseAll(apply); }
            }

            bool Owns() const {
                for (int i = 0; i < Targets; ++i) { if (m_owned[i]) { return true; } }
                return false;
            }
            bool UserOverride() const { return m_user_override; }
    };

}
