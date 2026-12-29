#!/usr/bin/env bash
# run_pc_tests.sh - every check this project can run without a console.
#
#   bash tools/run_pc_tests.sh
#
# Needs: python3 with av (PyAV), numpy, pillow; a C/C++ compiler; and for the
# receiver test libusb-1.0, SDL2 and libavcodec development packages
#   (Debian/Ubuntu: libusb-1.0-0-dev libsdl2-dev libavcodec-dev libavutil-dev).
# The module itself builds separately: MAKEFLAGS=-j$(nproc) bash tier4/applet-mitm/build.sh
set -u
cd "$(dirname "$0")/.."
fail=0
run() {
    local name="$1"; shift
    local out
    if out=$("$@" 2>&1); then
        printf '  PASS  %s\n' "$name"
    else
        printf '  FAIL  %s\n%s\n' "$name" "$(printf '%s\n' "$out" | tail -15)"
        fail=1
    fi
}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

echo "switch-frame-tap PC-side checks"
run "concurrent audout PCM mixing, bounds and sample clock" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/audio_mix_test.cpp -o $tmp/audio_mix_test && $tmp/audio_mix_test"
run "arm-file parser (whole tokens, numbers)" \
    bash -c "g++ -std=c++20 -Itier4/applet-mitm/source tier4/applet-mitm/test/armfile_test.cpp -o $tmp/armfile_test && $tmp/armfile_test"
run "audout sample allocation bounds; unused descriptor fields" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/audout_buffer_test.cpp -o $tmp/audout_buffer_test && $tmp/audout_buffer_test"
run "keyframe spacing over USB / network (usb_keyframe_interval)" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/gop_test.cpp -o $tmp/gop_test && $tmp/gop_test"
run "audout read boundaries preserve interleaved PCM frames" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/audout_frames_test.cpp -o $tmp/audout_frames_test && $tmp/audout_frames_test"
run "720p/1080p check: a flat colour outside the corner is not a docked picture (#114)" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/size_vote_test.cpp -o $tmp/size_vote_test && $tmp/size_vote_test"
run "mute console while streaming: mute once, user unmute and volume keys win, restore only ours" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/console_mute_test.cpp -o $tmp/console_mute_test && $tmp/console_mute_test"
run "stream volume: PCM gain, mute/unity, persistence and transport preservation" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/stream_volume_test.cpp -o $tmp/stream_volume_test && $tmp/stream_volume_test"
run "version order for the updaters (common/sft_version.h)" \
    bash -c "gcc -std=c99 -Wall common/test/version_test.c -o $tmp/version_test && $tmp/version_test"
run "viewer messages: old words, controller state, TCP split anywhere (v0.7.20)" \
    bash -c "g++ -std=c++20 -Wall -Itier4/applet-mitm/source tier4/applet-mitm/test/viewermsg_test.cpp -o $tmp/viewermsg_test && $tmp/viewermsg_test"
run "live console log: ring, failed sends, overwritten lines" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/live_log_test.cpp -o $tmp/live_log_test && $tmp/live_log_test"
run "six-channel narrator folding, clipping, unchanged stereo/mono" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/audio_downmix_test.cpp -o $tmp/audio_downmix_test && $tmp/audio_downmix_test"
run "early encode collection: pending, ready, once only, cancelled (PR #12)" \
    bash -c "g++ -std=c++20 -Itier4/applet-mitm/source tier4/applet-mitm/test/idlework_test.cpp -o $tmp/idlework_test && $tmp/idlework_test"
run "screenshot PNG: de-swizzle + stored-deflate writer, checked with zlib" \
    bash -c "g++ -std=c++20 -O2 -Itier4/applet-mitm/source tier4/applet-mitm/test/png_test.cpp -lz -o $tmp/png_test && $tmp/png_test >/dev/null"
run "slot candidates: reject duplicate and overlapping ranges, retain adjacent slots" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/slot_candidates_test.cpp -o $tmp/slot_candidates_test && $tmp/slot_candidates_test"
run "slot matcher: one buffer per swapchain slot (Smash Ultimate), matched while streaming" \
    bash -c "g++ -std=c++20 -O2 -Itier4/applet-mitm/source tier4/applet-mitm/test/slotmatch_test.cpp -o $tmp/slotmatch_test && $tmp/slotmatch_test >/dev/null"
run "tesla geometries: stock 448x720 plus larger libultrahand layers (MangoHUD)" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/teslageo_test.cpp -o $tmp/teslageo_test && $tmp/teslageo_test >/dev/null"
run "overlays upside down: block-linear flip for games that present flip-V (Doom)" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/ovlflip_test.cpp -o $tmp/ovlflip_test && $tmp/ovlflip_test >/dev/null"
run "the power menu at half size: the same pixels as a plain version, upside down too" \
    bash -c "g++ -std=c++20 -O2 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/ovlhalf_test.cpp -o $tmp/ovlhalf_test && $tmp/ovlhalf_test >/dev/null"
