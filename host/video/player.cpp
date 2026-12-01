#include "video/player.h"
#include <algorithm>
#include <cmath>
#include <cstring>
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

}  // namespace

void setHardwareDecoderFactory(std::function<std::unique_ptr<VideoDecoder>()> make) { g_hardwareFactory = std::move(make); }

VideoPlayer::~VideoPlayer() { close(); }

bool VideoPlayer::open(const uint8_t* data, size_t len, bool hardware, std::function<void()> onLoaded, std::string* err) {
  close();
  bytes_.assign(data, data + len);

  audio::WebmAudio audioTmp;
  audio::WebmVideo videoTmp;
  if (!audio::demuxWebm(bytes_.data(), bytes_.size(), &audioTmp, &videoTmp, err)) { close(); return false; }
  if (videoTmp.codec != "V_VP9" && videoTmp.codec != "V_VP8") { *err = "unsupported video codec: " + videoTmp.codec; close(); return false; }

  video_ = std::move(videoTmp);
  audio_ = std::move(audioTmp);
  hasAudio_ = !audio_.packets.empty();

  const bool vp8 = video_.codec == "V_VP8";
  const size_t n = video_.packets.size();
  for (size_t i = 0; i < n; i++)
    if (isKeyFrame(vp8, video_.packets[i].data, video_.packets[i].len)) keys_.push_back((uint32_t)i);
  // A decoder is handed timestamps to tell its pictures apart by: the packets', made to rise strictly.
  ptsUs_.resize(n);
  for (size_t i = 0; i < n; i++) {
    const int64_t t = i < video_.timestampsNs.size() ? video_.timestampsNs[i] / 1000 : (int64_t)i * 40000;
    ptsUs_[i] = i && t <= ptsUs_[i - 1] ? ptsUs_[i - 1] + 1 : t;
  }

  // Compute duration from timestamps or default duration.
  if (!video_.timestampsNs.empty()) {
    double lastTs = (double)video_.timestampsNs.back() / 1e9;
    double frameDur = video_.defaultDurationNs > 0
      ? video_.defaultDurationNs / 1e9
      : (video_.timestampsNs.size() > 1
          ? (double)(video_.timestampsNs.back() - video_.timestampsNs.front()) / ((double)(video_.timestampsNs.size() - 1) * 1e9)
          : 1.0 / 25.0);
    durationSec_ = lastTs + frameDur;
  } else {
    durationSec_ = (double)n / 25.0;
  }

  // The first frame is the answer to a seek to 0, which the thread finds waiting for it.
  onLoaded_ = std::move(onLoaded);
  state_ = State::Loading;
  seeking_ = true; seekReq_ = true; seekIdx_ = 0; gen_ = 1;
  paused_ = true; ended_ = false; clockSec_ = 0; lap_ = 0;
  publish();
  worker_ = std::thread([this, hardware] { run(hardware); });
  return true;
}

void VideoPlayer::close() {
  { std::lock_guard<std::mutex> g(m_); quit_ = true; }
  cv_.notify_all();
  if (worker_.joinable()) worker_.join();
  decoder_.reset();
  bytes_.clear();
  video_ = {};
  audio_ = {};
  hasAudio_ = false;
  keys_.clear(); ptsUs_.clear();
  durationSec_ = 0;
  onLoaded_ = nullptr;
  frameBuf_ = {};
  frameIdx_ = -1;
  clockSec_ = 0; lap_ = 0;
  paused_ = true; ended_ = false; seeking_ = false; frameChanged_ = false;
  queue_.clear(); pool_.clear();
  state_ = State::Closed; error_.clear();
  quit_ = false; loop_ = false; seekReq_ = false; workerEos_ = false; workerLap_ = 0;
  seekIdx_ = 0; gen_ = 0;
  stats_ = {};
  publish();
}

