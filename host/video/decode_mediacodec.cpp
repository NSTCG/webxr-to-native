// The platform's hardware video decoder on Android (a Quest's Snapdragon decodes VP9), through the NDK's MediaCodec.
// Its pictures are taken as byte buffers of Y'CbCr and converted to RGBA with NEON (video/yuv.h): the pixels still
// cross the CPU once, since what the page does with a frame is upload it; the decode itself, the costly part, is
// the chip's.
//
// Where a picture's planes are in its buffer is the decoder's choice, so it is read from what the codec says of
// each buffer: its "image-data" (a MediaImage2: an offset, a pixel step and a row step for each plane), and where
// a codec gives none, the colour format with its stride and slice height. (Rendering into an image reader instead
// was tried first: a Quest 3's decoder hands that only a luma plane.)
//
// Used only when the platform's decoder for the codec is a hardware one: Android's own software decoders are libvpx
// behind a process boundary, and the libvpx built in (video/decode.cpp) does that with less in the way. The player
// falls back to it as well when this decoder fails, at open (a Quest's VP9 decoder refuses a picture of 128x72) or
// later (a codec the system took back while the app was in the background, a layout not handled here).
#include "video/decode.h"
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <cstdio>
#include <cstring>
#include "core/log.h"
#include "video/yuv.h"

namespace host {
namespace video {
namespace {

// MediaCodecInfo.CodecCapabilities' colour formats.
constexpr int32_t kPlanar = 19, kSemiPlanar = 21, kPackedPlanar = 20, kPackedSemiPlanar = 39, kFlexible = 0x7F420888,
                  kQcomSemiPlanar = 0x7FA30C00, kQcomSemiPlanar32m = 0x7FA30C04;

// Where the planes of a picture are in its buffer.
struct Layout {
  int w = 0, h = 0;                          // the picture
  size_t yOff = 0, uOff = 0, vOff = 0;       // each plane's first sample
  int yRow = 0, uRow = 0, vRow = 0, uvStep = 0;  // row steps, and the chroma planes' pixel step
};

// Android's MediaImage2 (media/hardware/VideoAPI.h), as the "image-data" of a buffer's format carries it.
struct MediaImage2 {
  uint32_t type, numPlanes, width, height, bitDepth, bitDepthAllocated;
  struct Plane { uint32_t offset; int32_t colInc, rowInc; uint32_t horizSubsampling, vertSubsampling; } plane[4];
};

class MediaCodecDecoder : public VideoDecoder {
 public:
  ~MediaCodecDecoder() override { close(); }
  const char* name() const override { return name_.c_str(); }
  bool hardware() const override { return true; }

