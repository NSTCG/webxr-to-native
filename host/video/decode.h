#pragma once
// VP9 / VP8 video decoding through libvpx: one packet at a time, the shown frame converted to RGBA8 (video/yuv.h).
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace host {
namespace video {

struct DecodedFrame {
  std::vector<uint8_t> rgba;  // width * height * 4 bytes, top-down RGBA8
  uint32_t width = 0, height = 0;
};

class VideoDecoder {
 public:
  ~VideoDecoder();
  bool open(const std::string& codec, uint32_t width, uint32_t height, std::string* err);
  // Decodes one packet. With `out`, the frame it shows is converted into it; a packet that shows none (a hidden
  // frame) leaves `out` as it was. Without `out` the packet is only decoded, which is all a frame on the way to a
  // seek's target needs. False with *err set when the packet does not decode or its pixel format is not handled.
  bool decode(const uint8_t* data, size_t len, DecodedFrame* out, std::string* err);
  void close();
 private:
  void* ctx_ = nullptr;  // vpx_codec_ctx_t*, opaque to avoid leaking the vpx header
  uint32_t width_ = 0, height_ = 0;
  bool vp8_ = false;
};

}  // namespace video
}  // namespace host