run "automatic 1080p: which games, and never over a mode saved in ReverseNX-RT" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/auto1080_test.cpp -o $tmp/auto1080_test && $tmp/auto1080_test >/dev/null"
run "the screen capture (JPEG) into a block-linear picture, broken files too" \
    bash -c "g++ -std=c++20 -O1 -Wall -Wextra -Werror tier4/applet-mitm/test/jpeg_bl_test.cpp -o $tmp/jpeg_bl_test && $tmp/jpeg_bl_test tier4/applet-mitm/test/jpeg_bl_422.jpg >/dev/null"
run "the web applet behind a game: when its start-up peak is over" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/poolcalm_test.cpp -o $tmp/poolcalm_test && $tmp/poolcalm_test >/dev/null"
run "docked GPU clock: set for a game in docked mode, given back, never over a real dock" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/dockclk_test.cpp -o $tmp/dockclk_test && $tmp/dockclk_test >/dev/null"
run "the system applet in front, whose sound is streamed" \
    bash -c "g++ -std=c++20 -Wall -Wextra -Werror -Itier4/applet-mitm/source tier4/applet-mitm/test/front_test.cpp -o $tmp/front_test && $tmp/front_test >/dev/null"
run "generated headers are current (nvenc_replay gen is a no-op)" \
    bash -c "python3 tools/nvenc_replay.py gen >/dev/null && python3 tools/vic_csc.py gen >/dev/null && git diff --quiet -- tier4/applet-mitm/source/nvenc_grc_idr.h tier4/applet-mitm/source/nvenc_grc_hdrs.h tier4/applet-mitm/source/nvenc_grc_p.h tier4/applet-mitm/source/vic_csc_bt709.h"
run "nvenc_replay: SPS/PPS writer, stream headers, Run F check path" python3 tools/nvenc_replay.py selftest
run "vic_csc: the VIC matrix law, BT.709/601 designs, Run H verifies" python3 tools/vic_csc.py selftest
run "vic_csc: Run H's 528 values under the law" python3 tools/vic_csc.py verify logs/m82-runH-vic-csc.bin
run "nvframe_check: layouts, colour, NVENC-read diagnosis, 1080p frame + GOP" python3 tools/nvframe_check.py selftest
run "nvp_check: IDR + P GOP, drift test" python3 tools/nvp_check.py selftest
run "udev rules that tag uaccess sort before 73-seat-late (70-, not 99-)" bash tools/test/udev_rules_test.sh
run "smooth pacing: even gaps, a small delay, no lasting delay after a stall" \
    bash -c "cc -O2 -Wall -Wextra -Werror tools/raw-recv/pacing-test.c -o $tmp/pacing_test -lm && $tmp/pacing_test >/dev/null"
run "raw-view builds (with H.264)" bash -c "make -s -B -C tools/raw-recv raw-view | grep -q 'WITH H.264'"
run "live console log end to end: a fake console -> raw-view -> console.log" python3 tools/raw-recv/live_log_test.py
run "dynamic resolution: the part the game drew fills the picture, no bars, no old edges" python3 tools/raw-recv/crop_test.py
run "zero-copy VAAPI -> OpenGL builds (and off with ZEROCOPY=0); SFT_GUI_TESTS=1: same colours" bash tools/test/zerocopy_test.sh
run "stream end to end: console packets -> raw-view -> H.264" python3 tools/sft_stream_test.py
run "recording: console H.264 + audio -> MP4 (every frame decodes, AAC at 440 Hz)" bash tools/raw-recv/mp4_record_test.sh
run "controller: raw-view -> a fake console (virtual controller, keepalive, only when asked; v0.7.20)" python3 tools/raw-recv/pad_test.py
run "sft_tool: stats, gaps, decode check, head, drift test, artifact detector" python3 tools/sft_tool.py selftest
run "nvrec: Run E's grc scan decodes as committed" \
    bash -c "python3 tools/nvrec.py logs/m79-runE-grc-scan.bin --out $tmp/setups > $tmp/scan.txt && diff <(grep -v -- '-> ' logs/m79-runE-grc-scan.txt | sed 's/[[:space:]]*\$//') <(grep -v -- '-> ' $tmp/scan.txt | sed 's/[[:space:]]*\$//') >/dev/null"
if [ $fail -eq 0 ]; then echo "all PC-side checks passed"; else echo "SOME CHECKS FAILED"; fi
exit $fail