VideoPlayer::State VideoPlayer::state() const { std::lock_guard<std::mutex> g(m_); return state_; }
std::string VideoPlayer::error() const { std::lock_guard<std::mutex> g(m_); return error_; }
VideoPlayer::Stats VideoPlayer::stats() const { std::lock_guard<std::mutex> g(m_); return stats_; }
VideoPlayer::Info VideoPlayer::info() const { return { video_.width, video_.height, durationSec_, hasAudio_ }; }

void VideoPlayer::publish() {
  aClock_.store(clockSec_, std::memory_order_relaxed); aLap_.store(lap_, std::memory_order_relaxed);
  aPlaying_.store(!paused_ && !seeking_, std::memory_order_relaxed);
}

void VideoPlayer::play() {
  if (state() != State::Ready) return;
  if (ended_) seek(0);
  paused_ = false;
  publish();
}

void VideoPlayer::pause() { paused_ = true; publish(); }

void VideoPlayer::seek(double timeSec) {
  if (video_.packets.empty()) return;
  if (!(timeSec >= 0)) timeSec = 0;  // NaN too
  clockSec_ = std::min(timeSec, durationSec_);
  ended_ = false; lap_ = 0; seeking_ = true;
  {
    std::lock_guard<std::mutex> g(m_);
    gen_++; seekReq_ = true; seekIdx_ = (uint32_t)frameAt(clockSec_); workerEos_ = false;
  }
  publish();
  cv_.notify_all();
}

double VideoPlayer::frameTimeSec(size_t idx) const {
  if (idx < video_.timestampsNs.size()) return (double)video_.timestampsNs[idx] / 1e9;
  double frameDur = video_.defaultDurationNs > 0 ? video_.defaultDurationNs / 1e9 : 1.0 / 25.0;
  return (double)idx * frameDur;
}

// The frame shown at a time: the last one whose timestamp is not after it.
size_t VideoPlayer::frameAt(double timeSec) const {
  size_t target = 0;
  for (size_t i = 0, n = video_.packets.size(); i < n; i++) {
    if (frameTimeSec(i) <= timeSec) target = i;
    else break;
  }
  return target;
}

// A frame needs every frame since the key frame before it: where a decode towards `idx` starts.
size_t VideoPlayer::keyAtOrBefore(size_t idx) const {
  auto k = std::upper_bound(keys_.begin(), keys_.end(), (uint32_t)idx);
  return k == keys_.begin() ? 0 : *(k - 1);
}

size_t VideoPlayer::indexOfPts(int64_t ptsUs) const {
  auto it = std::lower_bound(ptsUs_.begin(), ptsUs_.end(), ptsUs);
  return it == ptsUs_.end() ? ptsUs_.size() - 1 : (size_t)(it - ptsUs_.begin());
}

// A queued frame becomes the current one; its buffer and the old one change places.
void VideoPlayer::take(Entry& e) {
  if (!e.frame.rgba.empty()) { std::swap(frameBuf_, e.frame); frameChanged_ = true; stats_.shown++; }
  frameIdx_ = (int32_t)e.idx;
  if (!e.frame.rgba.empty() && pool_.size() < kAhead + 2) pool_.push_back(std::move(e.frame));
}

VideoPlayer::Frame VideoPlayer::frame() {
  if (frameBuf_.rgba.empty()) return {};
  bool changed = frameChanged_;
  frameChanged_ = false;
  return { frameBuf_.rgba.data(), frameBuf_.width, frameBuf_.height, changed };
}

