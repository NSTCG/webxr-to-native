// video.elements: the Y'CbCr conversion (video/yuv.h), the WebM demuxer's video track (audio/webm.cpp) and, where
// the build has libvpx, the player over real clips (video/player.cpp, video/decode.cpp).
//
// The clips, host/tests/data: five bars (black, white, red, green, blue) under a strip that is 0x20, 0x60, 0xA0
// then 0xE0 grey for half a second each, 128x72 at 24 fps, a key frame every 12 frames:
//   BARS="color=c=black:s=128x72:r=24:d=2,format=gbrp,drawbox=x=26:y=0:w=26:h=72:color=white:t=fill,
//     drawbox=x=52:y=0:w=26:h=72:color=0xFF0000:t=fill,drawbox=x=78:y=0:w=26:h=72:color=0x00FF00:t=fill,
//     drawbox=x=104:y=0:w=24:h=72:color=0x0000FF:t=fill,drawbox=x=0:y=0:w=128:h=16:color=0x202020:t=fill:enable='lt(t,0.5)',
//     drawbox=x=0:y=0:w=128:h=16:color=0x606060:t=fill:enable='between(t,0.5,0.999)',
//     drawbox=x=0:y=0:w=128:h=16:color=0xA0A0A0:t=fill:enable='between(t,1,1.499)',
//     drawbox=x=0:y=0:w=128:h=16:color=0xE0E0E0:t=fill:enable='gte(t,1.5)'"
//   vp9-bars.webm (VP9, BT.709, studio range, 2 s):
//     ffmpeg -f lavfi -i "$BARS,scale=out_color_matrix=bt709:out_range=limited,format=yuv420p"
//       -c:v libvpx-vp9 -colorspace bt709 -color_range tv -g 12 -crf 18 -b:v 0 -an vp9-bars.webm
//   vp9-full.webm (VP9, BT.709, full range, 0.5 s): out_range=full, -color_range pc, -t 0.5
//   vp8-bars.webm (VP8, BT.601, studio range, 1 s, with a Vorbis track):
//     ffmpeg -f lavfi -i "$BARS,scale=out_color_matrix=bt601:out_range=limited,format=yuv420p"
//       -f lavfi -i "sine=frequency=440:sample_rate=48000:duration=2" -t 1 -c:v libvpx -g 12 -crf 10 -b:v 200k
//       -c:a libvorbis -q:a 0 vp8-bars.webm
#include "audio/webm.h"
#include "video/player.h"
#include "video/yuv.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace host;
using namespace host::video;
static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static std::vector<uint8_t> data(const char* name) {
  std::string dir = __FILE__; dir = dir.substr(0, dir.find_last_of('/') + 1);
  std::ifstream f(dir + "data/" + name, std::ios::binary);
  CHECK(f.good(), "host/tests/data/%s not found", name);
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
static bool near(const uint8_t* p, int r, int g, int b, int tol) { return std::abs(p[0] - r) <= tol && std::abs(p[1] - g) <= tol && std::abs(p[2] - b) <= tol && p[3] == 255; }

// 1. The conversion's arithmetic: studio range stretches 16-235 to 0-255, full range does not; each matrix turns
// its own primaries into pure red, green and blue.
static void testPixels() {
  uint8_t o[4];
  const YuvCoeffs s601 = yuvCoeffs(false, false), s709 = yuvCoeffs(true, false), f601 = yuvCoeffs(false, true), f709 = yuvCoeffs(true, true);
  for (const YuvCoeffs* c : {&s601, &s709}) {
    yuvPixel(*c, 16, 128, 128, o); CHECK(near(o, 0, 0, 0, 0), "studio black is %d %d %d", o[0], o[1], o[2]);
    yuvPixel(*c, 235, 128, 128, o); CHECK(near(o, 255, 255, 255, 0), "studio white is %d %d %d", o[0], o[1], o[2]);
    yuvPixel(*c, 126, 128, 128, o); CHECK(near(o, 128, 128, 128, 1), "studio mid grey is %d %d %d", o[0], o[1], o[2]);
    yuvPixel(*c, 0, 128, 128, o); CHECK(near(o, 0, 0, 0, 0), "below black clamps: %d", o[0]);
    yuvPixel(*c, 255, 128, 128, o); CHECK(near(o, 255, 255, 255, 0), "above white clamps: %d", o[0]);
  }
  for (const YuvCoeffs* c : {&f601, &f709}) {
    yuvPixel(*c, 0, 128, 128, o); CHECK(near(o, 0, 0, 0, 0), "full black");
    yuvPixel(*c, 255, 128, 128, o); CHECK(near(o, 255, 255, 255, 0), "full white");
    yuvPixel(*c, 16, 128, 128, o); CHECK(near(o, 16, 16, 16, 0), "full range keeps 16 as 16, got %d", o[0]);
  }
  // The primaries, encoded here from the matrix's definition: Y = kr R + kg G + kb B, Cb = (B - Y) / (2 (1 - kb)),
  // Cr = (R - Y) / (2 (1 - kr)), scaled into each range.
  struct M { bool bt709, full; double kr, kb; };
  for (const M& m : {M{false, false, 0.299, 0.114}, M{true, false, 0.2126, 0.0722}, M{false, true, 0.299, 0.114}, M{true, true, 0.2126, 0.0722}}) {
    const YuvCoeffs c = yuvCoeffs(m.bt709, m.full); const double kg = 1 - m.kr - m.kb;
    const int rgb[5][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}, {40, 120, 200}};
    for (const auto& p : rgb) {
      const double r = p[0] / 255.0, g = p[1] / 255.0, b = p[2] / 255.0, y = m.kr * r + kg * g + m.kb * b, cb = (b - y) / (2 * (1 - m.kb)), cr = (r - y) / (2 * (1 - m.kr));
      const int Y = (int)std::lround(m.full ? y * 255 : 16 + y * 219), U = (int)std::lround(128 + cb * (m.full ? 255 : 224)), V = (int)std::lround(128 + cr * (m.full ? 255 : 224));
      yuvPixel(c, Y, U, V, o);
      CHECK(near(o, p[0], p[1], p[2], 3), "%s %s: %d %d %d came back as %d %d %d", m.bt709 ? "709" : "601", m.full ? "full" : "studio", p[0], p[1], p[2], o[0], o[1], o[2]);
    }
  }
  // The matrices differ: BT.601's green read as BT.709 is not green.
  yuvPixel(s709, 145, 54, 34, o); CHECK(!near(o, 0, 255, 0, 8), "601 green through the 709 matrix should be off");
}

