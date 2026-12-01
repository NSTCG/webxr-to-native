#!/usr/bin/env bash
# <video> playback for games that ask for it (host.json video.elements): libvpx, the VP8 / VP9 decoders only, built
# with the host's NDK into a static library for the APK (third_party/libvpx: include/, lib/arm64-v8a/libvpx.a), which
# host/video.cmake links. tools/game.mjs runs this on demand (pack.mjs). The desktop hosts take the system's libvpx
# through pkg-config instead (macOS: brew install libvpx; Linux: libvpx-dev). Pinned here; the sha256 is the one
# Homebrew's formula records for the same archive.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; TP="$ROOT/third_party"
VER=1.17.0
log(){ printf '\033[1;34m[video]\033[0m %s\n' "$*"; }
fail(){ echo "setup-video: $*" >&2; exit 1; }
sha256_ok() {
  if command -v sha256sum >/dev/null; then echo "$1  $2" | sha256sum -c - >/dev/null
  elif command -v shasum >/dev/null; then echo "$1  $2" | shasum -a 256 -c - >/dev/null
  else echo "no sha256sum or shasum to check $2" >&2; exit 1; fi
}
DEST="$TP/libvpx"; ABI=arm64-v8a
if [ ! -f "$DEST/.stamp-$VER" ]; then
  source "$ROOT/tools/env.sh"   # ANDROID_NDK_HOME: the host's NDK
  [ -f "$ANDROID_NDK_HOME/source.properties" ] || fail "no NDK at $ANDROID_NDK_HOME (tools/setup.sh)"
  case "$(uname -s)" in Darwin) HOST_TAG=darwin-x86_64;; Linux) HOST_TAG=linux-x86_64;; *) fail "builds on macOS or Linux";; esac
  BIN="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/$HOST_TAG/bin"
  [ -x "$BIN/aarch64-linux-android29-clang" ] || fail "no NDK compiler at $BIN"
  URL=https://github.com/webmproject/libvpx/archive/refs/tags/v$VER.tar.gz
  SHA=1020f184046187baa2985dbde38e0691f49c44088bca7a1842b0236c6081dc0a
  tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
  log "download libvpx $VER"
  curl -fsSL --retry 3 -o "$tmp/a.tar.gz" "$URL"
  sha256_ok "$SHA" "$tmp/a.tar.gz" || fail "checksum mismatch: $URL"
  mkdir -p "$tmp/src" "$tmp/build" "$tmp/out"
  tar -xf "$tmp/a.tar.gz" -C "$tmp/src" --strip-components 1
  # The decoders alone: no encoders, tools, examples or tests. 8-bit pipelines (no --enable-vp9-highbitdepth: it
  # slows every decode, and a 10-bit stream is refused with an error the page gets). Position independent, since it
  # goes into the host's shared library. API 29, as the host (android/app/build.gradle).
  log "configure + build for $ABI (a few minutes)"
  ( cd "$tmp/build"
    export CC="$BIN/aarch64-linux-android29-clang" CXX="$BIN/aarch64-linux-android29-clang++"
    export AR="$BIN/llvm-ar" AS="$BIN/aarch64-linux-android29-clang" LD="$BIN/aarch64-linux-android29-clang"
    export STRIP="$BIN/llvm-strip" NM="$BIN/llvm-nm"
    "$tmp/src/configure" --target=arm64-android-gcc --prefix="$tmp/out" \
      --disable-examples --disable-tools --disable-docs --disable-unit-tests \
      --disable-vp8-encoder --disable-vp9-encoder --enable-vp8-decoder --enable-vp9-decoder \
      --disable-webm-io --disable-libyuv --enable-pic --enable-static --disable-shared > "$tmp/configure.log" 2>&1 \
      || { tail -30 "$tmp/configure.log" >&2; fail "libvpx configure failed"; }
    make -j"$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)" > "$tmp/make.log" 2>&1 || { tail -30 "$tmp/make.log" >&2; fail "libvpx build failed"; }
    make install > "$tmp/install.log" 2>&1 || { tail -30 "$tmp/install.log" >&2; fail "libvpx install failed"; } )
  rm -rf "$DEST"; mkdir -p "$DEST/lib/$ABI"
  cp -R "$tmp/out/include" "$DEST/include"
  cp "$tmp/out/lib/libvpx.a" "$DEST/lib/$ABI/libvpx.a"
  cp "$tmp/src/LICENSE" "$tmp/src/PATENTS" "$DEST/"
  touch "$DEST/.stamp-$VER"
fi
log "libvpx $VER (VP8 / VP9 decoders, $ABI)"