void VideoPlayer::tick(double dtSec, bool loop) {
  {
    std::lock_guard<std::mutex> g(m_);
    if (state_ != State::Ready) return;
    loop_ = loop;
    while (!queue_.empty() && queue_.front().gen != gen_) queue_.pop_front();  // decoded before the last seek
    if (seeking_) {
      // the first frame since the seek is its answer; the clock stands where the seek put it until then
      if (queue_.empty()) { cv_.notify_all(); return; }
      take(queue_.front()); queue_.pop_front();
      seeking_ = false;
    }
    if (!paused_ && !ended_) {
      if (dtSec > 0) clockSec_ += dtSec;
      if (clockSec_ >= durationSec_) {
        if (loop && durationSec_ > 0) { clockSec_ = std::fmod(clockSec_, durationSec_); lap_++; }
        else clockSec_ = durationSec_;
      }
      // every frame that is due, the last of them to stay
      while (!queue_.empty()) {
        Entry& e = queue_.front();
        if (e.lap > lap_ || (e.lap == lap_ && frameTimeSec(e.idx) > clockSec_)) break;
        take(e); queue_.pop_front();
      }
      // The end: the clock is there, and nothing more of this time around is to come (the thread has put the
      // stream out, or is on the next lap of a loop that was since switched off).
      if (!loop && clockSec_ >= durationSec_ && (queue_.empty() ? workerEos_ || workerLap_ > lap_ : queue_.front().lap > lap_)) { ended_ = true; paused_ = true; }
    }
  }
  publish();
  cv_.notify_all();  // room in the queue, or a lap to start
}

// ---- the decode thread ---------------------------------------------------------------------------------------------

bool VideoPlayer::openDecoder(bool hardware, std::string* err) {
  VideoFormat f; f.codec = video_.codec; f.width = video_.width; f.height = video_.height;
  for (const auto& p : video_.packets) f.maxPacket = std::max<size_t>(f.maxPacket, p.len);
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
  decoder_ = std::move(d);
  std::lock_guard<std::mutex> g(m_);
  stats_.decoder = decoder_->name(); stats_.hardware = decoder_->hardware();
  return true;
}

// The hardware decoder failed: libvpx takes over. False when there is none to take over, or this already is it.
bool VideoPlayer::fallBack(const std::string& why) {
  if (!decoder_ || !decoder_->hardware()) return false;
  HOST_LOGW("video: %s failed (%s): going on with libvpx", decoder_->name(), why.c_str());
  decoder_.reset();
  std::string e;
  return openDecoder(false, &e);
}

