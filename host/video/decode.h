#pragma once
// Video decoders behind one interface: packets in, pictures out as RGBA8, each tagged with the timestamp its packet
// carried. Two of them: libvpx in software (video/decode.cpp, every host built with it) and the platform's
// hardware decoder through MediaCodec (video/decode_mediacodec.cpp, Android). A decoder is driven by one thread,
// the player's (video/player.cpp), which falls back from the second to the first when it cannot be used.
//
// A decoder may hold several packets before their pictures come out, and a packet may show no picture at all (a
// hidden frame), so the two sides are separate: push() until Busy, pull() what is ready.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace host {
namespace video {

struct DecodedFrame {
  std::vector<uint8_t> rgba;  // width * height * 4 bytes, top-down RGBA8
  uint32_t width = 0, height = 0;
};

struct VideoFormat {
  std::string codec;          // the WebM CodecID: "V_VP9" or "V_VP8"
  uint32_t width = 0, height = 0;
  size_t maxPacket = 0;       // the largest packet of the stream, in bytes
};

class VideoDecoder {
 public:
  enum class Push { Ok, Busy, Error };
  enum class Pull { Frame, None, End, Error };
  virtual ~VideoDecoder() = default;
  virtual const char* name() const = 0;       // for the log and __native.video.stats
  virtual bool hardware() const = 0;
  virtual bool open(const VideoFormat& format, std::string* err) = 0;
  // One packet, with the timestamp its picture comes out with. Busy: not now, pull first. Error: this decoder is
  // done for (hardware), or the packet does not decode (software, which goes on with the next).
  virtual Push push(const uint8_t* data, size_t len, int64_t ptsUs, std::string* err) = 0;
  // No more packets until flush(): what is held comes out, then pull() says End.
  virtual Push pushEnd(std::string* err) = 0;
  // The next picture, in order, waiting up to waitMs for one. Frame: *ptsUs is set; if want(pts) the picture was
  // converted into *out and *has is true (false, with *err, if it could not be: a pixel format not handled), else
  // it was let go of unconverted, which is all a frame on the way to a seek's target needs.
  virtual Pull pull(int64_t* ptsUs, const std::function<bool(int64_t)>& want, DecodedFrame* out, bool* has, int waitMs, std::string* err) = 0;
  // Before a jump: everything held is dropped. The next packet pushed is a key frame.
  virtual void flush() = 0;
};

// Null where this build has none: no libvpx (HOST_HAS_VPX), not Android.
std::unique_ptr<VideoDecoder> createSoftwareDecoder();
std::unique_ptr<VideoDecoder> createHardwareDecoder();

}  // namespace video
}  // namespace host