// 2. The whole image against the per-pixel arithmetic: 4:2:0, 4:2:2 and 4:4:4, odd sizes, strides wider than the
// image, 8-bit and 10-bit samples; nothing written past the image.
template <class S> static void testImage(int w, int h, int xs, int ys, int bits, unsigned seed) {
  const int cw = (w + xs) >> xs, ch = (h + ys) >> ys, drop = bits - 8;
  const int yStride = (w + 3) * (int)sizeof(S), cStride = (cw + 5) * (int)sizeof(S);
  std::vector<uint8_t> y((size_t)yStride * h), u((size_t)cStride * ch), v((size_t)cStride * ch), out((size_t)w * h * 4 + 16, 0xAB), ref((size_t)w * h * 4);
  srand(seed);
  const auto fill = [&](std::vector<uint8_t>& p) { S* s = (S*)p.data(); for (size_t i = 0; i < p.size() / sizeof(S); i++) s[i] = (S)(rand() & ((1 << bits) - 1)); };
  fill(y); fill(u); fill(v);
  const YuvCoeffs c = yuvCoeffs(seed & 1, seed & 2);
  yuvToRgba<S>(y.data(), yStride, u.data(), cStride, v.data(), cStride, w, h, xs, ys, drop, c, out.data());
  for (int r = 0; r < h; r++)
    for (int x = 0; x < w; x++) {
      const S* yr = (const S*)(y.data() + (size_t)r * yStride); const S* ur = (const S*)(u.data() + (size_t)(r >> ys) * cStride); const S* vr = (const S*)(v.data() + (size_t)(r >> ys) * cStride);
      yuvPixel(c, yr[x] >> drop, ur[x >> xs] >> drop, vr[x >> xs] >> drop, &ref[((size_t)r * w + x) * 4]);
    }
  CHECK(memcmp(out.data(), ref.data(), ref.size()) == 0, "%dx%d shifts %d %d, %d bits: the image differs from the per-pixel arithmetic", w, h, xs, ys, bits);
  for (size_t i = ref.size(); i < out.size(); i++) if (out[i] != 0xAB) { CHECK(false, "%dx%d: wrote past the image", w, h); break; }
}

