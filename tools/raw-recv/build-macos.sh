#!/bin/bash
# v0.7.11: the viewer for macOS, as an app (Switch Frame Tap.app), built on a
# Mac or by .github/workflows/viewer-macos.yml on GitHub's macOS runners.
#
# Built in: FFmpeg 8.1 with only what the viewer uses (H.264 decoder, AAC
# encoder, MP4 muxer, as for Windows and Linux), SDL 2 (built here) and libusb
# (Homebrew's static library). It then needs only macOS's own frameworks - no Homebrew
# on the user's Mac. Thanks to proconsule54 (the first macOS build) and
# DiM3NT0R (macOS fixes, PR #12).
#
# Needs: Xcode command line tools, Homebrew: brew install libusb pkg-config cmake
# (nasm too on Intel). Downloads ffmpeg-8.1.tar.xz (ffmpeg.org) and
# SDL2-2.32.10.tar.gz (github.com/libsdl-org) if ref/ does not have them -
# Homebrew's sdl2 is now sdl2-compat (on SDL 3), with no static library.
#
#   bash tools/raw-recv/build-macos.sh 0.7.11
#     -> dist/switch-frame-tap-0.7.11-macos-<arm64|x86_64>.zip
#   SFT_MACOS_TEST=1 bash tools/raw-recv/build-macos.sh 0.7.26-test1
#     -> also test Core Video buffers and the packaged viewer without USB
set -euo pipefail
VER="${1:?usage: build-macos.sh VERSION}"
case "$VER" in
    *[!a-zA-Z0-9._+-]*) echo "Invalid version in app filename" >&2; exit 1 ;;
esac
# A development branch or prerelease label is not a valid bundle version.
# Keep the full label in the viewer and zip, and use numbers in Info.plist.
BUNDLE_VERSION=0.0.0
if [[ "$VER" =~ ^v?([0-9]+\.[0-9]+\.[0-9]+) ]]; then BUNDLE_VERSION="${BASH_REMATCH[1]}"; fi
REPO=$(cd "$(dirname "$0")/../.." && pwd)
HERE="$REPO/tools/raw-recv"
ARCH=$(uname -m)
# the oldest macOS it runs on (clang, FFmpeg's configure and SDL's CMake all
# read this) - left unset it is the build machine's own, 14 or 15
export MACOSX_DEPLOYMENT_TARGET=12.0
M="$REPO/ref/macos-$ARCH"
mkdir -p "$M" "$REPO/dist"

# ---- FFmpeg, static, only the viewer's pieces (v0.7.11: + VideoToolbox, the GPU decoder)
FF="$M/ffmpeg-min"
if [ ! -f "$FF/lib/libavcodec.a" ]; then
    echo "== FFmpeg 8.1 (minimal, static, $ARCH)"
    [ -f "$REPO/ref/ffmpeg-8.1.tar.xz" ] || curl -sSfL -o "$REPO/ref/ffmpeg-8.1.tar.xz" https://ffmpeg.org/releases/ffmpeg-8.1.tar.xz
    rm -rf "$M/ffmpeg-8.1"; tar -xJf "$REPO/ref/ffmpeg-8.1.tar.xz" -C "$M"
    B="$M/ffmpeg-8.1/build"
    mkdir -p "$B"; cd "$B"
    ASM=--enable-asm; [ "$ARCH" = x86_64 ] && ASM=--enable-x86asm
    ../configure \
        --prefix="$FF" --enable-static --disable-shared --enable-pic \
        --disable-everything --disable-autodetect --disable-programs --disable-doc \
        --disable-network --disable-avdevice --disable-avfilter --disable-swscale --disable-swresample \
        --enable-decoder=h264 --enable-parser=h264 \
        --enable-encoder=aac \
        --enable-muxer=mp4 --enable-protocol=file \
        --enable-videotoolbox --enable-hwaccel=h264_videotoolbox \
        $ASM > configure.log 2>&1 || { tail -30 configure.log; exit 1; }
    make -j"$(sysctl -n hw.ncpu)" > make.log 2>&1 || { tail -40 make.log; exit 1; }
    make install > install.log 2>&1
    cp ../COPYING.LGPLv2.1 "$FF/"
