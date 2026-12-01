#include "video/player.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include "core/log.h"

namespace host {
namespace video {

namespace {

constexpr size_t kAhead = 4;      // decoded frames kept ahead of the clock
constexpr int64_t kInFlight = 8;  // packets a decoder may hold before their pictures are taken

// Is this packet a key frame? Read from the bitstream. VP8: the frame tag's lowest bit is 0. VP9: the uncompressed
// header, most significant bit first, is frame_marker (2 bits, 0b10), the profile's low then high bit, a reserved
// bit when the profile is 3, show_existing_frame, then frame_type (0 = key frame).
bool isKeyFrame(bool vp8, const uint8_t* d, size_t n) {
  if (!n) return false;
  if (vp8) return !(d[0] & 1);
  const uint8_t b = d[0];
  if ((b >> 6) != 2) return false;
  const int profile = ((b >> 5) & 1) | ((b >> 4) & 1) << 1;
  const int bit = profile == 3 ? 2 : 3;  // show_existing_frame's position
  if ((b >> bit) & 1) return false;
  return !((b >> (bit - 1)) & 1);
}

std::function<std::unique_ptr<VideoDecoder>()> g_hardwareFactory;
std::atomic<int> g_threads{0};

}  // namespace

void setHardwareDecoderFactory(std::function<std::unique_ptr<VideoDecoder>()> make) { g_hardwareFactory = std::move(make); }
int liveDecodeThreads() { return g_threads.load(); }

struct VideoPlayer::Core {
  struct Entry { uint32_t idx; uint32_t lap; uint64_t gen; DecodedFrame frame; };  // an empty frame: no picture came of it

  // ---- set by open(), then only read ----
  std::vector<uint8_t> bytes;        // the whole file, owned
  audio::WebmVideo video;
  audio::WebmAudio audio;
  bool hasAudio = false;
  std::vector<uint32_t> keys;        // the packets that are key frames, ascending
  std::vector<int64_t> ptsUs;        // a timestamp a packet for the decoder, strictly rising
  double durationSec = 0;
  std::function<void()> onLoaded;

  // ---- both threads, under m ----
  std::mutex m;
  std::condition_variable cv;
  std::deque<Entry> queue;           // decoded frames not yet due, in order
  std::vector<DecodedFrame> pool;    // buffers to decode into
  State state = State::Loading;
  std::string error;
  bool quit = false, loop = false, seekReq = false, workerEos = false;
  uint32_t seekIdx = 0;
  uint32_t workerLap = 0;            // the time around the thread is decoding
  uint64_t gen = 0;                  // counts seeks: a frame from before one is dropped
  Stats stats;
  // The clock as the decode thread sees it, to pass over frames that are late already.
  std::atomic<double> aClock{0}; std::atomic<uint32_t> aLap{0}; std::atomic<bool> aPlaying{false};

  std::unique_ptr<VideoDecoder> decoder;  // the decode thread's
  // A closed player leaves its share of the core here, with its last frame, for the thread to let go of: the
  // file, the frames and the decoder are then freed on that thread, not the page's (tens of megabytes: on a Quest
  // freeing them took the page's thread tens of milliseconds).
  std::shared_ptr<Core> self; DecodedFrame last; bool exited = false;