void VideoPlayer::run(bool hardware) {
  const size_t n = video_.packets.size();
  const auto fail = [&](const std::string& e) {
    { std::lock_guard<std::mutex> g(m_); if (state_ == State::Loading) { state_ = State::Failed; error_ = e; } }
    HOST_LOGW("video: %s", e.c_str());
    if (onLoaded_) onLoaded_();
  };
  std::string err;
  if (!openDecoder(hardware, &err)) { fail(err); return; }

  // A run of decoding starts at a key frame (`feed`) and wants pictures from `wantFrom` on: the seek's target, or
  // the first frame of a lap.
  size_t feed = 0, wantFrom = 0; int64_t lastOut = -1; uint32_t lap = 0; uint64_t gen = 0;
  bool active = false, eosSent = false, done = false, answered = false, loggedError = false;
  DecodedFrame spare;
  const auto start = [&](size_t target, uint32_t atLap) {
    feed = keyAtOrBefore(target); wantFrom = target; lastOut = (int64_t)feed - 1; lap = atLap; workerLap_ = atLap;  // under m_
    eosSent = false; done = false; answered = false; active = true;
  };
  // Is this picture wanted as RGBA? Not on the way to the target; not when the frame after it is due already.
  const auto want = [&](int64_t pts) {
    const size_t idx = indexOfPts(pts);
    if (idx < wantFrom) return false;
    if (idx == wantFrom || !aPlaying_.load(std::memory_order_relaxed) || idx + 1 >= n) return true;
    const uint32_t cl = aLap_.load(std::memory_order_relaxed);
    return !(lap < cl || (lap == cl && frameTimeSec(idx + 1) <= aClock_.load(std::memory_order_relaxed)));
  };

  std::unique_lock<std::mutex> lk(m_);
  for (;;) {
    if (quit_) break;
    if (seekReq_) {
      seekReq_ = false; gen = gen_; const size_t target = std::min<size_t>(seekIdx_, n - 1);
      queue_.clear(); workerEos_ = false;
      lk.unlock(); decoder_->flush(); lk.lock();
      start(target, 0);
      continue;
    }
    if (!active) { cv_.wait(lk); continue; }
    if (done) {
      // the stream is out: around again with loop, else until a seek
      if (!loop_) { cv_.wait(lk); continue; }
      const uint32_t next = lap + 1;
      workerEos_ = false;
      lk.unlock(); decoder_->flush(); lk.lock();
      start(0, next);
      continue;
    }
    if (queue_.size() >= kAhead) { cv_.wait(lk); continue; }
    if (spare.rgba.empty() && !pool_.empty()) { spare = std::move(pool_.back()); pool_.pop_back(); }
    lk.unlock();

    std::string e; bool progressed = false, broken = false;
    if (!eosSent) {
      VideoDecoder::Push r = VideoDecoder::Push::Busy;
      if (feed >= n) { r = decoder_->pushEnd(&e); if (r == VideoDecoder::Push::Ok) { eosSent = true; progressed = true; } }
      else if ((int64_t)feed - lastOut <= kInFlight) {
        r = decoder_->push(video_.packets[feed].data, video_.packets[feed].len, ptsUs_[feed], &e);
        if (r == VideoDecoder::Push::Ok) { feed++; progressed = true; }
      }
      if (r == VideoDecoder::Push::Error) {
        if (decoder_->hardware()) broken = true;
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
      r = decoder_->pull(&pts, want, &spare, &has, progressed ? 0 : 4, &pe);
      if (r == VideoDecoder::Pull::Error) { broken = true; e = pe; }
      else if (r == VideoDecoder::Pull::Frame && !has && !pe.empty() && !loggedError) { loggedError = true; HOST_LOGW("video: %s", pe.c_str()); }
      if (r == VideoDecoder::Pull::Frame && !has && !pe.empty()) e = pe;
    }
    if (broken) {
      // the hardware decoder is gone: libvpx from the frame after the last one that came out
      const size_t resume = std::max<size_t>(wantFrom, (size_t)(lastOut + 1));
      const bool ok = fallBack(e);
      lk.lock();
      if (!ok) {
        // no decoder left: the player stops where it is
        const bool loading = state_ == State::Loading;
        state_ = State::Failed; error_ = e; workerEos_ = true;
        lk.unlock();
        HOST_LOGW("video: %s", e.c_str());
        if (loading && onLoaded_) onLoaded_();
        lk.lock();
        break;
      }
      start(std::min(resume, n - 1), lap);
      continue;
    }

    lk.lock();
    bool loaded = false; std::string failure;
    if (r == VideoDecoder::Pull::Frame) {
      const size_t idx = indexOfPts(pts);
      lastOut = (int64_t)idx; stats_.decoded++;
      if (idx >= wantFrom && gen == gen_ && !seekReq_) {
        if (has || !answered) {
          // The run's first picture is its answer (a seek waits for it), with a picture or without.
          if (state_ == State::Loading) { if (has) { state_ = State::Ready; loaded = true; } else failure = e.empty() ? "the first video frame did not decode" : e; }
          if (failure.empty()) { queue_.push_back(Entry{(uint32_t)idx, lap, gen, has ? std::move(spare) : DecodedFrame{}}); if (has) spare = {}; }
          answered = true;
        } else stats_.dropped++;
      }
    } else if (r == VideoDecoder::Pull::End) {
      if (state_ == State::Loading) failure = e.empty() ? "the video has no frame that decodes" : e;
      else {
        // A run that put nothing out (its target was past the last picture) still answers its seek.
        if (!answered && gen == gen_ && !seekReq_) { queue_.push_back(Entry{(uint32_t)wantFrom, lap, gen, DecodedFrame{}}); answered = true; }
        done = true; workerEos_ = !loop_;
      }
    }
    if (loaded || !failure.empty()) {
      lk.unlock();
      if (!failure.empty()) fail(failure); else if (onLoaded_) onLoaded_();
      lk.lock();
      if (!failure.empty()) break;
    }
  }
  lk.unlock();
  decoder_.reset();  // here, not on the caller's thread: stopping a hardware decoder takes a while
}

}  // namespace video
}  // namespace host