// 3. The demuxer's video track: size, codec, one timestamp a packet in order, the audio track beside it.
static void testDemux() {
  std::string err;
  const std::vector<uint8_t> vp9 = data("vp9-bars.webm");
  audio::WebmVideo v;
  CHECK(audio::demuxWebm(vp9.data(), vp9.size(), nullptr, &v, &err), "vp9-bars.webm: %s", err.c_str());
  CHECK(v.codec == "V_VP9" && v.width == 128 && v.height == 72, "track: %s %ux%u", v.codec.c_str(), v.width, v.height);
  CHECK(v.packets.size() == 48 && v.timestampsNs.size() == 48, "%zu packets, %zu timestamps", v.packets.size(), v.timestampsNs.size());
  bool rising = true; for (size_t i = 1; i < v.timestampsNs.size(); i++) rising = rising && v.timestampsNs[i] > v.timestampsNs[i - 1];
  CHECK(rising && v.timestampsNs[0] == 0 && v.timestampsNs[24] == 1000000000 && v.timestampsNs[47] == 1958000000, "timestamps: first %lld, 24th %lld, last %lld",
        (long long)v.timestampsNs[0], (long long)v.timestampsNs[24], (long long)v.timestampsNs[47]);

  const std::vector<uint8_t> vp8 = data("vp8-bars.webm");
  audio::WebmVideo v8; audio::WebmAudio a8; err.clear();
  CHECK(audio::demuxWebm(vp8.data(), vp8.size(), &a8, &v8, &err), "vp8-bars.webm: %s", err.c_str());
  CHECK(v8.codec == "V_VP8" && v8.packets.size() == 24 && a8.codec == "A_VORBIS" && !a8.packets.empty(), "vp8: %s, %zu video and %zu audio packets", v8.codec.c_str(), v8.packets.size(), a8.packets.size());
  // the audio-only call still finds the audio of a file that has video too, and a file with none is refused
  audio::WebmAudio only; err.clear();
  CHECK(audio::demuxWebm(vp8.data(), vp8.size(), &only, &err) && only.packets.size() == a8.packets.size(), "audio of a video file: %s", err.c_str());
  audio::WebmAudio none; err.clear();
  CHECK(!audio::demuxWebm(vp9.data(), vp9.size(), &none, &err) && err.find("audio track") != std::string::npos, "a video-only file has no audio: %s", err.c_str());
}

// 4. TimecodeScale (in the Segment's Info) is the length of a timestamp tick: the same file with a tick ten times
// shorter has timestamps a tenth as long.
static void testTimecodeScale() {
  std::vector<uint8_t> b = data("vp9-bars.webm");
  // The element as ffmpeg writes it: ID 2A D7 B1, size 1 | 3 bytes, the value 1 000 000 (0F 42 40).
  const uint8_t pat[] = {0x2A, 0xD7, 0xB1, 0x83, 0x0F, 0x42, 0x40};
  size_t at = 0; bool found = false;
  for (; at + sizeof pat <= b.size(); at++) if (!memcmp(b.data() + at, pat, sizeof pat)) { found = true; break; }
  CHECK(found, "no TimecodeScale of 1 ms in vp9-bars.webm");
  if (!found) return;
  b[at + 4] = 0x01; b[at + 5] = 0x86; b[at + 6] = 0xA0;  // 100 000 ns
  audio::WebmVideo v; std::string err;
  CHECK(audio::demuxWebm(b.data(), b.size(), nullptr, &v, &err), "%s", err.c_str());
  CHECK(v.timestampsNs.size() == 48 && v.timestampsNs[24] == 100000000 && v.timestampsNs[47] == 195800000, "with 0.1 ms ticks: 24th %lld, last %lld",
        v.timestampsNs.size() > 24 ? (long long)v.timestampsNs[24] : -1, v.timestampsNs.size() > 47 ? (long long)v.timestampsNs[47] : -1);
}