  double frameTimeSec(size_t idx) const {
    if (idx < video.timestampsNs.size()) return (double)video.timestampsNs[idx] / 1e9;
    double frameDur = video.defaultDurationNs > 0 ? video.defaultDurationNs / 1e9 : 1.0 / 25.0;
    return (double)idx * frameDur;
  }
  // The frame shown at a time: the last one whose timestamp is not after it.
  size_t frameAt(double timeSec) const {
    size_t target = 0;
    for (size_t i = 0, n = video.packets.size(); i < n; i++) {
      if (frameTimeSec(i) <= timeSec) target = i;
      else break;
    }
    return target;
  }
  // A frame needs every frame since the key frame before it: where a decode towards `idx` starts.
  size_t keyAtOrBefore(size_t idx) const {
    auto k = std::upper_bound(keys.begin(), keys.end(), (uint32_t)idx);
    return k == keys.begin() ? 0 : *(k - 1);
  }
  size_t indexOfPts(int64_t pts) const {
    auto it = std::lower_bound(ptsUs.begin(), ptsUs.end(), pts);
    return it == ptsUs.end() ? ptsUs.size() - 1 : (size_t)(it - ptsUs.begin());
  }
  bool openDecoder(bool hardware, std::string* err);
  bool fallBack(const std::string& why);
};

VideoPlayer::~VideoPlayer() { close(); }

bool VideoPlayer::open(const uint8_t* data, size_t len, bool hardware, std::function<void()> onLoaded, std::string* err) {
  close();
  auto c = std::make_shared<Core>();
  c->bytes.assign(data, data + len);
  if (!audio::demuxWebm(c->bytes.data(), c->bytes.size(), &c->audio, &c->video, err)) return false;
  if (c->video.codec != "V_VP9" && c->video.codec != "V_VP8") { *err = "unsupported video codec: " + c->video.codec; return false; }
  c->hasAudio = !c->audio.packets.empty();

  const bool vp8 = c->video.codec == "V_VP8";
  const size_t n = c->video.packets.size();
  for (size_t i = 0; i < n; i++)
    if (isKeyFrame(vp8, c->video.packets[i].data, c->video.packets[i].len)) c->keys.push_back((uint32_t)i);
  // A decoder is handed timestamps to tell its pictures apart by: the packets', made to rise strictly.
  c->ptsUs.resize(n);
  for (size_t i = 0; i < n; i++) {
    const int64_t t = i < c->video.timestampsNs.size() ? c->video.timestampsNs[i] / 1000 : (int64_t)i * 40000;
    c->ptsUs[i] = i && t <= c->ptsUs[i - 1] ? c->ptsUs[i - 1] + 1 : t;
  }

  // Compute duration from timestamps or default duration.
  const auto& ts = c->video.timestampsNs;
  if (!ts.empty()) {
    double lastTs = (double)ts.back() / 1e9;
    double frameDur = c->video.defaultDurationNs > 0
      ? c->video.defaultDurationNs / 1e9
      : (ts.size() > 1 ? (double)(ts.back() - ts.front()) / ((double)(ts.size() - 1) * 1e9) : 1.0 / 25.0);
    c->durationSec = lastTs + frameDur;
  } else {
    c->durationSec = (double)n / 25.0;
  }

  // The first frame is the answer to a seek to 0, which the thread finds waiting for it.
  c->onLoaded = std::move(onLoaded);
  c->state = State::Loading;
  c->seekReq = true; c->seekIdx = 0; c->gen = 1;
  core_ = c;
  seeking_ = true; paused_ = true; ended_ = false; clockSec_ = 0; lap_ = 0;
  publish();
  g_threads++;
  std::thread([c, hardware] { run(c, hardware); g_threads--; }).detach();
  return true;
}

// The thread is told to stop and left to: it ends once its frame is done and its decoder stopped, and the core
// goes with it.
void VideoPlayer::close() {
  if (core_) {
    {
      std::lock_guard<std::mutex> g(core_->m);
      core_->quit = true;
      if (!core_->exited) { core_->last = std::move(frameBuf_); core_->self = core_; }
    }
    core_->cv.notify_all();
    core_.reset();
  }
  frameBuf_ = {};
  frameIdx_ = -1;
  clockSec_ = 0; lap_ = 0;
  paused_ = true; ended_ = false; seeking_ = false; frameChanged_ = false;
}

VideoPlayer::State VideoPlayer::state() const { if (!core_) return State::Closed; std::lock_guard<std::mutex> g(core_->m); return core_->state; }
std::string VideoPlayer::error() const { if (!core_) return {}; std::lock_guard<std::mutex> g(core_->m); return core_->error; }
VideoPlayer::Stats VideoPlayer::stats() const { if (!core_) return {}; std::lock_guard<std::mutex> g(core_->m); return core_->stats; }
VideoPlayer::Info VideoPlayer::info() const { if (!core_) return {}; return { core_->video.width, core_->video.height, core_->durationSec, core_->hasAudio }; }

void VideoPlayer::publish() {
  if (!core_) return;
  core_->aClock.store(clockSec_, std::memory_order_relaxed); core_->aLap.store(lap_, std::memory_order_relaxed);
  core_->aPlaying.store(!paused_ && !seeking_, std::memory_order_relaxed);
}

void VideoPlayer::play() {
  if (state() != State::Ready) return;
  if (ended_) seek(0);
  paused_ = false;
  publish();
}

void VideoPlayer::pause() { paused_ = true; publish(); }

void VideoPlayer::seek(double timeSec) {
  if (!core_ || core_->video.packets.empty()) return;
  if (!(timeSec >= 0)) timeSec = 0;  // NaN too
  clockSec_ = std::min(timeSec, core_->durationSec);
  ended_ = false; lap_ = 0; seeking_ = true;
  {
    std::lock_guard<std::mutex> g(core_->m);
    core_->gen++; core_->seekReq = true; core_->seekIdx = (uint32_t)core_->frameAt(clockSec_); core_->workerEos = false;
  }
  publish();
  core_->cv.notify_all();
}

VideoPlayer::Frame VideoPlayer::frame() {
  if (frameBuf_.rgba.empty()) return {};
  bool changed = frameChanged_;
  frameChanged_ = false;
  return { frameBuf_.rgba.data(), frameBuf_.width, frameBuf_.height, changed };
}

void VideoPlayer::tick(double dtSec, bool loop) {
  if (!core_) return;
  Core& c = *core_;
  {
    std::lock_guard<std::mutex> g(c.m);
    if (c.state != State::Ready) return;
    c.loop = loop;
    // A queued frame becomes the current one; its buffer and the old one change places.
    const auto take = [&](Core::Entry& e) {
      if (!e.frame.rgba.empty()) { std::swap(frameBuf_, e.frame); frameChanged_ = true; c.stats.shown++; }
      frameIdx_ = (int32_t)e.idx;
      if (!e.frame.rgba.empty() && c.pool.size() < kAhead + 2) c.pool.push_back(std::move(e.frame));
    };
    while (!c.queue.empty() && c.queue.front().gen != c.gen) c.queue.pop_front();  // decoded before the last seek
    if (seeking_) {
      // the first frame since the seek is its answer; the clock stands where the seek put it until then
      if (c.queue.empty()) { c.cv.notify_all(); return; }
      take(c.queue.front()); c.queue.pop_front();
      seeking_ = false;
    }
    if (!paused_ && !ended_) {
      if (dtSec > 0) clockSec_ += dtSec;
      if (clockSec_ >= c.durationSec) {
        if (loop && c.durationSec > 0) { clockSec_ = std::fmod(clockSec_, c.durationSec); lap_++; }
        else clockSec_ = c.durationSec;
      }
      // every frame that is due, the last of them to stay
      while (!c.queue.empty()) {
        Core::Entry& e = c.queue.front();
        if (e.lap > lap_ || (e.lap == lap_ && c.frameTimeSec(e.idx) > clockSec_)) break;
        take(e); c.queue.pop_front();
      }
      // The end: the clock is there, and nothing more of this time around is to come (the thread has put the
      // stream out, or is on the next lap of a loop that was since switched off).
      if (!loop && clockSec_ >= c.durationSec && (c.queue.empty() ? c.workerEos || c.workerLap > lap_ : c.queue.front().lap > lap_)) { ended_ = true; paused_ = true; }
    }
  }
  publish();
  c.cv.notify_all();  // room in the queue, or a lap to start
}

// ---- the decode thread ---------------------------------------------------------------------------------------------

bool VideoPlayer::Core::openDecoder(bool hardware, std::string* err) {
  VideoFormat f; f.codec = video.codec; f.width = video.width; f.height = video.height;
  for (const auto& p : video.packets) f.maxPacket = std::max<size_t>(f.maxPacket, p.len);
  std::unique_ptr<VideoDecoder> d;
  if (hardware && (d = g_hardwareFactory ? g_hardwareFactory() : createHardwareDecoder())) {
    std::string e;
    if (d->open(f, &e)) HOST_LOGI("video: %s for %s %ux%u", d->name(), f.codec.c_str(), f.width, f.height);
    else { HOST_LOGI("video: no hardware decoder for %s %ux%u (%s): libvpx", f.codec.c_str(), f.width, f.height, e.c_str()); d.reset(); }
  }
  if (!d) {
    d = createSoftwareDecoder();
    if (!d) { *err = "no video decoder in this build"; return false; }
    if (!d->open(f, err)) return false;
  }
  decoder = std::move(d);
  std::lock_guard<std::mutex> g(m);
  stats.decoder = decoder->name(); stats.hardware = decoder->hardware();
  return true;
}

// The hardware decoder failed: libvpx takes over. False when there is none to take over, or this already is it.
bool VideoPlayer::Core::fallBack(const std::string& why) {
  if (!decoder || !decoder->hardware()) return false;
  HOST_LOGW("video: %s failed (%s): going on with libvpx", decoder->name(), why.c_str());
  decoder.reset();
  std::string e;
  return openDecoder(false, &e);
}

void VideoPlayer::run(std::shared_ptr<Core> core, bool hardware) {
  Core& c = *core;
  const size_t n = c.video.packets.size();
  // The player hears of its start once, unless it was closed meanwhile.
  const auto loaded = [&] {
    { std::lock_guard<std::mutex> g(c.m); if (c.quit) return; }
    if (c.onLoaded) c.onLoaded();
  };
  const auto fail = [&](const std::string& e) {
    { std::lock_guard<std::mutex> g(c.m); if (c.state == State::Loading) { c.state = State::Failed; c.error = e; } }
    HOST_LOGW("video: %s", e.c_str());
    loaded();
  };
  std::string err;
  if (!c.openDecoder(hardware, &err)) { fail(err); std::shared_ptr<Core> self; std::lock_guard<std::mutex> g(c.m); c.exited = true; self = std::move(c.self); return; }

  // A run of decoding starts at a key frame (`feed`) and wants pictures from `wantFrom` on: the seek's target, or
  // the first frame of a lap.
  size_t feed = 0, wantFrom = 0; int64_t lastOut = -1; uint32_t lap = 0; uint64_t gen = 0;
  bool active = false, eosSent = false, done = false, answered = false, loggedError = false;
  DecodedFrame spare;
  const auto start = [&](size_t target, uint32_t atLap) {
    feed = c.keyAtOrBefore(target); wantFrom = target; lastOut = (int64_t)feed - 1; lap = atLap; c.workerLap = atLap;  // under m
    eosSent = false; done = false; answered = false; active = true;
  };
  // Is this picture wanted as RGBA? Not on the way to the target; not when the frame after it is due already.
  const auto want = [&](int64_t pts) {
    const size_t idx = c.indexOfPts(pts);
    if (idx < wantFrom) return false;
    if (idx == wantFrom || !c.aPlaying.load(std::memory_order_relaxed) || idx + 1 >= n) return true;
    const uint32_t cl = c.aLap.load(std::memory_order_relaxed);
    return !(lap < cl || (lap == cl && c.frameTimeSec(idx + 1) <= c.aClock.load(std::memory_order_relaxed)));
  };

  std::unique_lock<std::mutex> lk(c.m);
  for (;;) {
    if (c.quit) break;
    if (c.seekReq) {
      c.seekReq = false; gen = c.gen; const size_t target = std::min<size_t>(c.seekIdx, n - 1);
      c.queue.clear(); c.workerEos = false;
      lk.unlock(); c.decoder->flush(); lk.lock();
      start(target, 0);
      continue;
    }
    if (!active) { c.cv.wait(lk); continue; }
    if (done) {
      // the stream is out: around again with loop, else until a seek
      if (!c.loop) { c.cv.wait(lk); continue; }
      const uint32_t next = lap + 1;
      c.workerEos = false;
      lk.unlock(); c.decoder->flush(); lk.lock();
      start(0, next);
      continue;
    }
    if (c.queue.size() >= kAhead) { c.cv.wait(lk); continue; }
    if (spare.rgba.empty() && !c.pool.empty()) { spare = std::move(c.pool.back()); c.pool.pop_back(); }
    lk.unlock();

    std::string e; bool progressed = false, broken = false;
    if (!eosSent) {
      VideoDecoder::Push r = VideoDecoder::Push::Busy;
      if (feed >= n) { r = c.decoder->pushEnd(&e); if (r == VideoDecoder::Push::Ok) { eosSent = true; progressed = true; } }
      else if ((int64_t)feed - lastOut <= kInFlight) {
        r = c.decoder->push(c.video.packets[feed].data, c.video.packets[feed].len, c.ptsUs[feed], &e);
        if (r == VideoDecoder::Push::Ok) { feed++; progressed = true; }
      }
      if (r == VideoDecoder::Push::Error) {
        if (c.decoder->hardware()) broken = true;
        else {
          // a packet libvpx will not decode: the stream goes on with the next
          if (!loggedError) { loggedError = true; HOST_LOGW("video: frame %zu: %s", feed, e.c_str()); }
          if (feed < n) feed++; else eosSent = true;
          progressed = true;
        }
      }
    }
    int64_t pts = 0; bool has = false; VideoDecoder::Pull r = VideoDecoder::Pull::None;
    if (!broken) {
      std::string pe;
      r = c.decoder->pull(&pts, want, &spare, &has, progressed ? 0 : 4, &pe);
      if (r == VideoDecoder::Pull::Error) { broken = true; e = pe; }
      else if (r == VideoDecoder::Pull::Frame && !has && !pe.empty() && !loggedError) { loggedError = true; HOST_LOGW("video: %s", pe.c_str()); }
      if (r == VideoDecoder::Pull::Frame && !has && !pe.empty()) e = pe;
    }
    if (broken) {
      // the hardware decoder is gone: libvpx from the frame after the last one that came out
      const size_t resume = std::max<size_t>(wantFrom, (size_t)(lastOut + 1));
      const bool ok = c.fallBack(e);
      lk.lock();
      if (!ok) {
        // no decoder left: the player stops where it is
        const bool loading = c.state == State::Loading;
        c.state = State::Failed; c.error = e; c.workerEos = true;
        lk.unlock();
        HOST_LOGW("video: %s", e.c_str());
        if (loading) loaded();
        lk.lock();
        break;
      }
      start(std::min(resume, n - 1), lap);
      continue;
    }

    lk.lock();
    bool ready = false; std::string failure;
    if (r == VideoDecoder::Pull::Frame) {
      const size_t idx = c.indexOfPts(pts);
      lastOut = (int64_t)idx; c.stats.decoded++;
      if (idx >= wantFrom && gen == c.gen && !c.seekReq) {
        if (has || !answered) {
          // The run's first picture is its answer (a seek waits for it), with a picture or without.
          if (c.state == State::Loading) { if (has) { c.state = State::Ready; ready = true; } else failure = e.empty() ? "the first video frame did not decode" : e; }
          if (failure.empty()) { c.queue.push_back(Core::Entry{(uint32_t)idx, lap, gen, has ? std::move(spare) : DecodedFrame{}}); if (has) spare = {}; }
          answered = true;
        } else c.stats.dropped++;
      }
    } else if (r == VideoDecoder::Pull::End) {
      if (c.state == State::Loading) failure = e.empty() ? "the video has no frame that decodes" : e;
      else {
        // A run that put nothing out (its target was past the last picture) still answers its seek.
        if (!answered && gen == c.gen && !c.seekReq) { c.queue.push_back(Core::Entry{(uint32_t)wantFrom, lap, gen, DecodedFrame{}}); answered = true; }
        done = true; c.workerEos = !c.loop;
      }
    }
    if (ready || !failure.empty()) {
      lk.unlock();
      if (!failure.empty()) fail(failure); else loaded();
      lk.lock();
      if (!failure.empty()) break;
    }
  }
  lk.unlock();
  // The decoder is stopped here, on this thread: a player's close() has returned long since.
  const auto t0 = std::chrono::steady_clock::now();
  const std::string name = c.decoder ? c.decoder->name() : "";
  c.decoder.reset();
  const long ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  if (ms >= 50) HOST_LOGI("video: %s took %ld ms to stop", name.c_str(), ms);
  // The closed player's share of the core: let go of here, so that this thread frees it all.
  std::shared_ptr<Core> self;
  { std::lock_guard<std::mutex> g(c.m); c.exited = true; self = std::move(c.self); }
}

}  // namespace video
}  // namespace host
