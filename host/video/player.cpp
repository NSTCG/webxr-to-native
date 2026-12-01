#include "video/player.h"
#include <algorithm>
#include <cstring>
#include "core/log.h"

namespace host {
namespace video {

namespace {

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

}  // namespace

VideoPlayer::~VideoPlayer() { close(); }

bool VideoPlayer::open(const uint8_t* data, size_t len, std::string* err) {
  close();
  bytes_.assign(data, data + len);

  audio::WebmAudio audioTmp;
  audio::WebmVideo videoTmp;
  if (!audio::demuxWebm(bytes_.data(), bytes_.size(), &audioTmp, &videoTmp, err)) { close(); return false; }

  video_ = std::move(videoTmp);
  audio_ = std::move(audioTmp);
  hasAudio_ = !audio_.packets.empty();

  if (!decoder_.open(video_.codec, video_.width, video_.height, err)) { close(); return false; }

  const bool vp8 = video_.codec == "V_VP8";
  for (size_t i = 0; i < video_.packets.size(); i++)
    if (isKeyFrame(vp8, video_.packets[i].data, video_.packets[i].len)) keys_.push_back((uint32_t)i);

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
    durationSec_ = (double)video_.packets.size() / 25.0;
  }

  // The first frame is decoded now: the element has a picture from loadeddata on, and a file whose frames do not
  // decode (a profile this libvpx was not built for, a damaged stream) fails here instead of playing nothing.
  if (!decodeFrame(0, err) || frameBuf_.rgba.empty()) {
    if (err->empty()) *err = "the first video frame did not decode";
    close(); return false;
  }
  ready_ = true;
  paused_ = true;
  ended_ = false;
  clockSec_ = 0;
  return true;
}

void VideoPlayer::play() {
  if (!ready_) return;
  if (ended_) seek(0);
  paused_ = false;
}

void VideoPlayer::pause() { paused_ = true; }

void VideoPlayer::seek(double timeSec) {
  if (!ready_) return;
  if (!(timeSec >= 0)) timeSec = 0;  // NaN too
  clockSec_ = std::min(timeSec, durationSec_);
  ended_ = false;
  decodeFrame(frameAt(clockSec_));
}

void VideoPlayer::close() {
  decoder_.close();
  bytes_.clear();
  video_ = {};
  audio_ = {};
  hasAudio_ = false;
  frameBuf_ = {};
  frameIdx_ = -1;
  keys_.clear();
  clockSec_ = 0;
  durationSec_ = 0;
  paused_ = true;
  ended_ = false;
  ready_ = false;
  frameChanged_ = false;
  decodeFailed_ = false;
}

VideoPlayer::Info VideoPlayer::info() const {
  return { video_.width, video_.height, durationSec_, hasAudio_ };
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

// Makes packet `idx` the current frame. A frame needs every frame since the key frame before it, so the decode runs
// from the frame after the current one, or from the last key frame at or before `idx` when that is later (a jump
// ahead) or `idx` is behind the current frame (a jump back). Only the target is converted to RGBA.
bool VideoPlayer::decodeFrame(size_t idx, std::string* err) {
  if (idx >= video_.packets.size() || (int32_t)idx == frameIdx_) return true;
  auto k = std::upper_bound(keys_.begin(), keys_.end(), (uint32_t)idx);
  const size_t key = k == keys_.begin() ? 0 : *(k - 1);
  size_t from = (int32_t)idx < frameIdx_ ? key : (size_t)(frameIdx_ + 1);
  if (key > from) from = key;
  bool ok = true; std::string e;
  for (size_t i = from; i <= idx; i++) {
    if (decoder_.decode(video_.packets[i].data, video_.packets[i].len, i == idx ? &frameBuf_ : nullptr, &e)) continue;
    ok = false;
    if (!decodeFailed_) { decodeFailed_ = true; HOST_LOGW("video: frame %zu: %s", i, e.c_str()); }
    if (err && err->empty()) *err = e;
  }
  frameIdx_ = (int32_t)idx;
  frameChanged_ = true;
  return ok;
}

VideoPlayer::Frame VideoPlayer::frame() {
  if (!ready_ || frameBuf_.rgba.empty()) return {};
  bool changed = frameChanged_;
  frameChanged_ = false;
  return { frameBuf_.rgba.data(), frameBuf_.width, frameBuf_.height, changed };
}

void VideoPlayer::tick(double dtSec) {
  if (!ready_ || paused_ || ended_) return;
  if (dtSec > 0) clockSec_ += dtSec;

  if (clockSec_ >= durationSec_) {
    clockSec_ = durationSec_;
    decodeFrame(video_.packets.size() - 1);
    ended_ = true;
    paused_ = true;
    return;
  }

  decodeFrame(frameAt(clockSec_));
}

}  // namespace video
}  // namespace host