fi

# ---- SDL 2, static
SDLV=2.32.10
SDLP="$M/sdl2"
if [ ! -f "$SDLP/lib/libSDL2.a" ]; then
    echo "== SDL $SDLV (static, $ARCH)"
    [ -f "$REPO/ref/SDL2-$SDLV.tar.gz" ] || curl -sSfL -o "$REPO/ref/SDL2-$SDLV.tar.gz" "https://github.com/libsdl-org/SDL/releases/download/release-$SDLV/SDL2-$SDLV.tar.gz"
    rm -rf "$M/SDL2-$SDLV"; tar -xzf "$REPO/ref/SDL2-$SDLV.tar.gz" -C "$M"
    cmake -S "$M/SDL2-$SDLV" -B "$M/SDL2-$SDLV/build" -DCMAKE_BUILD_TYPE=Release \
        -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST=OFF -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET" -DCMAKE_INSTALL_PREFIX="$SDLP" > "$M/sdl-cmake.log" 2>&1 || { tail -30 "$M/sdl-cmake.log"; exit 1; }
    cmake --build "$M/SDL2-$SDLV/build" -j"$(sysctl -n hw.ncpu)" > "$M/sdl-build.log" 2>&1 || { tail -40 "$M/sdl-build.log"; exit 1; }
    cmake --install "$M/SDL2-$SDLV/build" > /dev/null
    cp "$M/SDL2-$SDLV/LICENSE.txt" "$SDLP/"
fi

# ---- the viewer, statically linked against SDL 2 and libusb
echo "== raw-view ($ARCH)"
USBP=$(brew --prefix libusb)
OUT="$REPO/dist/build-macos-$ARCH"
rm -rf "$OUT"; mkdir -p "$OUT"
# sdl2-config --static-libs, without -lSDL2 (the .a below instead of the dylib)
SDL_STATIC=$("$SDLP/bin/sdl2-config" --static-libs | sed -e 's/-lSDL2main//' -e 's/-lSDL2//' -e "s#-L[^ ]*##g")
cd "$HERE"
xxd -i clarity.metal > clarity_shader.h
clang -O2 -Wall -fobjc-arc -I"$SDLP/include" $("$SDLP/bin/sdl2-config" --cflags) -c clarity.m -o "$OUT/clarity.o"
clang -O2 -Wall -DSFT_H264 -DSFT_MP4 -DSFT_VERSION="\"$VER\"" \
    -I"$FF/include" -I"$SDLP/include" $("$SDLP/bin/sdl2-config" --cflags) -I"$USBP/include" \
    -o "$OUT/switch-frame-tap-viewer" raw-view.c "$OUT/clarity.o" \
    "$FF/lib/libavformat.a" "$FF/lib/libavcodec.a" "$FF/lib/libavutil.a" \
    -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework CoreServices -framework Metal -framework QuartzCore \
    "$SDLP/lib/libSDL2.a" $SDL_STATIC \
    "$USBP/lib/libusb-1.0.a" -framework IOKit -framework CoreFoundation -framework Security \
    -liconv -lm
strip "$OUT/switch-frame-tap-viewer"
echo "   links to: $(otool -L "$OUT/switch-frame-tap-viewer" | tail -n +2 | awk '{print $1}' | tr '\n' ' ')"
if otool -L "$OUT/switch-frame-tap-viewer" | grep -q "/opt/homebrew\|/usr/local/"; then
    echo "   it still links to a Homebrew library - not portable"; exit 1
fi

