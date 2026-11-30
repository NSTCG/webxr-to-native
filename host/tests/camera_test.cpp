// media.camera: the YUV conversion (NEON against the scalar arithmetic it must equal), the frame store, the test
// pattern and the device/track bookkeeping over the pattern source. No camera, no V8.
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include "camera/camera.h"
#include "camera/yuv.h"
#include "core/loop.h"

using namespace host;
using namespace host::camera;

static void near(const uint8_t* p, int r, int g, int b, int tol, const char* what) {
  if (std::abs(p[0] - r) > tol || std::abs(p[1] - g) > tol || std::abs(p[2] - b) > tol || p[3] != 255) {
    fprintf(stderr, "%s: got %d %d %d %d, want %d %d %d 255\n", what, p[0], p[1], p[2], p[3], r, g, b); abort();
  }
}

static void testPixels() {
  uint8_t o[4];
  yuvPixel(128, 128, 128, o); near(o, 128, 128, 128, 0, "grey");
  yuvPixel(255, 128, 128, o); near(o, 255, 255, 255, 0, "white");
  yuvPixel(0, 128, 128, o); near(o, 0, 0, 0, 0, "black");
  // JFIF primaries: red is Y 76 U 85 V 255, green Y 150 U 44 V 21, blue Y 29 U 255 V 107
  yuvPixel(76, 85, 255, o); near(o, 255, 0, 0, 2, "red");
  yuvPixel(150, 44, 21, o); near(o, 0, 255, 0, 2, "green");
  yuvPixel(29, 255, 107, o); near(o, 0, 0, 255, 2, "blue");
  // out of gamut clamps, it does not wrap
  yuvPixel(255, 255, 255, o); assert(o[0] == 255 && o[2] == 255);
  yuvPixel(0, 0, 0, o); assert(o[0] == 0 && o[2] == 0);
}

// The whole-image conversion against the per-pixel arithmetic, for planar (step 1) and semi-planar (step 2)
// chroma, with row strides wider than the image and sizes around the 16-pixel block.
static void testImage(int w, int h, int uvStep, unsigned seed) {
  const int cw = (w + 1) / 2, ch = (h + 1) / 2;
  const int yStride = w + 7, uvStride = cw * uvStep + 5;
  std::vector<uint8_t> y((size_t)yStride * h), u((size_t)uvStride * ch), v((size_t)uvStride * ch), out((size_t)w * h * 4 + 16, 0xAB), ref((size_t)w * h * 4);
  srand(seed);
  for (auto& b : y) b = (uint8_t)rand();
  for (auto& b : u) b = (uint8_t)rand();
  for (auto& b : v) b = (uint8_t)rand();
  // the exact planes a camera hands over: the last row ends at its last sample
  const size_t uvLen = (size_t)uvStride * (ch - 1) + (size_t)(cw - 1) * uvStep + 1;
  std::vector<uint8_t> ue(u.begin(), u.begin() + uvLen), ve(v.begin(), v.begin() + uvLen);
  yuv420ToRgba(y.data(), yStride, ue.data(), ve.data(), uvStride, uvStep, w, h, out.data());
  for (int r = 0; r < h; r++)
    for (int x = 0; x < w; x++)
      yuvPixel(y[(size_t)r * yStride + x], u[(size_t)(r / 2) * uvStride + (x / 2) * uvStep], v[(size_t)(r / 2) * uvStride + (x / 2) * uvStep], &ref[((size_t)r * w + x) * 4]);
  if (memcmp(out.data(), ref.data(), ref.size()) != 0) {
    for (size_t i = 0; i < ref.size(); i++) if (out[i] != ref[i]) { fprintf(stderr, "%dx%d step %d: byte %zu (pixel %zu, row %zu) is %d, want %d\n", w, h, uvStep, i, (i / 4) % w, (i / 4) / w, out[i], ref[i]); break; }
    abort();
  }
  for (size_t i = ref.size(); i < out.size(); i++) assert(out[i] == 0xAB);  // nothing written past the image
}