  bool open(const VideoFormat& f, std::string* err) override {
    close();
    const char* mime = f.codec == "V_VP9" ? "video/x-vnd.on2.vp9" : f.codec == "V_VP8" ? "video/x-vnd.on2.vp8" : nullptr;
    if (!mime) { *err = "no MediaCodec type for " + f.codec; return false; }
    if (!f.width || !f.height) { *err = "the video track has no size"; return false; }
    codec_ = AMediaCodec_createDecoderByType(mime);
    if (!codec_) { *err = std::string("no MediaCodec decoder for ") + mime; return false; }
    char* n = nullptr;
    if (AMediaCodec_getName(codec_, &n) == AMEDIA_OK && n) { name_ = std::string("MediaCodec ") + n; AMediaCodec_releaseName(codec_, n); }
    else name_ = "MediaCodec";
    // Android's software decoders: c2.android.* (Codec2) and OMX.google.* before it.
    if (name_.find(" c2.android.") != std::string::npos || name_.find(" OMX.google.") != std::string::npos) {
      *err = "the platform's decoder is a software one (" + name_ + ")"; close(); return false;
    }
    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, (int32_t)f.width);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)f.height);
    if (f.maxPacket) AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, (int32_t)f.maxPacket);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, kFlexible);  // 8-bit 4:2:0, the layout the codec's own
    AMediaFormat_setInt32(fmt, "priority", 0);  // realtime
    media_status_t ms = AMediaCodec_configure(codec_, fmt, nullptr, nullptr, 0);
    AMediaFormat_delete(fmt);
    if (ms != AMEDIA_OK) { *err = name_ + " would not configure for " + std::to_string(f.width) + "x" + std::to_string(f.height) + " (" + std::to_string((int)ms) + ")"; close(); return false; }
    ms = AMediaCodec_start(codec_);
    if (ms != AMEDIA_OK) { *err = name_ + " would not start (" + std::to_string((int)ms) + ")"; close(); return false; }
    started_ = true; vp8_ = f.codec == "V_VP8"; width_ = (int)f.width; height_ = (int)f.height;
    return true;
  }

  Push push(const uint8_t* data, size_t len, int64_t ptsUs, std::string* err) override {
    if (!started_) { *err = "decoder not open"; return Push::Error; }
    const ssize_t i = AMediaCodec_dequeueInputBuffer(codec_, 1000);
    if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return Push::Busy;
    if (i < 0) { *err = name_ + ": no input buffer (" + std::to_string((long)i) + ")"; return Push::Error; }
    size_t cap = 0; uint8_t* buf = AMediaCodec_getInputBuffer(codec_, (size_t)i, &cap);
    if (!buf || len > cap) { *err = name_ + ": a packet of " + std::to_string(len) + " bytes does not fit its input buffer (" + std::to_string(cap) + ")"; return Push::Error; }
    memcpy(buf, data, len);
    const media_status_t ms = AMediaCodec_queueInputBuffer(codec_, (size_t)i, 0, len, (uint64_t)ptsUs, 0);
    if (ms != AMEDIA_OK) { *err = name_ + ": the packet was refused (" + std::to_string((int)ms) + ")"; return Push::Error; }
    return Push::Ok;
  }
  Push pushEnd(std::string* err) override {
    if (!started_) { *err = "decoder not open"; return Push::Error; }
    const ssize_t i = AMediaCodec_dequeueInputBuffer(codec_, 1000);
    if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return Push::Busy;
    if (i < 0) { *err = name_ + ": no input buffer (" + std::to_string((long)i) + ")"; return Push::Error; }
    const media_status_t ms = AMediaCodec_queueInputBuffer(codec_, (size_t)i, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
    if (ms != AMEDIA_OK) { *err = name_ + ": the end of the stream was refused (" + std::to_string((int)ms) + ")"; return Push::Error; }
    return Push::Ok;
  }

  Pull pull(int64_t* ptsUs, const std::function<bool(int64_t)>& want, DecodedFrame* out, bool* has, int waitMs, std::string* err) override {
    *has = false;
    if (!started_) { *err = "decoder not open"; return Pull::Error; }
    if (ended_) return Pull::End;
    AMediaCodecBufferInfo info{};
    const ssize_t i = AMediaCodec_dequeueOutputBuffer(codec_, &info, (int64_t)waitMs * 1000);
    if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER || i == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) return Pull::None;
    if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) { readFormat(); return Pull::None; }
    if (i < 0) { *err = name_ + ": no output buffer (" + std::to_string((long)i) + ")"; return Pull::Error; }
    const bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
    if (eos && info.size == 0) { AMediaCodec_releaseOutputBuffer(codec_, (size_t)i, false); ended_ = true; return Pull::End; }
    if (eos) ended_ = true;  // a last picture that carries the flag itself: End is the next answer
    *ptsUs = info.presentationTimeUs;
    bool ok = true;
    if (want(info.presentationTimeUs)) {
      size_t cap = 0; const uint8_t* buf = AMediaCodec_getOutputBuffer(codec_, (size_t)i, &cap);
      Layout l;
      ok = buf && info.offset >= 0 && info.size > 0 && (size_t)info.offset + (size_t)info.size <= cap && layoutOf((size_t)i, (size_t)info.size, &l, err);
      if (!buf && err->empty()) *err = name_ + ": a picture without a buffer";
      else if (!ok && err->empty()) *err = name_ + ": a picture of " + std::to_string(info.size) + " bytes at " + std::to_string(info.offset) + " in a buffer of " + std::to_string(cap);
      if (ok) { convert(buf + info.offset, l, out); *has = true; }
    }
    AMediaCodec_releaseOutputBuffer(codec_, (size_t)i, false);
    return ok ? Pull::Frame : Pull::Error;
  }

  void flush() override {
    if (!started_) return;
    AMediaCodec_flush(codec_);
    ended_ = false;
  }

 private:
  // What the decoder says of its pictures: the layout's defaults, the range and the matrix where the stream names them.
  void readFormat() {
    AMediaFormat* f = AMediaCodec_getOutputFormat(codec_);
    if (!f) return;
    int32_t v = 0;
    if (AMediaFormat_getInt32(f, "color-range", &v)) range_ = v;        // 1 full, 2 limited
    if (AMediaFormat_getInt32(f, "color-standard", &v)) standard_ = v;  // 1 BT.709, 2 and 4 BT.601, 6 BT.2020
    readGeometry(f);
    HOST_LOGI("video: %s output %dx%d (stride %d, slice height %d, crop %d,%d %dx%d), colour format 0x%x, range %d, standard %d", name_.c_str(), fmtW_, fmtH_, stride_, sliceHeight_,
              cropLeft_, cropTop_, cropW_, cropH_, colorFormat_, range_, standard_);
    AMediaFormat_delete(f);
  }
  void readGeometry(AMediaFormat* f) {
    int32_t v = 0, l = 0, t = 0, r = 0, b = 0;
    if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &v)) fmtW_ = v;
    if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &v)) fmtH_ = v;
    if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, &v)) colorFormat_ = v;
    stride_ = AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_STRIDE, &v) && v > 0 ? v : fmtW_;
    sliceHeight_ = AMediaFormat_getInt32(f, "slice-height", &v) && v > 0 ? v : fmtH_;
    // the crop's right and bottom are the last column and row, not one past them
    if (AMediaFormat_getInt32(f, "crop-left", &l) && AMediaFormat_getInt32(f, "crop-top", &t) && AMediaFormat_getInt32(f, "crop-right", &r) && AMediaFormat_getInt32(f, "crop-bottom", &b) && r >= l && b >= t) {
      cropLeft_ = l; cropTop_ = t; cropW_ = r - l + 1; cropH_ = b - t + 1;
    } else { cropLeft_ = 0; cropTop_ = 0; cropW_ = fmtW_; cropH_ = fmtH_; }
  }

  // The layout of output buffer `index`, checked against its `size`: every sample the conversion reads is inside.
  bool layoutOf(size_t index, size_t size, Layout* l, std::string* err) {
    bool described = false;
    if (AMediaFormat* bf = AMediaCodec_getBufferFormat(codec_, index)) {
      void* data = nullptr; size_t n = 0;
      if (AMediaFormat_getBuffer(bf, "image-data", &data, &n) && data && n >= sizeof(MediaImage2)) {
        MediaImage2 m; memcpy(&m, data, sizeof m);
        const auto &Y = m.plane[0], &U = m.plane[1], &V = m.plane[2];
        // 8-bit Y'CbCr 4:2:0, the chroma planes laid out alike
        if (m.type == 1 && m.numPlanes == 3 && m.bitDepth == 8 && m.bitDepthAllocated == 8 && Y.colInc == 1 && U.horizSubsampling == 2 && U.vertSubsampling == 2 &&
            V.horizSubsampling == 2 && V.vertSubsampling == 2 && U.colInc == V.colInc && (U.colInc == 1 || U.colInc == 2) && Y.rowInc > 0 && U.rowInc > 0 && V.rowInc > 0) {
          l->w = (int)m.width; l->h = (int)m.height; l->yOff = Y.offset; l->uOff = U.offset; l->vOff = V.offset;
          l->yRow = Y.rowInc; l->uRow = U.rowInc; l->vRow = V.rowInc; l->uvStep = U.colInc;
          described = true;
        } else if (first_) {
          HOST_LOGW("video: %s image-data not handled: type %u, %u planes, %ux%u, %u/%u bits, Y +%u %d/%d, U +%u %d/%d (%ux%u), V +%u %d/%d", name_.c_str(), m.type, m.numPlanes, m.width, m.height, m.bitDepth,
                    m.bitDepthAllocated, Y.offset, Y.colInc, Y.rowInc, U.offset, U.colInc, U.rowInc, U.horizSubsampling, U.vertSubsampling, V.offset, V.colInc, V.rowInc);
        }
      }
      if (!described) readGeometry(bf);  // a buffer's own format is the newest word on the stride
      AMediaFormat_delete(bf);
    }
    if (!described) {
      // No description: the colour format's layout, with the stride and slice height.
      const int S = stride_ > 0 ? stride_ : width_, H = sliceHeight_ > 0 ? sliceHeight_ : height_;
      const int left = cropLeft_ & ~1, top = cropTop_ & ~1;
      l->w = cropW_ > 0 ? cropW_ : width_; l->h = cropH_ > 0 ? cropH_ : height_;
      l->yRow = S; l->yOff = (size_t)top * S + left;
      if (colorFormat_ == kSemiPlanar || colorFormat_ == kPackedSemiPlanar || colorFormat_ == kQcomSemiPlanar || colorFormat_ == kQcomSemiPlanar32m) {
        l->uvStep = 2; l->uRow = l->vRow = S; l->uOff = (size_t)S * H + (size_t)(top / 2) * S + left; l->vOff = l->uOff + 1;
      } else if (colorFormat_ == kPlanar || colorFormat_ == kPackedPlanar) {
        const int cs = (S + 1) / 2, chh = (H + 1) / 2;
        l->uvStep = 1; l->uRow = l->vRow = cs; l->uOff = (size_t)S * H + (size_t)(top / 2) * cs + left / 2; l->vOff = l->uOff + (size_t)cs * chh;
      } else {
        *err = name_ + ": a colour format not handled (0x" + hex(colorFormat_) + ") and no image-data";
        return false;
      }
    }
    const int cw = (l->w + 1) / 2, ch = (l->h + 1) / 2;
    const bool fits = l->w > 0 && l->h > 0 && l->yOff + (size_t)l->yRow * (l->h - 1) + l->w <= size &&
                      l->uOff + (size_t)l->uRow * (ch - 1) + (size_t)(cw - 1) * l->uvStep + 1 <= size && l->vOff + (size_t)l->vRow * (ch - 1) + (size_t)(cw - 1) * l->uvStep + 1 <= size;
    if (first_ || !fits) {
      HOST_LOGI("video: %s picture %dx%d in %zu bytes%s: Y +%zu row %d, U +%zu row %d, V +%zu row %d, chroma step %d%s", name_.c_str(), l->w, l->h, size, described ? " (image-data)" : " (by colour format)",
                l->yOff, l->yRow, l->uOff, l->uRow, l->vOff, l->vRow, l->uvStep, fits ? "" : ": does not fit");
      first_ = false;
    }
    if (!fits) { *err = name_ + ": a picture whose planes do not fit its buffer"; return false; }
    return true;
  }
  static std::string hex(int32_t v) { char b[16]; snprintf(b, sizeof b, "%x", (unsigned)v); return b; }

  void convert(const uint8_t* buf, const Layout& l, DecodedFrame* out) const {
    // Studio range unless the decoder says full. VP8 is BT.601; VP9 as the decoder names it, else by size as a
    // browser takes an unnamed stream.
    bool bt709;
    if (vp8_ || standard_ == 2 || standard_ == 4) bt709 = false;
    else if (standard_ == 1) bt709 = true;
    else bt709 = l.w >= 1280 || l.h >= 720;
    const YuvCoeffs c = yuvCoeffs(bt709, range_ == 1);
    out->width = (uint32_t)l.w; out->height = (uint32_t)l.h;
    out->rgba.resize((size_t)l.w * l.h * 4);
    yuv8ToRgba(c, buf + l.yOff, l.yRow, buf + l.uOff, l.uRow, buf + l.vOff, l.vRow, l.uvStep, l.w, l.h, 1, out->rgba.data());
  }

  void close() {
    if (codec_) { if (started_) AMediaCodec_stop(codec_); AMediaCodec_delete(codec_); codec_ = nullptr; }
    started_ = false; ended_ = false; first_ = true; range_ = 0; standard_ = 0;
    fmtW_ = fmtH_ = stride_ = sliceHeight_ = cropLeft_ = cropTop_ = cropW_ = cropH_ = 0; colorFormat_ = 0;
  }

  AMediaCodec* codec_ = nullptr;
  std::string name_ = "MediaCodec";
  bool started_ = false, ended_ = false, vp8_ = false, first_ = true;
  int width_ = 0, height_ = 0;        // the track's
  int32_t range_ = 0, standard_ = 0;  // MediaFormat's color-range and color-standard; 0: not named
  int fmtW_ = 0, fmtH_ = 0, stride_ = 0, sliceHeight_ = 0, cropLeft_ = 0, cropTop_ = 0, cropW_ = 0, cropH_ = 0; int32_t colorFormat_ = 0;
};

}  // namespace

std::unique_ptr<VideoDecoder> createHardwareDecoder() { return std::make_unique<MediaCodecDecoder>(); }

}  // namespace video
}  // namespace host
