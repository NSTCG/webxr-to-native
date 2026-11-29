#pragma once
// VP9 video decoding through libvpx: one frame at a time, YUV I420 → RGBA8 conversion.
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
  bool decode(const uint8_t* data, size_t len, DecodedFrame* out, std::string* err);
  void close();
 private:
  void* ctx_ = nullptr;  // vpx_codec_ctx_t*, opaque to avoid leaking the vpx header
  uint32_t width_ = 0, height_ = 0;
};

}  // namespace video
}  // namespace host