static void testStore() {
  FrameStore s; FrameInfo info; uint8_t buf[2 * 2 * 4] = {0};
  assert(s.seq() == 0 && !s.copy(buf, sizeof buf, &info) && info.seq == 0);
  uint8_t* b = s.begin(2, 2); memset(b, 7, 16); s.publish(12.5);
  assert(s.seq() == 1);
  assert(!s.copy(buf, 8, &info) && info.seq == 1 && info.width == 2 && info.height == 2);  // too small: the size comes back
  assert(s.copy(buf, sizeof buf, &info) && buf[0] == 7 && buf[15] == 7 && info.timeMs == 12.5);
  b = s.begin(1, 1); memset(b, 9, 4); s.publish(20);
  assert(s.seq() == 2 && s.copy(buf, sizeof buf, &info) && info.width == 1 && buf[0] == 9 && buf[4] == 7);
  s.reset(); assert(s.seq() == 0 && !s.copy(buf, sizeof buf, &info));
}

static void testPattern() {
  const int w = 640, h = 480; std::vector<uint8_t> p((size_t)w * h * 4);
  drawPattern(p.data(), w, h, 0xA5C3);
  auto at = [&](int x, int y) { return &p[((size_t)y * w + x) * 4]; };
  for (int bit = 0; bit < 16; bit++) {  // the counter, highest bit leftmost
    const uint8_t* c = at((15 - bit) * (w / 16) + w / 32, h / 16);
    assert(c[0] == ((0xA5C3 >> bit) & 1 ? 255 : 0) && c[3] == 255);
  }
  static const int bars[8][3] = {{255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0}, {255, 0, 255}, {255, 0, 0}, {0, 0, 255}, {0, 0, 0}};
  for (int i = 0; i < 8; i++) near(at(i * (w / 8) + w / 16, h - 10), bars[i][0], bars[i][1], bars[i][2], 0, "bar");
  const int sq = h / 8, x0 = (int)((0xA5C3u * 4u) % (uint32_t)(w - sq));
  near(at(x0 + sq / 2, h / 2), 128, 128, 128, 0, "square");
  drawPattern(p.data(), w, h, 0xA5C4);
  near(at((int)((0xA5C4u * 4u) % (uint32_t)(w - sq)) + sq / 2, h / 2), 128, 128, 128, 0, "square moved");
  assert(nearestSize({{320, 240}, {640, 480}, {1280, 960}}, 640, 480).w == 640);
  assert(nearestSize({{320, 240}, {640, 480}, {1280, 960}}, 1280, 720).w == 1280);
  assert(nearestSize({{320, 240}, {640, 480}, {1280, 960}}, 100, 100).w == 320);
  assert(nearestSize({}, 640, 480).w == 0);
}

// Images at `source` a second for ten seconds, their timestamps wobbling by up to a millisecond: how many a second
// the limiter lets through for `want`.
static double limited(int source, int want) {
  RateLimit l; l.set(want); srand(7);
  int taken = 0; const int n = source * 10;
  for (int i = 0; i < n; i++) if (l.take((int64_t)i * 1000000000ll / source + (rand() % 2000000 - 1000000))) taken++;
  return taken / 10.0;
}
static void testRate() {
  RateLimit off; assert(off.take(0) && off.take(1) && off.take(2));  // not set: every image
  for (auto [source, want] : std::vector<std::pair<int, int>>{{30, 20}, {30, 24}, {30, 15}, {30, 10}, {30, 29}, {30, 1}, {60, 30}, {60, 50}, {60, 24}, {60, 59}}) {
    const double got = limited(source, want);
    if (std::abs(got - want) > 0.5) { fprintf(stderr, "rate: %d from %d came out at %.1f\n", want, source, got); abort(); }
  }
  // a stall is not made up for with a burst
  RateLimit l; l.set(10);
  assert(l.take(0) && !l.take(33000000) && l.take(5000000000ll) && !l.take(5033000000ll) && l.take(5100000000ll));
}

