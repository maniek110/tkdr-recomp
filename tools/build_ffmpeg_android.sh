#!/bin/sh
# Build the minimal FFmpeg (H.264 decoder + parser only) for Android into
# third_party/ffmpeg/android-<abi>. Needs the Android NDK (r27+) and a POSIX
# shell (on Windows: Git Bash). Usage:
#   tools/build_ffmpeg_android.sh [abi ...]     (default: arm64-v8a x86_64)
# Environment: ANDROID_NDK_ROOT (or NDK), ANDROID_API (default 26).
set -e
VER=7.1.1
ROOT=$(cd "$(dirname "$0")/.." && pwd)
DIR=$ROOT/third_party/ffmpeg
API=${ANDROID_API:-26}
: "${ANDROID_NDK_ROOT:=$NDK}"
if [ -z "$ANDROID_NDK_ROOT" ]; then
  for d in "$ROOT/../../sdk/ndk"/* "$LOCALAPPDATA/Android/Sdk/ndk"/* /e/Android/sdk/ndk/* /c/Android/sdk/ndk/*; do
    [ -d "$d/toolchains/llvm/prebuilt" ] && ANDROID_NDK_ROOT=$d
  done
fi
[ -d "$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt" ] || { echo "NDK not found (set ANDROID_NDK_ROOT)" >&2; exit 1; }
HOST=$(ls "$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt" | head -1)
# native (Windows) make needs C:/... style paths, not the MSYS /c/... ones
mspath() { case "$(uname -s)" in MINGW*|MSYS*) cygpath -m "$1" ;; *) printf '%s\n' "$1" ;; esac; }
BIN=$(mspath "$(cd "$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/$HOST/bin" && pwd)")
SYSROOT=$(mspath "$(cd "$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/$HOST/sysroot" && pwd)")
ROOT=$(mspath "$ROOT")
DIR=$(mspath "$DIR")
echo "NDK $ANDROID_NDK_ROOT ($HOST), API $API"
[ "${1:-}" ] || set -- arm64-v8a x86_64

mkdir -p "$DIR"
if [ ! -d "$DIR/ffmpeg-$VER" ]; then
  cd "$DIR"
  curl -fsSL --retry 2 --retry-all-errors --connect-timeout 20 https://ffmpeg.org/releases/ffmpeg-$VER.tar.xz | tar xJ || {
    echo "ffmpeg.org unavailable, using the GitHub mirror" >&2
    rm -rf "ffmpeg-$VER" && mkdir "ffmpeg-$VER"
    curl -fsSL --retry 5 --retry-all-errors https://github.com/FFmpeg/FFmpeg/archive/refs/tags/n$VER.tar.gz |
      tar xz --strip-components=1 -C "ffmpeg-$VER"
  }
fi

COMMON="--disable-everything --enable-decoder=h264 --enable-parser=h264 --disable-programs --disable-doc
  --disable-avdevice --disable-avformat --disable-avfilter --disable-swresample --disable-swscale
  --disable-network --disable-iconv --disable-zlib --disable-bzlib --disable-lzma --disable-securetransport
  --disable-videotoolbox --disable-audiotoolbox --disable-xlib --disable-sdl2 --disable-pthreads
  --disable-debug --enable-static --disable-shared --disable-asm --disable-stripping"

for abi in "$@"; do
  case "$abi" in
    arm64-v8a) arch=aarch64; cpu=armv8-a; triple=aarch64-linux-android ;;
    x86_64)    arch=x86_64;  cpu=x86-64;  triple=x86_64-linux-android ;;
    *) echo "unsupported ABI: $abi" >&2; exit 2 ;;
  esac
  out=$DIR/android-$abi
  [ -f "$out/lib/libavcodec.a" ] && { echo "$abi: already built"; continue; }
  wrap=$DIR/build-android-$abi/wrap
  rm -rf "$DIR/build-android-$abi" && mkdir -p "$wrap" && cd "$DIR/build-android-$abi"
  # wrappers so configure's toolchain probes and the NDK clang agree on the target
  cat > "$wrap/cc" <<EOF
#!/bin/sh
exec "$BIN/clang" --target=$triple$API --sysroot="$SYSROOT" "\$@"
EOF
  cp "$wrap/cc" "$wrap/cxx"
  sed -i 's/clang"/clang++"/' "$wrap/cxx"
  chmod +x "$wrap/cc" "$wrap/cxx"
  echo "=== configuring $abi ($arch, $cpu)"
  "$DIR/ffmpeg-$VER/configure" --prefix="$out" $COMMON \
    --enable-cross-compile --target-os=android --arch=$arch --cpu=$cpu --sysroot="$SYSROOT" \
    --cc="$wrap/cc" --cxx="$wrap/cxx" --ar="$BIN/llvm-ar" --ranlib="$BIN/llvm-ranlib" --nm="$BIN/llvm-nm" \
    > configure.log 2>&1 || { tail -30 configure.log; exit 1; }
  # configure records its own location with MSYS /c/... paths; native make wants C:/...
  SRC_MSYS=$(cd "$DIR/ffmpeg-$VER" && pwd)
  SRC_NATIVE=$(mspath "$SRC_MSYS")
  if [ "$SRC_MSYS" != "$SRC_NATIVE" ]; then
    grep -rlF "$SRC_MSYS" . 2>/dev/null | while read -r f; do sed -i "s|$SRC_MSYS|$SRC_NATIVE|g" "$f"; done
  fi
  echo "=== building $abi"
  make -j8 > make.log 2>&1 || { tail -30 make.log; exit 1; }
  make install > install.log 2>&1 || true
  [ -f "$out/lib/libavcodec.a" ] && [ -f "$out/lib/libavutil.a" ] || { tail -30 install.log; exit 1; }
  # `make install` passes every header in one install(1) call, which is longer
  # than the Windows command line limit; copy the headers straight from the tree.
  for lib in libavcodec libavutil; do
    mkdir -p "$out/include/$lib"
    cp -f "$DIR/ffmpeg-$VER/$lib"/*.h "$out/include/$lib/"
    cp -f "$DIR/build-android-$abi/$lib"/*.h "$out/include/$lib/" 2>/dev/null || true
    for a in aarch64 x86 arm; do
      if [ -d "$DIR/ffmpeg-$VER/$lib/$a" ]; then
        mkdir -p "$out/include/$lib/$a"
        cp -f "$DIR/ffmpeg-$VER/$lib/$a"/*.h "$out/include/$lib/$a/"
      fi
    done
  done
  echo "$abi: $out/lib/libavcodec.a $(wc -c < "$out/lib/libavcodec.a") bytes"
done
echo "ffmpeg (android) ready in $DIR/android-*"