// 5. A file cut off anywhere is read as far as it goes and never past its end: each prefix is demuxed in a buffer
// of exactly its length (an address sanitizer build makes a read past it fail), for audio alone and for both.
static void testTruncated() {
  for (const char* name : {"vp9-bars.webm", "vp8-bars.webm"}) {
    const std::vector<uint8_t> whole = data(name);
    size_t most = 0;
    for (size_t n = 0; n <= whole.size(); n++) {
      uint8_t* cut = (uint8_t*)malloc(n ? n : 1); memcpy(cut, whole.data(), n);
      audio::WebmVideo v; audio::WebmAudio a; std::string err;
      if (audio::demuxWebm(cut, n, &a, &v, &err)) { CHECK(v.packets.size() >= most, "%s cut at %zu: fewer packets than a shorter cut", name, n); most = v.packets.size(); }
      for (const audio::Packet& p : v.packets) CHECK(p.data >= cut && p.data + p.len <= cut + n, "%s cut at %zu: a packet reaches past the end", name, n);
      audio::WebmAudio only; err.clear(); audio::demuxWebm(cut, n, &only, &err);
      for (const audio::Packet& p : only.packets) CHECK(p.data >= cut && p.data + p.len <= cut + n, "%s cut at %zu: an audio packet reaches past the end", name, n);
      free(cut);
    }
  }
  // The case the cluster's timestamp used to be read in: the file ends right after a Timecode element's header
  // that declares 8 bytes.
  const uint8_t ebml[] = {0x1A, 0x45, 0xDF, 0xA3, 0x80, 0x18, 0x53, 0x80, 0x67, 0xFF, 0x1F, 0x43, 0xB6, 0x75, 0x90, 0xE7, 0x88};
  uint8_t* cut = (uint8_t*)malloc(sizeof ebml); memcpy(cut, ebml, sizeof ebml);
  audio::WebmVideo v; audio::WebmAudio a; std::string err;
  CHECK(!audio::demuxWebm(cut, sizeof ebml, &a, &v, &err), "a file with no tracks is refused");
  free(cut);
}

#ifdef HOST_HAS_VPX
static const uint8_t* px(const VideoPlayer::Frame& f, int x, int y) { return f.rgba + ((size_t)y * f.width + x) * 4; }
// The strip's grey at the frame's top, and the five bars below it.
static void checkBars(const VideoPlayer::Frame& f, int strip, int tol, const char* what) {
  CHECK(f.rgba && f.width == 128 && f.height == 72, "%s: no 128x72 frame", what);
  if (!f.rgba) return;
  const int want[5][3] = {{0, 0, 0}, {255, 255, 255}, {255, 0, 0}, {0, 255, 0}, {0, 0, 255}};
  for (int i = 0; i < 5; i++) {
    const uint8_t* p = px(f, 13 + i * 26, 48);
    CHECK(near(p, want[i][0], want[i][1], want[i][2], tol), "%s: bar %d is %d %d %d, want %d %d %d", what, i, p[0], p[1], p[2], want[i][0], want[i][1], want[i][2]);
  }
  const uint8_t* s = px(f, 64, 6);
  CHECK(near(s, strip, strip, strip, tol), "%s: the strip is %d %d %d, want %d", what, s[0], s[1], s[2], strip);
}