// Runs the loop until `done` or `ms` passed.
template <class F> static bool pump(Loop& loop, int ms, F done) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < end) {
    loop.runOnce();
    if (done()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return done();
}

static void testCamera() {
  Loop loop; Camera& cam = Camera::get();
  cam.init(&loop, true);
  std::vector<std::string> events;
  cam.onEvent = [&](const char* kind, uint32_t id) { events.push_back(std::string(kind) + ":" + std::to_string(id)); };
  auto count = [&](const std::string& e) { int n = 0; for (auto& x : events) if (x == e) n++; return n; };
  const auto devs = cam.devices();
  assert(devs.size() == 1 && devs[0].id == "pattern" && devs[0].facing == "environment" && !devs[0].sizes.empty());

  TrackInfo t; std::string err;
  assert(cam.open("nope", {}, &t, &err) == 0 && err.rfind("NotFoundError", 0) == 0);
  const uint32_t a = cam.open("", {1280, 960, 60}, &t, &err);
  assert(a && t.deviceId == "pattern" && t.format.width == 1280 && t.format.height == 960 && t.format.fps == 60 && !t.muted && cam.live() == 1 && cam.opens() == 1);
  assert(pump(loop, 2000, [&] { return cam.seq(a) >= 3; }));
  assert(count("frame:" + std::to_string(a)) == 0);  // not watched: no frame events
  std::vector<uint8_t> px((size_t)1280 * 960 * 4); FrameInfo info;
  assert(!cam.frame(a, px.data(), 16, &info) && info.width == 1280 && info.height == 960 && info.seq > 0);
  assert(cam.frame(a, px.data(), px.size(), &info) && px[3] == 255);
  near(&px[((size_t)900 * 1280 + 1200) * 4], 0, 0, 0, 0, "the last bar is black");
  near(&px[((size_t)900 * 1280 + 80) * 4], 255, 255, 255, 0, "the first bar is white");

  // a second track shares the open device, whatever it asked for
  const uint32_t b = cam.open("pattern", {320, 240, 15}, &t, &err);
  assert(b && b != a && t.format.width == 1280 && cam.opens() == 1 && cam.live() == 2);
  cam.watch(true);
  assert(pump(loop, 2000, [&] { return count("frame:" + std::to_string(a)) >= 2 && count("frame:" + std::to_string(b)) >= 2; }));
  cam.watch(false);

  // paused: the device closes and the tracks mute; resumed: it opens again and they unmute
  cam.pause();
  const uint32_t frozen = cam.seq(a);
  assert(count("mute:" + std::to_string(a)) == 1 && count("mute:" + std::to_string(b)) == 1 && frozen > 0);  // the last frame stays
  std::this_thread::sleep_for(std::chrono::milliseconds(60)); assert(cam.seq(a) == frozen);
  assert(cam.open("pattern", {}, &t, &err) != 0 && t.muted);  // a track made meanwhile starts muted
  const uint32_t c = t.id;
  cam.resume();
  assert(pump(loop, 3000, [&] { return count("unmute:" + std::to_string(a)) == 1; }));
  assert(count("unmute:" + std::to_string(c)) == 1 && cam.opens() == 2);
  assert(pump(loop, 2000, [&] { return cam.seq(a) > frozen; }));  // the numbers carry on

  cam.stop(a); cam.stop(a); assert(cam.live() == 2 && cam.seq(a) == 0 && cam.seq(b) > 0);
  cam.release(b); cam.stop(c);
  assert(cam.live() == 0 && cam.seq(b) == 0 && !cam.frame(c, px.data(), px.size(), &info));
  loop.runOnce(); assert(loop.timerCount() == 0);  // nothing left running with no device open (a cleared timer goes at the next turn)
  // asked for while paused: a muted track at the size it will have; the camera opens with the resume
  cam.pause(); events.clear();
  const uint32_t e = cam.open("pattern", {1280, 720, 30}, &t, &err);
  assert(e && t.muted && t.format.width == 1280 && t.format.height == 720 && t.format.fps == 30 && cam.opens() == 2 && cam.seq(e) == 0);
  cam.resume();
  assert(pump(loop, 3000, [&] { return count("unmute:" + std::to_string(e)) == 1; }));
  assert(cam.opens() == 3 && pump(loop, 2000, [&] { return cam.seq(e) >= 1; }));
  cam.release(e); loop.runOnce();
  // open and close again: a fresh device
  const uint32_t d = cam.open("default", {640, 480, 30}, &t, &err);
  assert(d && t.format.width == 640 && cam.opens() == 4);
  cam.release(d);
  cam.onEvent = nullptr;
}

// A source the test drives: it opens (or refuses to), and the test delivers its frames and fails it.
struct TestSource : Source {
  static TestSource* last; static int opens; static bool refuse, failOnOpen;
  static std::atomic<int> closeMs, closing, closed, openedWhileClosing;
  bool open(const DeviceInfo&, const Format&, Format* actual, std::string* err) override {
    opens++; last = this; failed.store(false);
    if (closing.load() > 0) openedWhileClosing++;
    if (refuse) { *err = "NotReadableError: refused"; return false; }
    actual->width = 2; actual->height = 2; actual->fps = 30;
    if (failOnOpen) failed.store(true);  // the system closes it again before it delivers anything
    return true;
  }
  void close() override {
    if (closeMs.load() <= 0) return;
    closing++; std::this_thread::sleep_for(std::chrono::milliseconds(closeMs.load())); closing--; closed++;
  }
  void deliver() { memset(frames.begin(2, 2), 9, 16); frames.publish(0); }
};
TestSource* TestSource::last = nullptr; int TestSource::opens = 0; bool TestSource::refuse = false, TestSource::failOnOpen = false;
std::atomic<int> TestSource::closeMs{0}, TestSource::closing{0}, TestSource::closed{0}, TestSource::openedWhileClosing{0};

// A lost camera is back with its first frame, not with its open; attempts that deliver nothing end the tracks, and
// so does a camera that keeps going away.
static void testReopen() {
  Loop loop; Camera& cam = Camera::get();
  cam.init(&loop, true);
  cam.sourceFactory = [] { return std::unique_ptr<Source>(new TestSource()); };
  const Camera::Tuning stock = cam.tuning;
  cam.tuning.retryMs = 20; cam.tuning.tickMs = 5; cam.tuning.firstFrameMs = 60;
  std::vector<std::string> events;
  cam.onEvent = [&](const char* kind, uint32_t) { events.push_back(kind); };
  auto count = [&](const char* e) { int n = 0; for (auto& x : events) if (x == e) n++; return n; };
  auto fresh = [&] { events.clear(); TestSource::opens = 0; TestSource::refuse = TestSource::failOnOpen = false; TrackInfo t; std::string err; const uint32_t id = cam.open("pattern", {}, &t, &err); assert(id); TestSource::last->deliver(); return id; };

  // 1. each reopen opens and is closed again before a frame: five attempts, then ended; never unmuted in between
  cam.tuning.retries = 5; cam.tuning.lossesPerWindow = 100;
  uint32_t id = fresh();
  TestSource::failOnOpen = true; TestSource::last->failed.store(true);
  assert(pump(loop, 3000, [&] { return count("ended") == 1; }));
  assert(count("mute") == 1 && count("unmute") == 0 && TestSource::opens == 1 + 5 && cam.live() == 0);
  cam.release(id); loop.runOnce();

  // 2. it opens and delivers nothing, without failing either: the same, after the wait for a first frame
  id = fresh();
  TestSource::last->failed.store(true);
  assert(pump(loop, 5000, [&] { return count("ended") == 1; }));
  assert(count("mute") == 1 && count("unmute") == 0 && TestSource::opens == 1 + 5);
  cam.release(id); loop.runOnce();

  // 3. it refuses to open: as before, five attempts
  id = fresh();
  TestSource::refuse = true; TestSource::last->failed.store(true);
  assert(pump(loop, 3000, [&] { return count("ended") == 1; }));
  assert(count("mute") == 1 && count("unmute") == 0 && TestSource::opens == 1 + 5);
  cam.release(id); loop.runOnce();

  // 4. one bad attempt, then a good one: unmuted with the frame, and the count starts over
  id = fresh();
  TestSource::failOnOpen = true; TestSource::last->failed.store(true);
  assert(pump(loop, 2000, [&] { return TestSource::opens >= 3; }));  // the loss, then two attempts closed at once
  TestSource::failOnOpen = false;
  assert(pump(loop, 2000, [&] { return !TestSource::last->failed.load(); }));  // an attempt that stays open
  loop.runOnce(); assert(count("unmute") == 0);                               // open, but nothing delivered yet
  TestSource::last->deliver();
  assert(pump(loop, 2000, [&] { return count("unmute") == 1; }) && count("mute") == 1 && count("ended") == 0);
  const int opened = TestSource::opens;
  TestSource::failOnOpen = true; TestSource::last->failed.store(true);       // lost again: five fresh attempts
  assert(pump(loop, 3000, [&] { return count("ended") == 1; }) && TestSource::opens == opened + 5 && count("mute") == 2);
  cam.release(id); loop.runOnce();

  // 5. a camera that comes back and goes away again and again: more than three losses in the window end it
  cam.tuning.lossesPerWindow = 3;
  id = fresh();
  for (int loss = 1; loss <= 4; loss++) {
    TestSource::last->failed.store(true);
    if (loss == 4) break;
    assert(pump(loop, 2000, [&] { return count("mute") == loss && TestSource::opens == 1 + loss && !TestSource::last->failed.load(); }));
    TestSource::last->deliver();
    assert(pump(loop, 2000, [&] { return count("unmute") == loss; }));
  }
  assert(pump(loop, 2000, [&] { return count("ended") == 1; }));
  assert(count("mute") == 4 && count("unmute") == 3 && cam.live() == 0);
  cam.release(id); loop.runOnce();

  // 6. paused and resumed: unmuted with the first frame after the resume, and a pause counts as no loss
  cam.tuning.lossesPerWindow = 1;
  id = fresh();
  for (int i = 1; i <= 3; i++) {
    cam.pause(); cam.resume();
    assert(pump(loop, 2000, [&] { return TestSource::opens == 1 + i; }));
    loop.runOnce(); assert(count("unmute") == i - 1);
    TestSource::last->deliver();
    assert(pump(loop, 2000, [&] { return count("unmute") == i; }));
  }
  assert(count("ended") == 0 && count("mute") == 3);
  cam.release(id); loop.runOnce(); assert(loop.timerCount() == 0);

  // 7. a camera that is slow to close: the last track's stop does not wait for it, an open of the same camera does
  using clock = std::chrono::steady_clock;
  auto ms = [](clock::time_point a) { return (int)std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - a).count(); };
  id = fresh(); TestSource::closeMs = 300;
  auto t0 = clock::now(); cam.stop(id);
  assert(ms(t0) < 100 && cam.live() == 0 && cam.seq(id) == 0 && TestSource::closed == 0);  // back at once, the camera gone from here
  TrackInfo t; std::string err;
  const uint32_t again = cam.open("pattern", {}, &t, &err);
  assert(again && TestSource::closed == 1 && TestSource::openedWhileClosing == 0 && ms(t0) >= 300);  // opened once the close was through
  // ended by the camera itself (it could not be brought back): closed off the thread too
  TestSource::last->deliver(); TestSource::refuse = true; TestSource::last->failed.store(true); events.clear();
  assert(pump(loop, 3000, [&] { return count("ended") == 1; }));
  cam.drain(); assert(TestSource::closed == 3 && TestSource::closing == 0);  // the loss's own close (it keeps the source), then the end's
  cam.release(id); cam.release(again); loop.runOnce();
  TestSource::closeMs = 0;
  cam.sourceFactory = nullptr; cam.tuning = stock; cam.onEvent = nullptr;
}

int main() {
  testPixels();
  for (int step = 1; step <= 2; step++)
    for (int w : {1, 2, 15, 16, 17, 31, 32, 33, 48, 250, 640})
      for (int h : {1, 2, 3, 8}) testImage(w, h, step, (unsigned)(w * 131 + h * 7 + step));
  testImage(1280, 960, 2, 1); testImage(1280, 960, 1, 2);
  printf("yuv: ok%s\n",
#ifdef HOST_YUV_NEON
         " (NEON)"
#else
         " (scalar only)"
#endif
  );
  testRate(); printf("rate limit: ok\n");
  testStore(); printf("frame store: ok\n");
  testPattern(); printf("pattern: ok\n");
  testCamera(); printf("camera: ok\n");
  testReopen(); printf("reopen and close: ok\n");
  Camera::get().drain();
  return 0;
}
