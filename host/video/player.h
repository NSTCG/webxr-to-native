#pragma once
// A video player: demux, decode-on-demand, frame pacing with a small ahead-buffer.
// Owns the bytes and the decoded frames; the caller gets a pointer to the current RGBA frame.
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
  void seek(double timeSec);
  void close();
  Info info() const;
  Frame frame();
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

  double frameTimeSec(size_t idx) const;
  void decodeFrame(size_t idx);
};

}  // namespace video
}  // namespace host
