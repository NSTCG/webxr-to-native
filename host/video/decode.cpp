#include "video/decode.h"
#include <algorithm>
#include <cstring>

#ifdef HOST_HAS_VPX
#include <vpx/vpx_decoder.h>
#include <vpx/vp8dx.h>
#endif

namespace host {
namespace video {

#ifdef HOST_HAS_VPX

VideoDecoder::~VideoDecoder() { close(); }

bool VideoDecoder::open(const std::string& codec, uint32_t width, uint32_t height, std::string* err) {
  close();
  const vpx_codec_iface_t* iface = nullptr;
  if (codec == "V_VP9") iface = vpx_codec_vp9_dx();
  else if (codec == "V_VP8") iface = vpx_codec_vp8_dx();
  else { *err = "unsupported video codec: " + codec; return false; }

  auto* ctx = new vpx_codec_ctx_t{};
  vpx_codec_dec_cfg_t cfg{};
  cfg.w = width; cfg.h = height; cfg.threads = 2;
  vpx_codec_err_t res = vpx_codec_dec_init(ctx, iface, &cfg, 0);
  if (res != VPX_CODEC_OK) {
    *err = std::string("vpx_codec_dec_init: ") + vpx_codec_err_to_string(res);
    delete ctx; return false;
  }
  ctx_ = ctx; width_ = width; height_ = height;
  return true;
}

static void yuv420ToRgba(const uint8_t* yPlane, int yStride,
                         const uint8_t* uPlane, int uStride,
                         const uint8_t* vPlane, int vStride,
                         uint32_t w, uint32_t h, uint8_t* rgba) {
  for (uint32_t y = 0; y < h; y++) {
    for (uint32_t x = 0; x < w; x++) {
      int Y = yPlane[y * yStride + x];
      int U = uPlane[(y / 2) * uStride + (x / 2)] - 128;
      int V = vPlane[(y / 2) * vStride + (x / 2)] - 128;
      int R = Y + ((351 * V) >> 8);
      int G = Y - ((179 * V + 86 * U) >> 8);
      int B = Y + ((443 * U) >> 8);
      uint8_t* p = rgba + (y * w + x) * 4;
      p[0] = (uint8_t)std::clamp(R, 0, 255);
      p[1] = (uint8_t)std::clamp(G, 0, 255);
      p[2] = (uint8_t)std::clamp(B, 0, 255);
      p[3] = 255;
    }
  }
}

bool VideoDecoder::decode(const uint8_t* data, size_t len, DecodedFrame* out, std::string* err) {
  auto* ctx = static_cast<vpx_codec_ctx_t*>(ctx_);
  if (!ctx) { *err = "decoder not open"; return false; }

  vpx_codec_err_t res = vpx_codec_decode(ctx, data, (unsigned int)len, nullptr, 0);
  if (res != VPX_CODEC_OK) {
    *err = std::string("vpx_codec_decode: ") + vpx_codec_err_to_string(res);
    return false;
  }

  vpx_codec_iter_t iter = nullptr;
  vpx_image_t* img = vpx_codec_get_frame(ctx, &iter);
  if (!img) { *err = "no frame decoded"; return false; }

  uint32_t w = img->d_w, h = img->d_h;
  out->width = w; out->height = h;
  out->rgba.resize(w * h * 4);
  yuv420ToRgba(img->planes[0], img->stride[0],
               img->planes[1], img->stride[1],
               img->planes[2], img->stride[2],
               w, h, out->rgba.data());
  return true;
}

void VideoDecoder::close() {
  if (ctx_) {
    vpx_codec_destroy(static_cast<vpx_codec_ctx_t*>(ctx_));
    delete static_cast<vpx_codec_ctx_t*>(ctx_);
    ctx_ = nullptr;
  }
}

#else  // !HOST_HAS_VPX

VideoDecoder::~VideoDecoder() {}
bool VideoDecoder::open(const std::string&, uint32_t, uint32_t, std::string* err) { *err = "video decoding not available (no libvpx)"; return false; }
bool VideoDecoder::decode(const uint8_t*, size_t, DecodedFrame*, std::string* err) { *err = "video decoding not available"; return false; }
void VideoDecoder::close() {}

#endif

}  // namespace video
}  // namespace host
