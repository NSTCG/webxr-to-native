#!/usr/bin/env bash
# Ogg Vorbis decoding (decodeAudioData, host/audio/decode.cpp): the official Xiph release tarballs of libogg
# and libvorbis, sources only, compiled into every host by host/vorbis.cmake (libvorbisfile over memory callbacks;
# the encoder only into host/tests). Replaces stb_vorbis, whose fuzzing history (unbounded allocations, an
# out-of-bounds write in comment-header parsing in 1.22) ruled it out for untrusted pages. tools/setup.sh and
# tools/setup-linux.sh run this; it also runs alone. Pinned here (THIRD_PARTY_NOTICES.md lists them); the checksums are the ones in
# downloads.xiph.org's SHA256SUMS of each directory, checked again here.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; TP="$ROOT/third_party"
log(){ printf '\033[1;34m[vorbis]\033[0m %s\n' "$*"; }
sha256_ok() {
  if command -v sha256sum >/dev/null; then echo "$1  $2" | sha256sum -c - >/dev/null
  elif command -v shasum >/dev/null; then echo "$1  $2" | shasum -a 256 -c - >/dev/null
  else echo "no sha256sum or shasum to check $2" >&2; exit 1; fi
}
# fetch <dir under third_party> <url> <sha256> <directory inside the tarball>
fetch() {
  local dest="$TP/$1" url="$2" sha="$3" inner="$4"
  [ -f "$dest/.stamp-$inner" ] && return 0
  local tmp; tmp="$(mktemp -d)"
  log "download $(basename "$url")"
  curl -fsSL --retry 3 -o "$tmp/a.tar.gz" "$url"
  sha256_ok "$sha" "$tmp/a.tar.gz" || { rm -rf "$tmp"; echo "checksum mismatch: $url" >&2; exit 1; }
  tar xzf "$tmp/a.tar.gz" -C "$tmp"
  rm -rf "$dest"; mv "$tmp/$inner" "$dest"; rm -rf "$tmp"
  touch "$dest/.stamp-$inner"
}
fetch ogg https://downloads.xiph.org/releases/ogg/libogg-1.3.6.tar.gz \
  83e6704730683d004d20e21b8f7f55dcb3383cdf84c0daedf30bde175f774638 libogg-1.3.6
fetch vorbis https://downloads.xiph.org/releases/vorbis/libvorbis-1.3.7.tar.gz \
  0e982409a9c3fc82ee06e08205b1355e5c6aa4c36bca58146ef399621b0ce5ab libvorbis-1.3.7
log "libogg 1.3.6, libvorbis 1.3.7"
