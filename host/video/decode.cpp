#include "video/decode.h"
#include <algorithm>
#include <cstring>
#include <thread>
#include "video/yuv.h"

#ifdef HOST_HAS_VPX
#include <vpx/vpx_decoder.h>
#include <vpx/vp8dx.h>
#endif

namespace host {
namespace video {

#ifdef HOST_HAS_VPX
namespace {

// libvpx: a packet is decoded where it is pushed, and its picture (libvpx's own, valid until the next decode) waits
// for the pull that converts it.
class VpxDecoder : public VideoDecoder {
 public:
  ~VpxDecoder() override { close(); }
  const char* name() const override { return vp8_ ? "libvpx VP8" : "libvpx VP9"; }
  bool hardware() const override { return false; }

  bool open(const VideoFormat& f, std::string* err) override {
    close();
    const vpx_codec_iface_t* iface = nullptr;
    if (f.codec == "V_VP9") iface = vpx_codec_vp9_dx();
    else if (f.codec == "V_VP8") iface = vpx_codec_vp8_dx();
    else { *err = "unsupported video codec: " + f.codec; return false; }
    vpx_codec_dec_cfg_t cfg{};
    // Half the cores, four at most: the page's thread, the GL thread and the audio thread keep theirs.
    cfg.w = f.width; cfg.h = f.height; cfg.threads = std::clamp((int)std::thread::hardware_concurrency() / 2, 1, 4);
    vpx_codec_err_t res = vpx_codec_dec_init(&ctx_, iface, &cfg, 0);
    if (res != VPX_CODEC_OK) { *err = std::string("vpx_codec_dec_init: ") + vpx_codec_err_to_string(res); return false; }
    open_ = true; vp8_ = f.codec == "V_VP8";
    return true;
  }

  Push push(const uint8_t* data, size_t len, int64_t ptsUs, std::string* err) override {
    if (!open_) { *err = "decoder not open"; return Push::Error; }
    if (have_) return Push::Busy;
    vpx_codec_err_t res = vpx_codec_decode(&ctx_, data, (unsigned int)len, nullptr, 0);
    if (res != VPX_CODEC_OK) {
      const char* detail = vpx_codec_error_detail(&ctx_);
      *err = std::string("vpx_codec_decode: ") + vpx_codec_err_to_string(res) + (detail ? std::string(" (") + detail + ")" : "");
      return Push::Error;
    }
    // The frames must be taken either way; the last one is the one shown. None: a packet with a hidden frame only.
    vpx_codec_iter_t iter = nullptr; img_ = nullptr;
    while (vpx_image_t* f = vpx_codec_get_frame(&ctx_, &iter)) img_ = f;
    have_ = img_ != nullptr; pts_ = ptsUs;
    return Push::Ok;
  }
  Push pushEnd(std::string*) override { ended_ = true; return Push::Ok; }

  Pull pull(int64_t* ptsUs, const std::function<bool(int64_t)>& want, DecodedFrame* out, bool* has, int, std::string* err) override {
    *has = false;
    if (!have_) return ended_ ? Pull::End : Pull::None;
    have_ = false; *ptsUs = pts_;
    if (want(pts_)) *has = convert(img_, out, err);
    return Pull::Frame;
  }
  void flush() override { have_ = false; ended_ = false; img_ = nullptr; }

 private:
  void close() { if (open_) { vpx_codec_destroy(&ctx_); open_ = false; } have_ = false; img_ = nullptr; }

  bool convert(const vpx_image_t* img, DecodedFrame* out, std::string* err) const {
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
    const int xShift = (int)img->x_chroma_shift, yShift = (int)img->y_chroma_shift;
    if (high) yuvToRgba<uint16_t>(y, ys, u, us, v, vs, (int)w, (int)h, xShift, yShift, (int)img->bit_depth - 8, c, out->rgba.data());
    else if (xShift == 1) yuv8ToRgba(c, y, ys, u, us, v, vs, 1, (int)w, (int)h, yShift, out->rgba.data());
    else yuvToRgba<uint8_t>(y, ys, u, us, v, vs, (int)w, (int)h, xShift, yShift, 0, c, out->rgba.data());
    return true;
  }

  vpx_codec_ctx_t ctx_{};
  bool open_ = false, vp8_ = false, have_ = false, ended_ = false;
  vpx_image_t* img_ = nullptr; int64_t pts_ = 0;
};

}  // namespace

std::unique_ptr<VideoDecoder> createSoftwareDecoder() { return std::make_unique<VpxDecoder>(); }

#else  // !HOST_HAS_VPX

std::unique_ptr<VideoDecoder> createSoftwareDecoder() { return nullptr; }

#endif

#ifndef __ANDROID__
std::unique_ptr<VideoDecoder> createHardwareDecoder() { return nullptr; }
#endif

}  // namespace video
}  // namespace host
