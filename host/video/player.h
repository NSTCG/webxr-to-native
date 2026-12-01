#pragma once
// A video player: the file demuxed once, then decoded by a thread of its own that keeps a few frames ahead of a
// clock the caller advances. The caller's thread (the page's) never decodes: tick() takes the frames that have come
// due out of the queue, and frame() hands the current one over as RGBA. One player is one playback: its clock and
// pause state are not shared.
//
// The decoder is the platform's hardware one where there is one and the caller lets it (Android's MediaCodec),
// else libvpx; a hardware decoder that fails, at the start or later, is replaced by libvpx where it stopped.
//
// A seek is asynchronous: the thread decodes from the last key frame before the target, and seeking() is true until
// tick() has taken that frame. So is the start: state() is Loading until the first frame is decoded.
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
  enum class State { Closed, Loading, Ready, Failed };
  struct Info { uint32_t width = 0, height = 0; double durationSec = 0; bool hasAudio = false; };
  struct Frame { const uint8_t* rgba = nullptr; uint32_t width = 0, height = 0; bool changed = false; };
  struct Stats { std::string decoder; bool hardware = false; uint64_t decoded = 0, shown = 0, dropped = 0; };

  ~VideoPlayer();
  // Demuxes now (false with *err: not a WebM video with VP9 or VP8) and starts the decode thread. `onLoaded` is
  // called once, on that thread, when state() has become Ready (the first frame is decoded) or Failed (error()).
  bool open(const uint8_t* data, size_t len, bool hardware, std::function<void()> onLoaded, std::string* err);
  State state() const;
  std::string error() const;
  void play();
  void pause();
  // Moves the clock; the frame at that time follows (seeking()). The clock stands until it has.
  void seek(double timeSec);
  void close();
  Info info() const;
  // The current frame; `changed` is true once for each new one.
  Frame frame();
  // Takes the frames that are due. While playing, the clock advances by dtSec first; at the end it starts over
  // (`loop`) or the player pauses, ended() true.
  void tick(double dtSec, bool loop);
  bool ended() const { return ended_; }
  bool paused() const { return paused_; }
  bool seeking() const { return seeking_; }
  double currentTime() const { return clockSec_; }
  int32_t frameIndex() const { return frameIdx_; }  // the packet the current frame came from
  Stats stats() const;

 private:
  // What the decode thread works on. It is shared with that thread, which outlives the player by the moment it
  // takes to finish its frame, stop its decoder and free the file and the frames: close() does not wait for it,
  // since the caller is the page's thread (waiting cost it a third of a second on a Quest 3).
  struct Core;
  std::shared_ptr<Core> core_;

  // ---- the caller's thread only ----
  DecodedFrame frameBuf_;            // the current frame
  int32_t frameIdx_ = -1;
  double clockSec_ = 0;
  uint32_t lap_ = 0;                 // times around, with loop
  bool paused_ = true, ended_ = false, seeking_ = false, frameChanged_ = false;

  static void run(std::shared_ptr<Core> core, bool hardware);
  void publish();
};

// Decode threads still running, the ones of closed players among them (the tests wait for none before they end).
int liveDecodeThreads();

// For the tests: a stand-in for the platform's hardware decoder (null: the platform's own again).
void setHardwareDecoderFactory(std::function<std::unique_ptr<VideoDecoder>()> make);

}  // namespace video
}  // namespace host
