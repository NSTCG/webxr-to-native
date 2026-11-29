#include "video/player.h"
#include <algorithm>
#include <cstring>

namespace host {
namespace video {

VideoPlayer::~VideoPlayer() { close(); }

bool VideoPlayer::open(const uint8_t* data, size_t len, std::string* err) {
  close();
  bytes_.assign(data, data + len);

  audio::WebmAudio audioTmp;
  audio::WebmVideo videoTmp;
  if (!audio::demuxWebm(bytes_.data(), bytes_.size(), &audioTmp, &videoTmp, err)) return false;

  video_ = std::move(videoTmp);
  audio_ = std::move(audioTmp);
  hasAudio_ = !audio_.packets.empty();

  if (!decoder_.open(video_.codec, video_.width, video_.height, err)) return false;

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

  // Decode the first frame so readyState can be HAVE_CURRENT_DATA immediately.
  decodeFrame(0);
  ready_ = true;
  paused_ = true;
  ended_ = false;
  clockSec_ = 0;
  return true;
}

void VideoPlayer::play() {
  if (!ready_) return;
  if (ended_) { clockSec_ = 0; ended_ = false; }
  paused_ = false;
}

void VideoPlayer::pause() { paused_ = true; }

void VideoPlayer::seek(double timeSec) {
  clockSec_ = std::clamp(timeSec, 0.0, durationSec_);
  ended_ = false;
  frameChanged_ = true;
}

void VideoPlayer::close() {
  decoder_.close();
  bytes_.clear();
  video_ = {};
  audio_ = {};
  hasAudio_ = false;
  frameBuf_ = {};
  frameIdx_ = -1;
  clockSec_ = 0;
  durationSec_ = 0;
  paused_ = true;
  ended_ = false;
  ready_ = false;
}

VideoPlayer::Info VideoPlayer::info() const {
  return { video_.width, video_.height, durationSec_, hasAudio_ };
}

double VideoPlayer::frameTimeSec(size_t idx) const {
  if (idx < video_.timestampsNs.size()) return (double)video_.timestampsNs[idx] / 1e9;
  double frameDur = video_.defaultDurationNs > 0 ? video_.defaultDurationNs / 1e9 : 1.0 / 25.0;
  return (double)idx * frameDur;
}

void VideoPlayer::decodeFrame(size_t idx) {
  if (idx >= video_.packets.size() || (int32_t)idx == frameIdx_) return;
  // VP9 needs sequential decode from the last keyframe.  For simplicity in this initial
  // implementation we decode sequentially from the current position.  Seeking backward
  // decodes from the beginning (small videos, tolerable latency).
  if ((int32_t)idx < frameIdx_) {
    // Reset decoder for backward seek.
    std::string err;
    decoder_.close();
    decoder_.open(video_.codec, video_.width, video_.height, &err);
    for (size_t i = 0; i <= idx; i++) {
      decoder_.decode(video_.packets[i].data, video_.packets[i].len, &frameBuf_, &err);
    }
  } else {
    std::string err;
    for (size_t i = (size_t)(frameIdx_ < 0 ? 0 : frameIdx_ + 1); i <= idx; i++) {
      decoder_.decode(video_.packets[i].data, video_.packets[i].len, &frameBuf_, &err);
    }
  }
  frameIdx_ = (int32_t)idx;
  frameChanged_ = true;
}

VideoPlayer::Frame VideoPlayer::frame() {
  if (!ready_ || frameBuf_.rgba.empty()) return {};
  bool changed = frameChanged_;
  frameChanged_ = false;
  return { frameBuf_.rgba.data(), frameBuf_.width, frameBuf_.height, changed };
}

void VideoPlayer::tick(double dtSec) {
  if (!ready_ || paused_ || ended_) return;
  clockSec_ += dtSec;

  // Find the frame index for the current clock position.
  size_t target = 0;
  size_t n = video_.packets.size();
  for (size_t i = 0; i < n; i++) {
    if (frameTimeSec(i) <= clockSec_) target = i;
    else break;
  }

  if (target >= n - 1 && clockSec_ >= durationSec_) {
    decodeFrame(n - 1);
    ended_ = true;
    paused_ = true;
    return;
  }

  decodeFrame(target);
}

}  // namespace video
}  // namespace host
