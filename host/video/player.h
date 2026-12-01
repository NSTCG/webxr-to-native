#pragma once
// A video player: the file demuxed once, then its frames decoded as a clock the caller advances reaches them. No
// thread of its own: tick() and seek() decode on the caller's. Owns the bytes and the current frame; the caller
// gets a pointer to that frame's RGBA. One player is one playback: its clock and pause state are not shared.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "audio/webm.h"
#include "video/decode.h"

namespace host {
namespace video {

class VideoPlayer {
 public:
  struct Info { uint32_t width = 0, height = 0; double durationSec = 0; bool hasAudio = false; };
  struct Frame { const uint8_t* rgba = nullptr; uint32_t width = 0, height = 0; bool changed = false; };

  ~VideoPlayer();
  bool open(const uint8_t* data, size_t len, std::string* err);
  void play();
  void pause();
  // Moves the clock and decodes the frame shown at that time, paused or not, from the last key frame before it.
  void seek(double timeSec);
  void close();
  Info info() const;
  // The current frame; `changed` is true once for each new one.
  Frame frame();
  // Advances the clock while playing and decodes up to the frame it reaches; at the end it pauses, ended() true.
  void tick(double dtSec);
  bool ended() const { return ended_; }
  bool paused() const { return paused_; }
  double currentTime() const { return clockSec_; }

  const audio::WebmAudio& audioTrack() const { return audio_; }
  bool hasAudio() const { return hasAudio_; }

 private:
  std::vector<uint8_t> bytes_;       // the whole file, owned
  audio::WebmVideo video_;
  audio::WebmAudio audio_;
  bool hasAudio_ = false;
  VideoDecoder decoder_;
  DecodedFrame frameBuf_;            // current decoded frame
  int32_t frameIdx_ = -1;           // which packet index is in frameBuf_
  double clockSec_ = 0;
  double durationSec_ = 0;
  bool paused_ = true;
  bool ended_ = false;
  bool ready_ = false;
  bool frameChanged_ = false;

  std::vector<uint32_t> keys_;       // the packets that are key frames, ascending
  bool decodeFailed_ = false;        // a decode error was logged (once a playback, not once a frame)

  double frameTimeSec(size_t idx) const;
  size_t frameAt(double timeSec) const;
  bool decodeFrame(size_t idx, std::string* err = nullptr);
};

}  // namespace video
}  // namespace host
