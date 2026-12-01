// The platform's hardware video decoder on Android (a Quest's Snapdragon decodes VP9 and VP8), through the NDK's
// MediaCodec. The decoder renders into an image reader's surface, and each picture is read back as YUV_420_888,
// the layout the camera's images come in (camera/camera_ndk.cpp), and converted to RGBA with the same kind of
// NEON loop (video/yuv.h): no guessing at a vendor's buffer format. The pixels still cross the CPU once, since
// what the page does with a frame is upload it; the decode itself, the costly part, is the chip's.
//
// Used only when the platform's decoder for the codec is a hardware one: Android's own software decoders are libvpx
// behind a process boundary, and the libvpx built in (video/decode.cpp) does that with less in the way. The player
// falls back to it as well when this decoder fails, at open or later (a codec the system took back while the app
// was in the background).
#include "video/decode.h"
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include "core/log.h"
#include "video/yuv.h"

namespace host {
namespace video {
namespace {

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
    media_status_t ms = AImageReader_new((int32_t)f.width, (int32_t)f.height, AIMAGE_FORMAT_YUV_420_888, 3, &reader_);
    if (ms != AMEDIA_OK || !reader_) { reader_ = nullptr; *err = "no image reader (" + std::to_string((int)ms) + ")"; close(); return false; }
    listener_.context = this; listener_.onImageAvailable = onImage;
    AImageReader_setImageListener(reader_, &listener_);
    ANativeWindow* window = nullptr;  // the reader's own: not released here
    ms = AImageReader_getWindow(reader_, &window);
    if (ms != AMEDIA_OK || !window) { *err = "the image reader has no window (" + std::to_string((int)ms) + ")"; close(); return false; }

    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, (int32_t)f.width);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)f.height);
    if (f.maxPacket) AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, (int32_t)f.maxPacket);
    AMediaFormat_setInt32(fmt, "priority", 0);  // realtime
    ms = AMediaCodec_configure(codec_, fmt, window, nullptr, 0);
    AMediaFormat_delete(fmt);
    if (ms != AMEDIA_OK) { *err = name_ + " would not configure for " + std::to_string(f.width) + "x" + std::to_string(f.height) + " (" + std::to_string((int)ms) + ")"; close(); return false; }
    ms = AMediaCodec_start(codec_);
    if (ms != AMEDIA_OK) { *err = name_ + " would not start (" + std::to_string((int)ms) + ")"; close(); return false; }
    started_ = true; vp8_ = f.codec == "V_VP8"; width_ = f.width; height_ = f.height;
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
    if (!want(info.presentationTimeUs)) { AMediaCodec_releaseOutputBuffer(codec_, (size_t)i, false); return Pull::Frame; }

    // Rendered into the reader, then read from it: one picture at a time, so the image that arrives is this one.
    drain();
    const media_status_t ms = AMediaCodec_releaseOutputBuffer(codec_, (size_t)i, true);
    if (ms != AMEDIA_OK) { *err = name_ + ": the picture was not rendered (" + std::to_string((int)ms) + ")"; return Pull::Error; }
    {
      std::unique_lock<std::mutex> lk(mu_);
      if (!cv_.wait_for(lk, std::chrono::milliseconds(500), [&] { return available_ > 0; })) { *err = name_ + ": no image arrived from the decoder"; return Pull::Error; }
      available_--;
    }
    AImage* img = nullptr;
    if (AImageReader_acquireNextImage(reader_, &img) != AMEDIA_OK || !img) { *err = name_ + ": the decoder's image could not be read"; return Pull::Error; }
    const bool ok = convert(img, out, err);
    AImage_delete(img);
    if (!ok) return Pull::Error;
    *has = true;
    return Pull::Frame;
  }

  void flush() override {
    if (!started_) return;
    AMediaCodec_flush(codec_);
    ended_ = false;
    drain();
  }

 private:
  static void onImage(void* ctx, AImageReader*) {
    auto* d = (MediaCodecDecoder*)ctx;
    { std::lock_guard<std::mutex> g(d->mu_); d->available_++; }
    d->cv_.notify_all();
  }
  // Images still in the reader (a picture rendered before a flush) are let go of.
  void drain() {
    AImage* img = nullptr;
    while (reader_ && AImageReader_acquireNextImage(reader_, &img) == AMEDIA_OK && img) { AImage_delete(img); img = nullptr; }
    std::lock_guard<std::mutex> g(mu_); available_ = 0;
  }
  // What the decoder says of its pictures: the range and the matrix, where the stream names them.
  void readFormat() {
    AMediaFormat* f = AMediaCodec_getOutputFormat(codec_);
    if (!f) return;
    int32_t v = 0;
    if (AMediaFormat_getInt32(f, "color-range", &v)) range_ = v;        // 1 full, 2 limited
    if (AMediaFormat_getInt32(f, "color-standard", &v)) standard_ = v;  // 1 BT.709, 2 and 4 BT.601, 6 BT.2020
    int32_t w = 0, h = 0, fmt = 0;
    AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &w); AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &h); AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, &fmt);
    HOST_LOGI("video: %s output %dx%d, colour format 0x%x, range %d, standard %d", name_.c_str(), w, h, fmt, range_, standard_);
    AMediaFormat_delete(f);
  }

  bool convert(AImage* img, DecodedFrame* out, std::string* err) {
    int32_t w = 0, h = 0, yStride = 0, uStride = 0, vStride = 0, uvStep = 0, vStep = 0; int yLen = 0, uLen = 0, vLen = 0;
    uint8_t *y = nullptr, *u = nullptr, *v = nullptr;
    if (AImage_getWidth(img, &w) != AMEDIA_OK || AImage_getHeight(img, &h) != AMEDIA_OK || w <= 0 || h <= 0) { *err = name_ + ": an image without a size"; return false; }
    if (AImage_getPlaneData(img, 0, &y, &yLen) != AMEDIA_OK || AImage_getPlaneData(img, 1, &u, &uLen) != AMEDIA_OK || AImage_getPlaneData(img, 2, &v, &vLen) != AMEDIA_OK) { *err = name_ + ": an image without planes"; return false; }
    AImage_getPlaneRowStride(img, 0, &yStride); AImage_getPlaneRowStride(img, 1, &uStride); AImage_getPlaneRowStride(img, 2, &vStride);
    AImage_getPlanePixelStride(img, 1, &uvStep); AImage_getPlanePixelStride(img, 2, &vStep);
    // The picture inside the buffer: a decoder's buffer is its coded size (1920x1088 for 1080 rows). The corner is
    // taken at an even pixel, where a chroma sample starts.
    AImageCropRect crop{};
    int left = 0, top = 0, cw = w, ch = h;
    if (AImage_getCropRect(img, &crop) == AMEDIA_OK && crop.right > crop.left && crop.bottom > crop.top && crop.left >= 0 && crop.top >= 0 && crop.right <= w && crop.bottom <= h) {
      left = crop.left & ~1; top = crop.top & ~1; cw = crop.right - left; ch = crop.bottom - top;
    }
    // The planes must hold what the conversion reads: the last row's last sample.
    const int ccw = (cw + 1) / 2, cch = (ch + 1) / 2;
    const int64_t yNeed = (int64_t)yStride * (top + ch - 1) + left + cw;
    const int64_t uNeed = (int64_t)uStride * (top / 2 + cch - 1) + (int64_t)(left / 2 + ccw - 1) * uvStep + 1, vNeed = (int64_t)vStride * (top / 2 + cch - 1) + (int64_t)(left / 2 + ccw - 1) * uvStep + 1;
    if (!y || !u || !v || uvStep < 1 || vStep != uvStep || yLen < yNeed || uLen < uNeed || vLen < vNeed) {
      *err = name_ + ": an image the conversion cannot read (" + std::to_string(w) + "x" + std::to_string(h) + ", strides " + std::to_string(yStride) + "/" + std::to_string(uStride) +
             ", chroma step " + std::to_string(uvStep) + ", planes " + std::to_string(yLen) + "/" + std::to_string(uLen) + "/" + std::to_string(vLen) + " bytes)";
      return false;
    }
    if (first_) {
      first_ = false; int64_t ts = 0; AImage_getTimestamp(img, &ts);
      HOST_LOGI("video: %s first image %dx%d (picture %dx%d at %d,%d), row strides %d/%d, chroma step %d, timestamp %lld ns", name_.c_str(), w, h, cw, ch, left, top, yStride, uStride, uvStep, (long long)ts);
    }
    // Studio range unless the decoder says full. VP8 is BT.601; VP9 as the decoder names it, else by size as a
    // browser takes an unnamed stream.
    bool bt709;
    if (vp8_ || standard_ == 2 || standard_ == 4) bt709 = false;
    else if (standard_ == 1) bt709 = true;
    else bt709 = cw >= 1280 || ch >= 720;
    const YuvCoeffs c = yuvCoeffs(bt709, range_ == 1);
    out->width = (uint32_t)cw; out->height = (uint32_t)ch;
    out->rgba.resize((size_t)cw * ch * 4);
    yuv8ToRgba(c, y + (ptrdiff_t)top * yStride + left, yStride, u + (ptrdiff_t)(top / 2) * uStride + (ptrdiff_t)(left / 2) * uvStep, uStride,
               v + (ptrdiff_t)(top / 2) * vStride + (ptrdiff_t)(left / 2) * uvStep, vStride, uvStep, cw, ch, 1, out->rgba.data());
    return true;
  }

  void close() {
    if (reader_) AImageReader_setImageListener(reader_, nullptr);
    if (codec_) { if (started_) AMediaCodec_stop(codec_); AMediaCodec_delete(codec_); codec_ = nullptr; }
    if (reader_) { AImageReader_delete(reader_); reader_ = nullptr; }
    started_ = false; ended_ = false; first_ = true; range_ = 0; standard_ = 0;
    std::lock_guard<std::mutex> g(mu_); available_ = 0;
  }

  AMediaCodec* codec_ = nullptr; AImageReader* reader_ = nullptr; AImageReader_ImageListener listener_{};
  std::string name_ = "MediaCodec";
  bool started_ = false, ended_ = false, vp8_ = false, first_ = true;
  uint32_t width_ = 0, height_ = 0;
  int32_t range_ = 0, standard_ = 0;  // MediaFormat's color-range and color-standard; 0: not named
  std::mutex mu_; std::condition_variable cv_; int available_ = 0;  // images waiting in the reader
};

}  // namespace

std::unique_ptr<VideoDecoder> createHardwareDecoder() { return std::make_unique<MediaCodecDecoder>(); }

}  // namespace video
}  // namespace host
