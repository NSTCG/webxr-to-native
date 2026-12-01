#include "video/decode.h"
#include <cstring>
#include "video/yuv.h"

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
  ctx_ = ctx; width_ = width; height_ = height; vp8_ = codec == "V_VP8";
  return true;
}

bool VideoDecoder::decode(const uint8_t* data, size_t len, DecodedFrame* out, std::string* err) {
  auto* ctx = static_cast<vpx_codec_ctx_t*>(ctx_);
  if (!ctx) { *err = "decoder not open"; return false; }

  vpx_codec_err_t res = vpx_codec_decode(ctx, data, (unsigned int)len, nullptr, 0);
  if (res != VPX_CODEC_OK) {
    const char* detail = vpx_codec_error_detail(ctx);
    *err = std::string("vpx_codec_decode: ") + vpx_codec_err_to_string(res) + (detail ? std::string(" (") + detail + ")" : "");
    return false;
  }

  // The frames must be taken either way; the last one is the one shown.
  vpx_codec_iter_t iter = nullptr;
  vpx_image_t* img = nullptr;
  while (vpx_image_t* f = vpx_codec_get_frame(ctx, &iter)) img = f;
  if (!img || !out) return true;

  // Planar Y'CbCr, 8 bits or more, any chroma subsampling libvpx decodes to. Not RGB carried in the planes
  // (VPX_CS_SRGB) and not an alpha plane.
  if (!(img->fmt & VPX_IMG_FMT_PLANAR) || (img->fmt & VPX_IMG_FMT_HAS_ALPHA) || img->cs == VPX_CS_SRGB ||
      img->x_chroma_shift > 1 || img->y_chroma_shift > 1 || img->bit_depth < 8 || img->bit_depth > 16) {
    *err = "unsupported video pixel format (libvpx format " + std::to_string((int)img->fmt) + ", " + std::to_string(img->bit_depth) + " bits)";
    return false;
  }
  const bool high = (img->fmt & VPX_IMG_FMT_HIGHBITDEPTH) != 0;
  if (!high && img->bit_depth != 8) { *err = "unsupported video pixel format (" + std::to_string(img->bit_depth) + " bits in 8-bit planes)"; return false; }

  // The matrix the stream names. VP8 is always BT.601; a VP9 stream that names none is taken as a browser takes
  // it, BT.709 from HD sizes up and BT.601 below.
  const uint32_t w = img->d_w, h = img->d_h;
  bool bt709;
  if (vp8_ || img->cs == VPX_CS_BT_601 || img->cs == VPX_CS_SMPTE_170 || img->cs == VPX_CS_SMPTE_240) bt709 = false;
  else if (img->cs == VPX_CS_BT_709) bt709 = true;
  else bt709 = w >= 1280 || h >= 720;
  const YuvCoeffs c = yuvCoeffs(bt709, img->range == VPX_CR_FULL_RANGE);

  out->width = w; out->height = h;
  out->rgba.resize((size_t)w * h * 4);
  const uint8_t* y = img->planes[VPX_PLANE_Y]; const uint8_t* u = img->planes[VPX_PLANE_U]; const uint8_t* v = img->planes[VPX_PLANE_V];
  const int ys = img->stride[VPX_PLANE_Y], us = img->stride[VPX_PLANE_U], vs = img->stride[VPX_PLANE_V];
  if (high) yuvToRgba<uint16_t>(y, ys, u, us, v, vs, (int)w, (int)h, (int)img->x_chroma_shift, (int)img->y_chroma_shift, (int)img->bit_depth - 8, c, out->rgba.data());
  else yuvToRgba<uint8_t>(y, ys, u, us, v, vs, (int)w, (int)h, (int)img->x_chroma_shift, (int)img->y_chroma_shift, 0, c, out->rgba.data());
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