# ---- the app
APP="$OUT/Switch Frame Tap.app"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp "$OUT/switch-frame-tap-viewer" "$APP/Contents/MacOS/"
# the app opens the viewer's menu (--app), as the Windows and Linux launchers do
cat > "$APP/Contents/MacOS/SwitchFrameTap" <<'SH'
#!/bin/sh
exec "$(dirname "$0")/switch-frame-tap-viewer" --app "$@"
SH
chmod +x "$APP/Contents/MacOS/SwitchFrameTap"
MINOS=$(otool -l "$OUT/switch-frame-tap-viewer" | awk '/minos/ && !seen++ {print $2}')
MINOS=${MINOS:-$MACOSX_DEPLOYMENT_TARGET}
cat > "$APP/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key><string>Switch Frame Tap</string>
    <key>CFBundleDisplayName</key><string>Switch Frame Tap</string>
    <key>CFBundleIdentifier</key><string>io.github.tomasuribe.switchframetap</string>
    <key>CFBundleVersion</key><string>$BUNDLE_VERSION</string>
    <key>CFBundleShortVersionString</key><string>$BUNDLE_VERSION</string>
    <key>CFBundleExecutable</key><string>SwitchFrameTap</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>LSMinimumSystemVersion</key><string>$MINOS</string>
    <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PLIST
plutil -lint "$APP/Contents/Info.plist"
if [ "${SFT_MACOS_TEST:-0}" = 1 ]; then
    VIEWER="$APP/Contents/MacOS/switch-frame-tap-viewer"
    lipo "$VIEWER" -verify_arch "$ARCH"
    clang -std=c99 -O2 -Wall -Wextra -Werror -I"$FF/include" "$REPO/tools/test/vt_map_test.c" \
        "$FF/lib/libavutil.a" -framework VideoToolbox -framework CoreMedia -framework CoreVideo \
        -framework CoreFoundation -framework CoreServices -liconv -lm -o "$M/vt-map-test"
    "$M/vt-map-test"
    python3 "$REPO/tools/test/batch_replay.py" "$VIEWER"
    python3 "$REPO/tools/test/pacing_replay.py" "$VIEWER"
fi
mkdir -p "$OUT/licenses"
cp "$REPO/LICENSE" "$OUT/licenses/switch-frame-tap-GPL-2.0.txt"
cp "$REPO/third_party/fsr1/license.txt" "$OUT/licenses/AMD-FidelityFX-FSR1-MIT.txt"; cp "$REPO/third_party/nis/licence.txt" "$OUT/licenses/NVIDIA-Image-Scaling-MIT.txt"   # v0.7.11: the upscalers' shaders
cp "$FF/COPYING.LGPLv2.1" "$OUT/licenses/FFmpeg-LGPL-2.1.txt"
cp "$REPO/third_party/nunito/OFL.txt" "$OUT/licenses/Nunito-OFL-1.1.txt"   # v0.7.26: the menus' font
cp "$SDLP/LICENSE.txt" "$OUT/licenses/SDL2-zlib.txt"
cp "$USBP/COPYING" "$OUT/licenses/libusb-LGPL-2.1.txt" 2>/dev/null || true
cat > "$OUT/README.txt" <<TXT
Switch Frame Tap $VER - the viewer for macOS ($ARCH, macOS $MINOS or newer)

Drag "Switch Frame Tap.app" to Applications. It is not signed by Apple: the
first time, right-click it and choose Open (or run
  xattr -dr com.apple.quarantine "/Applications/Switch Frame Tap.app"
in Terminal). No driver is needed for USB on macOS.

FFmpeg (H.264, AAC, MP4), SDL 2 and libusb are built in.
To try read-only VideoToolbox mapping, quit the app and run in Terminal
  open -a "Switch Frame Tap" --args --vt-map
For an updated USB sysmodule you can also add --gpu-events (experimental).
Launch normally to use your saved decoder and the standard USB mode again.
https://github.com/TomasUribe/switch-frame-tap
TXT
ZIP="$REPO/dist/switch-frame-tap-$VER-macos-$ARCH.zip"
rm -f "$ZIP"
(cd "$OUT" && ditto -c -k --sequesterRsrc . "$ZIP")
echo "== $ZIP"
