// video.elements: the Y'CbCr conversion (video/yuv.h), the WebM demuxer's video track (audio/webm.cpp) and, where
// the build has libvpx, the player over real clips (video/player.cpp, video/decode.cpp): its decode thread, its
// seeks, and the fall back from a hardware decoder, which a stand-in plays here.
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
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <deque>
#include <string>
#include <thread>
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

// The 8-bit half-width path (NEON where there is any) against the per-pixel arithmetic: planar and semi-planar
// chroma, 4:2:0 and 4:2:2, sizes around the 16-pixel block, planes that end at their last sample.
static void testImage8(int w, int h, int uvStep, int ys, unsigned seed) {
  const int cw = (w + 1) / 2, ch = ys ? (h + 1) / 2 : h;
  const int yStride = w + 7, uvStride = cw * uvStep + 5;
  std::vector<uint8_t> y((size_t)yStride * h), u((size_t)uvStride * ch), v((size_t)uvStride * ch), out((size_t)w * h * 4 + 16, 0xAB), ref((size_t)w * h * 4);
  srand(seed);
  for (auto& b : y) b = (uint8_t)rand();
  for (auto& b : u) b = (uint8_t)rand();
  for (auto& b : v) b = (uint8_t)rand();
  const size_t uvLen = (size_t)uvStride * (ch - 1) + (size_t)(cw - 1) * uvStep + 1;
  std::vector<uint8_t> ue(u.begin(), u.begin() + uvLen), ve(v.begin(), v.begin() + uvLen);
  const YuvCoeffs c = yuvCoeffs(seed & 1, seed & 2);
  yuv8ToRgba(c, y.data(), yStride, ue.data(), uvStride, ve.data(), uvStride, uvStep, w, h, ys, out.data());
  for (int r = 0; r < h; r++)
    for (int x = 0; x < w; x++)
      yuvPixel(c, y[(size_t)r * yStride + x], u[(size_t)(r >> ys) * uvStride + (x / 2) * uvStep], v[(size_t)(r >> ys) * uvStride + (x / 2) * uvStep], &ref[((size_t)r * w + x) * 4]);
  CHECK(memcmp(out.data(), ref.data(), ref.size()) == 0, "%dx%d chroma step %d, row shift %d: the image differs from the per-pixel arithmetic", w, h, uvStep, ys);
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

// The player decodes on its own thread: these wait on it, a millisecond at a time, for at most ten seconds.
static void nap() { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
template <class F> static bool until(F&& f) { for (int i = 0; i < 10000; i++) { if (f()) return true; nap(); } return false; }
// Opens and waits for the first frame; false if the player failed.
static bool openAndLoad(VideoPlayer& p, const std::vector<uint8_t>& bytes, bool hardware, std::string* err, int* calls = nullptr) {
  auto n = std::make_shared<std::atomic<int>>(0);
  if (!p.open(bytes.data(), bytes.size(), hardware, [n] { (*n)++; }, err)) return false;
  until([&] { return p.state() != VideoPlayer::State::Loading; });
  until([&] { return n->load() > 0; });
  if (calls) *calls = n->load();
  if (p.state() != VideoPlayer::State::Ready) { *err = p.error(); return false; }
  p.tick(0, false);
  return true;
}
static bool settle(VideoPlayer& p, bool loop = false) { return until([&] { p.tick(0, loop); return !p.seeking(); }); }
static bool reach(VideoPlayer& p, int idx, bool loop = false) { return until([&] { p.tick(0, loop); return p.frameIndex() == idx; }); }

// 6. The player: colours as encoded (not washed out), every frame at its time, seeks that match the frame playing
// reaches, the end, around again with loop.
static void testPlayer() {
  std::string err; int calls = 0;
  const std::vector<uint8_t> vp9 = data("vp9-bars.webm");
  VideoPlayer p;
  CHECK(openAndLoad(p, vp9, false, &err, &calls) && calls == 1, "open vp9-bars.webm: %s (%d calls)", err.c_str(), calls);
  CHECK(p.info().width == 128 && p.info().height == 72 && std::fabs(p.info().durationSec - 2.0) < 0.01 && !p.info().hasAudio, "info: %ux%u, %.3f s", p.info().width, p.info().height, p.info().durationSec);
  CHECK(!p.stats().hardware && p.stats().decoder == "libvpx VP9", "decoder: %s", p.stats().decoder.c_str());
  VideoPlayer::Frame f = p.frame();
  CHECK(f.changed && !p.seeking() && p.frameIndex() == 0, "the first frame is there once loaded");
  checkBars(f, 0x20, 6, "vp9 first frame");
  CHECK(!p.frame().changed, "a frame is new once");

  // paused: a tick does not move the clock; a seek brings the frame at its time
  p.tick(1.0, false); CHECK(p.currentTime() == 0 && !p.frame().changed, "paused: the clock stands");
  p.seek(1.2);
  CHECK(p.seeking() && std::fabs(p.currentTime() - 1.2) < 1e-9, "a seek is under way, the clock at its time");
  CHECK(settle(p) && p.frameIndex() == 28, "the seek to 1.2 s ends on frame 28, got %d", p.frameIndex());
  f = p.frame(); CHECK(f.changed, "a paused seek shows its frame");
  checkBars(f, 0xA0, 6, "seek to 1.2 s");
  p.seek(1.21); settle(p);  // frame 29
  f = p.frame(); const std::vector<uint8_t> at29(f.rgba, f.rgba + (size_t)f.width * f.height * 4);
  p.seek(0.6); settle(p); checkBars(p.frame(), 0x60, 6, "seek back to 0.6 s");
  p.seek(1.9); settle(p); checkBars(p.frame(), 0xE0, 6, "seek ahead to 1.9 s");
  // seeks in a row: the last one counts
  p.seek(0.3); p.seek(1.7); p.seek(0);
  CHECK(settle(p) && p.frameIndex() == 0 && p.currentTime() == 0, "three seeks end on the last one's frame, got %d", p.frameIndex());
  checkBars(p.frame(), 0x20, 6, "seek to 0");

  // playing at the clip's pace shows every frame, none passed over; frame 29 is the frame the seek jumped to, byte
  // for byte (a seek starts at a key frame)
  // (the clock runs 5 ms ahead of the frame times, which the file rounds to milliseconds)
  p.play(); p.tick(0.005, false);
  bool every = true;
  for (int i = 1; i <= 29; i++) { p.tick(1.0 / 24, false); const bool ok = reach(p, i); if (!ok && every) fprintf(stderr, "  frame %d did not come (at %d, clock %.4f)\n", i, p.frameIndex(), p.currentTime()); every = every && ok; }
  f = p.frame();
  CHECK(every && p.stats().dropped == 0, "playing shows each frame in turn (%llu passed over)", (unsigned long long)p.stats().dropped);
  CHECK(f.rgba && !memcmp(f.rgba, at29.data(), at29.size()), "frame 29 by playing differs from frame 29 by seeking");
  CHECK(!p.ended() && !p.paused(), "still playing");
  // a clock that jumps ahead passes over the frames in between instead of showing them late
  p.tick(0.5, false);
  CHECK(reach(p, 41) && p.stats().dropped > 0, "after half a second's jump: frame %d, %llu passed over", p.frameIndex(), (unsigned long long)p.stats().dropped);
  p.tick(5, false);
  CHECK(until([&] { p.tick(0, false); return p.ended(); }) && p.paused() && std::fabs(p.currentTime() - 2.0) < 0.01 && p.frameIndex() == 47, "the end: ended, paused, at the duration, on frame %d", p.frameIndex());
  checkBars(p.frame(), 0xE0, 6, "the last frame");
  p.play(); CHECK(!p.ended() && p.currentTime() == 0 && settle(p) && p.frameIndex() == 0, "play() at the end starts over");
  checkBars(p.frame(), 0x20, 6, "the first frame again");

  // loop: past the end the clock starts over and the frames go on
  p.tick(1.9, true); reach(p, 45, true);
  p.tick(0.2, true);
  CHECK(!p.ended() && !p.paused() && std::fabs(p.currentTime() - 0.1) < 0.01 && reach(p, 2, true), "loop: at %.3f s on frame %d", p.currentTime(), p.frameIndex());
  checkBars(p.frame(), 0x20, 6, "around again");
  // loop switched off on the way: this time around is the last
  p.tick(1.0, false);
  p.tick(2.0, false);
  CHECK(until([&] { p.tick(0, false); return p.ended(); }) && p.frameIndex() == 47, "loop off: it ends, on frame %d", p.frameIndex());
  p.seek(NAN); CHECK(p.currentTime() == 0, "a NaN time is 0");
  p.seek(99); CHECK(std::fabs(p.currentTime() - 2.0) < 0.01 && settle(p) && p.frameIndex() == 47, "a time past the end is the end");
  p.close();
  CHECK(p.state() == VideoPlayer::State::Closed && !p.frame().rgba, "closed");

  // full range: the same picture from samples that span 0-255
  const std::vector<uint8_t> full = data("vp9-full.webm");
  VideoPlayer pf; err.clear();
  CHECK(openAndLoad(pf, full, false, &err), "open vp9-full.webm: %s", err.c_str());
  checkBars(pf.frame(), 0x20, 6, "vp9 full range");

  // VP8 (BT.601), with an audio track beside it
  const std::vector<uint8_t> vp8 = data("vp8-bars.webm");
  VideoPlayer p8; err.clear();
  CHECK(openAndLoad(p8, vp8, false, &err), "open vp8-bars.webm: %s", err.c_str());
  CHECK(p8.info().hasAudio && std::fabs(p8.info().durationSec - 1.0) < 0.01, "vp8 info: audio %d, %.3f s", p8.info().hasAudio, p8.info().durationSec);
  checkBars(p8.frame(), 0x20, 10, "vp8 first frame");
  p8.seek(0.7); settle(p8); checkBars(p8.frame(), 0x60, 10, "vp8 seek to 0.7 s");
  p8.seek(0.1); settle(p8); checkBars(p8.frame(), 0x20, 10, "vp8 seek back to 0.1 s");

  // not a video: refused at once with a reason; a file cut inside its first frame: refused by the decode
  VideoPlayer bad; err.clear();
  const std::vector<uint8_t> tone = data("vorbis-tone.webm");
  CHECK(!bad.open(tone.data(), tone.size(), false, [] {}, &err) && !err.empty() && bad.state() == VideoPlayer::State::Closed, "an audio-only file is refused: %s", err.c_str());
  err.clear(); std::vector<uint8_t> cutv(vp9.begin(), vp9.begin() + 300);
  CHECK(!openAndLoad(bad, cutv, false, &err) && !err.empty(), "a file cut before its first frame is refused: %s", err.c_str());
  // closed while it loads, and while it plays: close() does not wait, and the callback of a closed player is not called
  auto late = std::make_shared<std::atomic<int>>(0);
  const int others = liveDecodeThreads();  // the players above are still open
  for (int i = 0; i < 20; i++) {
    VideoPlayer q; std::string e;
    q.open(vp9.data(), vp9.size(), false, [late] { (*late)++; }, &e);
    if (i & 1) { until([&] { return q.state() == VideoPlayer::State::Ready; }); q.tick(0, true); q.play(); q.tick(0.3, true); }
  }
  const bool gone = until([&] { return liveDecodeThreads() == others; });
  const int said = late->load(); for (int i = 0; i < 20; i++) nap();
  CHECK(gone && late->load() == said && said <= 20, "the threads of closed players end (%d left of %d), and say nothing more (%d callbacks)", liveDecodeThreads(), others, late->load());
}

// A stand-in for a hardware decoder: libvpx behind it, but its pictures come out `lag` packets after they went in,
// as a real one's do, it is busy now and then, and it can fail: at open, or once it has put out `failAfter` pictures.
struct FakeHardware : VideoDecoder {
  static inline int opened = 0, failOpen = 0, failAfter = -1, lag = 3;
  std::unique_ptr<VideoDecoder> sw = createSoftwareDecoder();
  struct Held { int64_t pts; DecodedFrame f; bool has; };
  std::deque<Held> held; bool ended = false; int out = 0, calls = 0;
  const char* name() const override { return "fake hardware"; }
  bool hardware() const override { return true; }
  bool open(const VideoFormat& f, std::string* err) override { if (failOpen) { *err = "no such chip"; return false; } opened++; return sw->open(f, err); }
  Push push(const uint8_t* d, size_t n, int64_t pts, std::string* err) override {
    if (++calls % 3 == 0) return Push::Busy;
    if (sw->push(d, n, pts, err) != Push::Ok) return Push::Error;
    Held h{}; std::string e;
    if (sw->pull(&h.pts, [](int64_t) { return true; }, &h.f, &h.has, 0, &e) == Pull::Frame) held.push_back(std::move(h));
    return Push::Ok;
  }
  Push pushEnd(std::string*) override { ended = true; return Push::Ok; }
  Pull pull(int64_t* pts, const std::function<bool(int64_t)>& want, DecodedFrame* o, bool* has, int, std::string* err) override {
    *has = false;
    if (failAfter >= 0 && out >= failAfter) { *err = "the chip went away"; return Pull::Error; }
    if (held.empty()) return ended ? Pull::End : Pull::None;
    if (!ended && (int)held.size() <= lag) return Pull::None;
    Held h = std::move(held.front()); held.pop_front(); out++;
    *pts = h.pts;
    if (want(h.pts) && h.has) { *o = std::move(h.f); *has = true; }
    return Pull::Frame;
  }
  void flush() override { held.clear(); ended = false; sw->flush(); }
};

// 7. A hardware decoder: used when it opens, its late pictures in order to the end; passed over for libvpx when it
// does not open; replaced by libvpx where it stopped when it fails on the way.
static void testHardware() {
  const std::vector<uint8_t> vp9 = data("vp9-bars.webm");
  setHardwareDecoderFactory([] { return std::unique_ptr<VideoDecoder>(new FakeHardware()); });
  std::string err;
  {
    FakeHardware::opened = 0; FakeHardware::failOpen = 0; FakeHardware::failAfter = -1;
    VideoPlayer p;
    CHECK(openAndLoad(p, vp9, true, &err) && p.stats().hardware && p.stats().decoder == "fake hardware" && FakeHardware::opened == 1, "hardware: %s (%s)", err.c_str(), p.stats().decoder.c_str());
    checkBars(p.frame(), 0x20, 6, "hardware first frame");
    p.seek(1.2); CHECK(settle(p) && p.frameIndex() == 28, "hardware seek: frame %d", p.frameIndex());
    checkBars(p.frame(), 0xA0, 6, "hardware seek to 1.2 s");
    p.play(); p.tick(0.005, false); bool every = true;
    for (int i = 29; i <= 47; i++) { p.tick(1.0 / 24, false); every = every && reach(p, i); }
    p.tick(1, false);
    CHECK(every && until([&] { p.tick(0, false); return p.ended(); }) && p.frameIndex() == 47, "hardware plays to the end: frame %d", p.frameIndex());
    checkBars(p.frame(), 0xE0, 6, "hardware last frame");
    // around twice with loop
    p.play(); settle(p, true);
    p.tick(1.99, true); p.tick(0.1, true); CHECK(reach(p, 2, true) && !p.ended(), "hardware loop, once");
    p.tick(1.99, true); p.tick(0.1, true); CHECK(reach(p, 4, true) && !p.ended() && p.stats().hardware, "hardware loop, twice: frame %d", p.frameIndex());
    // not asked for: libvpx
    VideoPlayer q; err.clear();
    CHECK(openAndLoad(q, vp9, false, &err) && !q.stats().hardware && FakeHardware::opened == 1, "software when hardware is not asked for");
  }
  {
    FakeHardware::opened = 0; FakeHardware::failOpen = 1;
    VideoPlayer p; err.clear();
    CHECK(openAndLoad(p, vp9, true, &err) && !p.stats().hardware && p.stats().decoder == "libvpx VP9", "a hardware decoder that does not open: %s (%s)", err.c_str(), p.stats().decoder.c_str());
    checkBars(p.frame(), 0x20, 6, "fallback at open");
  }
  {
    // fails before its first picture: the load itself goes through on libvpx
    FakeHardware::failOpen = 0; FakeHardware::failAfter = 0;
    VideoPlayer p; err.clear();
    CHECK(openAndLoad(p, vp9, true, &err) && !p.stats().hardware, "a hardware decoder that fails on the first frame: %s", err.c_str());
    checkBars(p.frame(), 0x20, 6, "fallback on the first frame");
  }
  {
    // fails in the middle of playing: the frames go on, none missing, from libvpx
    FakeHardware::failAfter = 20;
    VideoPlayer p; err.clear();
    CHECK(openAndLoad(p, vp9, true, &err) && p.stats().hardware, "hardware at first: %s", err.c_str());
    p.play(); p.tick(0.005, false); bool every = true;
    for (int i = 1; i <= 47; i++) { p.tick(1.0 / 24, false); const bool ok = reach(p, i); if (!ok && every) fprintf(stderr, "  frame %d did not come (at %d, clock %.4f, %s)\n", i, p.frameIndex(), p.currentTime(), p.stats().decoder.c_str()); every = every && ok; }
    CHECK(every && !p.stats().hardware && p.stats().decoder == "libvpx VP9", "after the failure every frame still comes, from %s", p.stats().decoder.c_str());
    checkBars(p.frame(), 0xE0, 6, "fallback while playing");
    p.seek(0.6); CHECK(settle(p), "and it seeks"); checkBars(p.frame(), 0x60, 6, "fallback, then a seek");
  }
  FakeHardware::failAfter = -1;
  setHardwareDecoderFactory(nullptr);
}
#endif

int main() {
  testPixels();
  unsigned seed = 1;
  for (int w : {1, 2, 15, 16, 33}) for (int h : {1, 2, 9}) {
    testImage<uint8_t>(w, h, 1, 1, 8, seed++); testImage<uint8_t>(w, h, 1, 0, 8, seed++); testImage<uint8_t>(w, h, 0, 0, 8, seed++);
    testImage<uint16_t>(w, h, 1, 1, 10, seed++); testImage<uint16_t>(w, h, 0, 0, 12, seed++);
  }
  for (int w : {1, 2, 15, 16, 17, 31, 32, 33, 48, 130}) for (int h : {1, 2, 7}) for (int step : {1, 2}) { testImage8(w, h, step, 1, seed++); testImage8(w, h, step, 0, seed++); }
  testDemux();
  testTimecodeScale();
  testTruncated();
#ifdef HOST_HAS_VPX
  testPlayer();
  testHardware();
#else
  puts("(built without libvpx: the player's tests skipped)");
#endif
#ifdef HOST_HAS_VPX
  // a closed player's thread ends on its own, a moment later
  CHECK(until([] { return liveDecodeThreads() == 0; }), "%d decode thread(s) never ended", liveDecodeThreads());
#endif
  if (failures) { fprintf(stderr, "video_test: %d failure(s)\n", failures); return 1; }
  puts("video_test ok"); return 0;
}