// 6. The player: colours as encoded (not washed out), frames at their times, a seek that shows its frame at once
// and matches the frame playing reaches, the end.
static void testPlayer() {
  std::string err;
  const std::vector<uint8_t> vp9 = data("vp9-bars.webm");
  VideoPlayer p;
  CHECK(p.open(vp9.data(), vp9.size(), &err), "open vp9-bars.webm: %s", err.c_str());
  CHECK(p.info().width == 128 && p.info().height == 72 && std::fabs(p.info().durationSec - 2.0) < 0.01 && !p.info().hasAudio, "info: %ux%u, %.3f s", p.info().width, p.info().height, p.info().durationSec);
  VideoPlayer::Frame f = p.frame();
  CHECK(f.changed, "the first frame is there after open");
  checkBars(f, 0x20, 6, "vp9 first frame");
  CHECK(!p.frame().changed, "a frame is new once");

  // paused: a tick does nothing, a seek shows the frame at its time
  p.tick(1.0); CHECK(p.currentTime() == 0 && !p.frame().changed, "paused: the clock stands");
  p.seek(1.2); f = p.frame();
  CHECK(f.changed && std::fabs(p.currentTime() - 1.2) < 1e-9, "a paused seek decodes its frame");
  checkBars(f, 0xA0, 6, "seek to 1.2 s");
  const std::vector<uint8_t> at12(f.rgba, f.rgba + (size_t)f.width * f.height * 4);
  p.seek(0.6); checkBars(p.frame(), 0x60, 6, "seek back to 0.6 s");
  p.seek(1.9); checkBars(p.frame(), 0xE0, 6, "seek ahead to 1.9 s");
  p.seek(0); checkBars(p.frame(), 0x20, 6, "seek to 0");

  // playing from the start reaches the same frame a seek jumped to, byte for byte (a seek starts at a key frame)
  p.play();
  for (int i = 0; i < 29; i++) p.tick(1.0 / 24);  // 1.208 s: frame 29, as 1.2 s is
  f = p.frame();
  CHECK(f.changed && !memcmp(f.rgba, at12.data(), at12.size()), "frame 29 by playing differs from frame 29 by seeking");
  CHECK(!p.ended() && !p.paused(), "still playing");
  p.tick(5); CHECK(p.ended() && p.paused() && std::fabs(p.currentTime() - 2.0) < 0.01, "the end: ended, paused, at the duration");
  checkBars(p.frame(), 0xE0, 6, "the last frame");
  p.play(); CHECK(!p.ended() && p.currentTime() == 0, "play() at the end starts over");
  checkBars(p.frame(), 0x20, 6, "the first frame again");
  p.seek(NAN); CHECK(p.currentTime() == 0, "a NaN time is 0");
  p.seek(99); CHECK(std::fabs(p.currentTime() - 2.0) < 0.01, "a time past the end is the end");
  p.close();

  // full range: the same picture from samples that span 0-255
  const std::vector<uint8_t> full = data("vp9-full.webm");
  VideoPlayer pf; err.clear();
  CHECK(pf.open(full.data(), full.size(), &err), "open vp9-full.webm: %s", err.c_str());
  checkBars(pf.frame(), 0x20, 6, "vp9 full range");

  // VP8 (BT.601), with an audio track beside it
  const std::vector<uint8_t> vp8 = data("vp8-bars.webm");
  VideoPlayer p8; err.clear();
  CHECK(p8.open(vp8.data(), vp8.size(), &err), "open vp8-bars.webm: %s", err.c_str());
  CHECK(p8.info().hasAudio && std::fabs(p8.info().durationSec - 1.0) < 0.01, "vp8 info: audio %d, %.3f s", p8.info().hasAudio, p8.info().durationSec);
  checkBars(p8.frame(), 0x20, 10, "vp8 first frame");
  p8.seek(0.7); checkBars(p8.frame(), 0x60, 10, "vp8 seek to 0.7 s");
  p8.seek(0.1); checkBars(p8.frame(), 0x20, 10, "vp8 seek back to 0.1 s");

  // not a video: refused with a reason, and the player is as closed
  VideoPlayer bad; err.clear();
  const std::vector<uint8_t> tone = data("vorbis-tone.webm");
  CHECK(!bad.open(tone.data(), tone.size(), &err) && !err.empty() && !bad.frame().rgba, "an audio-only file is refused: %s", err.c_str());
  err.clear(); std::vector<uint8_t> cutv(vp9.begin(), vp9.begin() + 300);
  CHECK(!bad.open(cutv.data(), cutv.size(), &err) && !err.empty(), "a file cut before its first frame is refused: %s", err.c_str());
}
#endif

int main() {
  testPixels();
  unsigned seed = 1;
  for (int w : {1, 2, 15, 16, 33}) for (int h : {1, 2, 9}) {
    testImage<uint8_t>(w, h, 1, 1, 8, seed++); testImage<uint8_t>(w, h, 1, 0, 8, seed++); testImage<uint8_t>(w, h, 0, 0, 8, seed++);
    testImage<uint16_t>(w, h, 1, 1, 10, seed++); testImage<uint16_t>(w, h, 0, 0, 12, seed++);
  }
  testDemux();
  testTimecodeScale();
  testTruncated();
#ifdef HOST_HAS_VPX
  testPlayer();
#else
  puts("(built without libvpx: the player's tests skipped)");
#endif
  if (failures) { fprintf(stderr, "video_test: %d failure(s)\n", failures); return 1; }
  puts("video_test ok"); return 0;
}
