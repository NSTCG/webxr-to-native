// Camera capture (host.json media.camera): the devices and their tracks, the frame store and the test pattern.
// See camera.h; the Android source is camera_ndk.cpp.
#include "camera/camera.h"
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <thread>
#include "core/log.h"
#include "core/loop.h"

namespace host {
namespace camera {

// --------------------------------------------------------------------------------------------- the frame store
uint8_t* FrameStore::begin(int w, int h) {
  const size_t n = (size_t)w * h * 4;
  if (back_.size() != n) back_.resize(n);
  bw_ = w; bh_ = h;
  return back_.data();
}
void FrameStore::publish(double timeMs) {
  std::lock_guard<std::mutex> g(mu_);
  front_.swap(back_); w_ = bw_; h_ = bh_; time_ = timeMs;
  uint32_t s = seq_.load(std::memory_order_relaxed) + 1; if (s == 0) s = 1;
  seq_.store(s, std::memory_order_release);
}
bool FrameStore::copy(uint8_t* dst, size_t cap, FrameInfo* info) {
  std::lock_guard<std::mutex> g(mu_);
  info->seq = seq_.load(std::memory_order_relaxed); info->width = w_; info->height = h_; info->timeMs = time_;
  const size_t n = (size_t)w_ * h_ * 4;
  if (!info->seq || !dst || cap < n) return false;
  memcpy(dst, front_.data(), n);
  return true;
}
void FrameStore::reset() {
  std::lock_guard<std::mutex> g(mu_);
  seq_.store(0, std::memory_order_release); w_ = h_ = 0;
}

Size nearestSize(const std::vector<Size>& sizes, int w, int h) {
  Size best; double bestD = -1;
  for (const Size& s : sizes) {
    if (s.w == w && s.h == h) return s;
    const double d = std::abs((double)s.w * s.h - (double)w * h) + std::abs(s.w - w) + std::abs(s.h - h);
    if (bestD < 0 || d < bestD) { bestD = d; best = s; }
  }
  return best;
}

// ------------------------------------------------------------------------------------------- the test pattern
void drawPattern(uint8_t* out, int w, int h, uint32_t n) {
  static const uint8_t bars[8][3] = {{255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0}, {255, 0, 255}, {255, 0, 0}, {0, 0, 255}, {0, 0, 0}};
  const int band = h / 8, sq = h / 8;
  // one row of each kind, then copies
  uint8_t* counter = out;
  for (int x = 0; x < w; x++) {
    const int bit = 15 - (x * 16 / w); const uint8_t v = (n >> bit) & 1 ? 255 : 0;
    uint8_t* p = counter + (size_t)x * 4; p[0] = p[1] = p[2] = v; p[3] = 255;
  }
  for (int y = 1; y < band; y++) memcpy(out + (size_t)y * w * 4, counter, (size_t)w * 4);
  uint8_t* bar = out + (size_t)band * w * 4;
  if (band < h) {
    for (int x = 0; x < w; x++) {
      const uint8_t* c = bars[x * 8 / w]; uint8_t* p = bar + (size_t)x * 4;
      p[0] = c[0]; p[1] = c[1]; p[2] = c[2]; p[3] = 255;
    }
    for (int y = band + 1; y < h; y++) memcpy(out + (size_t)y * w * 4, bar, (size_t)w * 4);
  }
  if (sq > 0 && w > sq) {
    const int x0 = (int)((n * 4u) % (uint32_t)(w - sq)), y0 = h / 2 - sq / 2;
    for (int y = y0; y < y0 + sq && y < h; y++) {
      uint8_t* p = out + ((size_t)y * w + x0) * 4;
      for (int x = 0; x < sq; x++, p += 4) { p[0] = p[1] = p[2] = 128; p[3] = 255; }
    }
  }
}

namespace {
const std::vector<Size> kPatternSizes = {{320, 240}, {640, 480}, {1280, 720}, {1280, 960}, {1280, 1280}};
DeviceInfo patternDevice() { DeviceInfo d; d.id = "pattern"; d.label = "Test pattern, facing back"; d.facing = "environment"; d.sizes = kPatternSizes; d.maxFps = 60; return d; }

class PatternSource : public Source {
 public:
  ~PatternSource() override { close(); }
  bool open(const DeviceInfo& dev, const Format& want, Format* actual, std::string*) override {
    const Size s = nearestSize(dev.sizes, want.width > 0 ? want.width : 640, want.height > 0 ? want.height : 480);
    fmt_.width = s.w; fmt_.height = s.h; fmt_.fps = want.fps > 0 ? (want.fps > dev.maxFps ? dev.maxFps : want.fps) : 30;
    *actual = fmt_;
    run_.store(true); failed.store(false);
    th_ = std::thread([this] {
      using clock = std::chrono::steady_clock;
      const auto step = std::chrono::nanoseconds(1000000000ll / fmt_.fps);
      auto next = clock::now(); uint32_t n = 0;
      while (run_.load()) {
        drawPattern(frames.begin(fmt_.width, fmt_.height), fmt_.width, fmt_.height, n++);
        frames.publish(loop ? loop->now() : 0);
        if (onFrame) onFrame();
        next += step;
        const auto now = clock::now();
        if (next < now) next = now;  // fell behind (the process was stopped): no burst to catch up
        std::this_thread::sleep_until(next);
      }
    });
    return true;
  }
  void close() override {
    run_.store(false);
    if (th_.joinable()) th_.join();
  }
 private:
  std::thread th_; std::atomic<bool> run_{false}; Format fmt_;
};
}  // namespace

#ifndef __ANDROID__
const char* platformName() { return "none"; }
std::vector<DeviceInfo> platformDevices() { return {}; }
std::unique_ptr<Source> platformSource() { return nullptr; }
void platformHeadset(bool) {}
#endif

// ------------------------------------------------------------------------------------- devices and their tracks
// ------------------------------------------------------------------------------------ closing off the host thread
namespace {
// The closes under way, by device: a count each, so that an open of the same device can wait for them. Shared with
// the closing threads, which may outlive everything else here.
struct Closing { std::mutex mu; std::condition_variable cv; std::map<std::string, int> busy; };
std::shared_ptr<Closing> closing() { static std::shared_ptr<Closing> c = std::make_shared<Closing>(); return c; }
void closeLater(std::unique_ptr<Source> src, const std::string& id) {
  if (!src) return;
  std::shared_ptr<Closing> c = closing();
  { std::lock_guard<std::mutex> g(c->mu); c->busy[id]++; }
  std::thread([c, id, s = std::move(src)]() mutable {
    s->close(); s.reset();
    { std::lock_guard<std::mutex> g(c->mu); if (--c->busy[id] <= 0) c->busy.erase(id); }
    c->cv.notify_all();
  }).detach();
}
void waitClosed(const std::string& id) {
  std::shared_ptr<Closing> c = closing();
  std::unique_lock<std::mutex> l(c->mu);
  c->cv.wait(l, [&] { return c->busy.find(id) == c->busy.end(); });
}
}  // namespace

void Camera::drain() {
  std::shared_ptr<Closing> c = closing();
  std::unique_lock<std::mutex> l(c->mu);
  c->cv.wait(l, [&] { return c->busy.empty(); });
}

Camera& Camera::get() { static Camera c; return c; }

std::vector<DeviceInfo> Camera::devices() {
  if (pattern_) return {patternDevice()};
  return platformDevices();
}
std::unique_ptr<Source> Camera::makeSource() {
  std::unique_ptr<Source> s = sourceFactory ? sourceFactory() : pattern_ ? std::unique_ptr<Source>(new PatternSource()) : platformSource();
  if (s) s->loop = loop_;
  return s;
}

bool Camera::start(Dev& d, std::string* err) {
  if (!d.src) d.src = makeSource();
  if (!d.src) { *err = "NotFoundError: this host has no camera"; return false; }
  const std::string key = d.info.id; const std::shared_ptr<Dev::Notify> n = d.notify;
  // The frame numbers carry on over a reopen: the page tells a new frame by its number.
  d.src->onFrame = [this, n, key] {
    if (n->gone.load(std::memory_order_relaxed) || !watch_.load(std::memory_order_relaxed) || n->pending.exchange(true)) return;
    loop_->post([this, n, key] {
      n->pending.store(false);
      if (n->gone.load() || open_.find(key) == open_.end()) return;
      fire(key, "frame");
    });
  };
  Format actual;
  if (!d.src->open(d.info, d.want, &actual, err)) return false;
  d.format = actual; d.up = true; opens_++;
  HOST_LOGI("camera: %s open, %dx%d at %d fps", d.info.label.c_str(), actual.width, actual.height, actual.fps);
  return true;
}

uint32_t Camera::open(const std::string& deviceId, const Format& want, TrackInfo* out, std::string* err) {
  const std::vector<DeviceInfo> all = devices();
  const DeviceInfo* info = nullptr;
  for (const DeviceInfo& d : all) if (d.id == deviceId) info = &d;
  if (!info && (deviceId.empty() || deviceId == "default") && !all.empty()) info = &all[0];
  if (!info) { *err = "NotFoundError: Requested device not found"; return 0; }
  auto it = open_.find(info->id);
  if (it == open_.end()) {
    waitClosed(info->id);  // stopped a moment ago and still closing: the system has it until that is done
    // Listed before it starts: a first frame's event looks the device up, and may come before start() returns.
    it = open_.emplace(info->id, std::unique_ptr<Dev>(new Dev())).first;
    Dev& n = *it->second; n.info = *info; n.want = want;
    if (paused_) {
      // Not in the foreground (a permission dialog still closing, say), where Android opens no camera: the track
      // starts muted at the size and rate it will have, and the camera opens with the resume.
      const Size z = nearestSize(info->sizes, want.width > 0 ? want.width : 640, want.height > 0 ? want.height : 480);
      n.format.width = z.w; n.format.height = z.h; n.format.fps = want.fps > 0 ? (want.fps > info->maxFps ? info->maxFps : want.fps) : 30;
      n.muted = true;
      HOST_LOGI("camera: %s asked for while the app is paused; it opens on resume", info->label.c_str());
    } else if (!start(n, err)) { HOST_LOGW("camera: %s", err->c_str()); n.notify->gone.store(true); open_.erase(it); return 0; }
    timer(true);
  }
  Dev& d = *it->second;
  const uint32_t id = nextId_++;
  tracks_[id] = Track{d.info.id, false};
  d.live++; live_++;
  out->id = id; out->deviceId = d.info.id; out->label = d.info.label; out->facing = d.info.facing; out->format = d.format; out->muted = d.muted;
  return id;
}

void Camera::stop(uint32_t id) {
  auto t = tracks_.find(id); if (t == tracks_.end() || t->second.ended) return;
  t->second.ended = true; live_--;
  auto it = open_.find(t->second.dev); if (it == open_.end()) return;
  Dev& d = *it->second;
  if (--d.live > 0) return;
  // Closed on a thread of its own (camera.h): the device is gone from here at once, its frames with it.
  d.notify->gone.store(true);
  closeLater(std::move(d.src), d.info.id);
  HOST_LOGI("camera: %s closed (its last track stopped)", d.info.label.c_str());
  open_.erase(it);
  if (open_.empty()) timer(false);
}
void Camera::release(uint32_t id) { stop(id); tracks_.erase(id); }

uint32_t Camera::seq(uint32_t id) {
  auto t = tracks_.find(id); if (t == tracks_.end() || t->second.ended) return 0;
  auto it = open_.find(t->second.dev);
  return it == open_.end() || !it->second->src ? 0 : it->second->src->frames.seq();
}
bool Camera::frame(uint32_t id, uint8_t* dst, size_t cap, FrameInfo* info) {
  *info = FrameInfo{};
  auto t = tracks_.find(id); if (t == tracks_.end() || t->second.ended) return false;
  auto it = open_.find(t->second.dev);
  if (it == open_.end() || !it->second->src) return false;
  return it->second->src->frames.copy(dst, cap, info);
}
uint32_t Camera::dropped() const {
  uint32_t n = 0;
  for (auto& kv : open_) if (kv.second->src) n += kv.second->src->dropped.load();
  return n;
}

void Camera::fire(const std::string& key, const char* kind) {
  if (!onEvent) return;
  std::vector<uint32_t> ids;  // a handler may stop a track: no iterating tracks_ while it runs
  for (auto& kv : tracks_) if (!kv.second.ended && kv.second.dev == key) ids.push_back(kv.first);
  for (uint32_t id : ids) onEvent(kind, id);
}

// The device stopped delivering: its tracks mute until it is open again. True: they were not muted yet (the
// caller fires "mute" once it is done walking open_: a handler may stop a track and so close a device).
bool Camera::lost(Dev& d, const char* why) {
  if (d.src) d.src->close();
  d.up = false; d.reopening = false;
  HOST_LOGW("camera: %s lost (%s)", d.info.label.c_str(), why);
  if (d.muted) return false;
  d.muted = true; return true;
}
void Camera::endDevice(const std::string& key, const char* why) {
  auto it = open_.find(key); if (it == open_.end()) return;
  HOST_LOGW("camera: %s ended (%s)", it->second->info.label.c_str(), why);
  it->second->notify->gone.store(true);
  closeLater(std::move(it->second->src), key);
  std::vector<uint32_t> ids;
  for (auto& kv : tracks_) if (!kv.second.ended && kv.second.dev == key) { kv.second.ended = true; live_--; ids.push_back(kv.first); }
  open_.erase(it);
  if (open_.empty()) timer(false);
  if (onEvent) for (uint32_t id : ids) onEvent("ended", id);
}

void Camera::tick() {
  const double now = loop_->now();
  std::vector<std::string> muted, unmuted, ended;
  for (auto& kv : open_) {
    Dev& d = *kv.second;
    if (d.up && d.src) {
      const bool failed = d.src->failed.load();
      if (d.reopening && !failed && d.src->frames.seq() != d.seq0) {
        // Back: it delivers again.
        d.reopening = false; d.retries = 0;
        if (d.muted) { d.muted = false; unmuted.push_back(kv.first); }
      } else if (failed || (d.reopening && now - d.openedAt > tuning.firstFrameMs)) {
        const bool attempt = d.reopening;  // lost before its first frame: the attempt failed
        if (lost(d, failed ? "the system closed it" : "it delivered no frame")) muted.push_back(kv.first);
        if (now - d.lossWindowStart > tuning.lossWindowMs) { d.lossWindowStart = now; d.losses = 0; }
        if ((attempt && ++d.retries >= tuning.retries) || ++d.losses > tuning.lossesPerWindow) { ended.push_back(kv.first); continue; }
        d.retryAt = now + tuning.retryMs;
      }
    }
    if (d.up || paused_ || now < d.retryAt) continue;
    std::string err;
    if (start(d, &err)) { d.reopening = true; d.seq0 = d.src->frames.seq(); d.openedAt = now; continue; }
    HOST_LOGW("camera: %s did not reopen (%s), attempt %d of %d", d.info.label.c_str(), err.c_str(), d.retries + 1, tuning.retries);
    if (++d.retries >= tuning.retries) ended.push_back(kv.first); else d.retryAt = now + tuning.retryMs;
  }
  for (const std::string& key : muted) fire(key, "mute");
  for (const std::string& key : unmuted) fire(key, "unmute");
  for (const std::string& key : ended) endDevice(key, "it could not be brought back");
}
void Camera::timer(bool on) {
  if (on && !timer_) timer_ = loop_->setTimer(tuning.tickMs, true, [this] { tick(); });
  else if (!on && timer_) { loop_->clearTimer(timer_); timer_ = 0; }
}

void Camera::pause() {
  if (paused_) return;
  paused_ = true;
  std::vector<std::string> muted;
  for (auto& kv : open_) if (kv.second->up && lost(*kv.second, "the app was paused")) muted.push_back(kv.first);
  for (const std::string& key : muted) fire(key, "mute");
}
void Camera::resume() {
  if (!paused_) return;
  paused_ = false;
  for (auto& kv : open_) { kv.second->retries = 0; kv.second->retryAt = 0; }  // the next tick opens them again
}

}  // namespace camera
}  // namespace host
