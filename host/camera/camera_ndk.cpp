// The Android camera source (camera.h): the NDK camera API (the APK has no Java) with an AImageReader that takes
// YUV_420_888 images, converted to RGBA on the reader's callback thread (yuv.h).
//
// On a Quest the cameras a page gets are the passthrough cameras (Meta's Passthrough Camera API, Horizon OS v74+,
// Quest 3 and 3S). They are ordinary Camera2 devices that Horizon OS marks with two vendor tags, read here by
// their numbers as the NDK has no lookup by name:
//   com.meta.extra_metadata.camera_source  0x80004d00   0: a passthrough RGB camera
//   com.meta.extra_metadata.position       0x80004d01   0: the left one, 1: the right one (as the wearer sees)
// On a headset only those are listed, the left one first: Horizon OS shows them once HEADSET_CAMERA is granted, and
// its other camera (the avatar's, "facing front") is behind android.permission.CAMERA, which this host never asks
// for. A device's label is the one Chromium gives a Camera2 device ("camera2 <id>, facing back"), which pages match
// on, with the eye added.
#include "camera/camera.h"
#include <algorithm>
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCameraMetadataTags.h>
#include <camera/NdkCaptureRequest.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include "camera/yuv.h"
#include "core/log.h"
#include "core/loop.h"

namespace host {
namespace camera {
namespace {

constexpr uint32_t kMetaCameraSource = 0x80004d00u, kMetaPosition = 0x80004d01u;
bool g_headset = true;  // platformHeadset

bool tagInt(const ACameraMetadata* m, uint32_t tag, int64_t* out) {
  ACameraMetadata_const_entry e{};
  if (ACameraMetadata_getConstEntry(m, tag, &e) != ACAMERA_OK || e.count < 1) return false;
  switch (e.type) {
    case ACAMERA_TYPE_BYTE: *out = e.data.u8[0]; return true;
    case ACAMERA_TYPE_INT32: *out = e.data.i32[0]; return true;
    case ACAMERA_TYPE_INT64: *out = e.data.i64[0]; return true;
    default: return false;
  }
}

std::string describe(const DeviceInfo& d) {
  std::string s;
  for (const Size& z : d.sizes) { if (!s.empty()) s += ' '; s += std::to_string(z.w) + 'x' + std::to_string(z.h); }
  s += "; fps";
  for (auto& r : d.fpsRanges) s += ' ' + std::to_string(r.first) + '-' + std::to_string(r.second);
  return s;
}

// What the characteristics say of one camera. passthrough / position: the vendor tags (-1: absent).
struct Found { DeviceInfo d; int source = -1, position = -1; };
bool readCamera(ACameraManager* mgr, const char* id, Found* out) {
  ACameraMetadata* meta = nullptr;
  if (ACameraManager_getCameraCharacteristics(mgr, id, &meta) != ACAMERA_OK || !meta) return false;
  Found f; f.d.id = id;
  int64_t v = 0;
  const char* facing = "external";
  if (tagInt(meta, ACAMERA_LENS_FACING, &v)) {
    if (v == ACAMERA_LENS_FACING_FRONT) { f.d.facing = "user"; facing = "front"; }
    else if (v == ACAMERA_LENS_FACING_BACK) { f.d.facing = "environment"; facing = "back"; }
  }
  if (tagInt(meta, kMetaCameraSource, &v)) f.source = (int)v;
  if (tagInt(meta, kMetaPosition, &v)) f.position = (int)v;
  ACameraMetadata_const_entry e{};
  if (ACameraMetadata_getConstEntry(meta, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &e) == ACAMERA_OK) {
    for (uint32_t i = 0; i + 3 < e.count; i += 4) {  // format, width, height, input?
      if (e.data.i32[i] != AIMAGE_FORMAT_YUV_420_888 || e.data.i32[i + 3] != ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT) continue;
      const Size s{e.data.i32[i + 1], e.data.i32[i + 2]};
      if (s.w <= 0 || s.h <= 0) continue;
      bool have = false; for (const Size& z : f.d.sizes) if (z.w == s.w && z.h == s.h) have = true;
      if (!have) f.d.sizes.push_back(s);
    }
  }
  std::sort(f.d.sizes.begin(), f.d.sizes.end(), [](const Size& a, const Size& b) { return a.w * a.h != b.w * b.h ? a.w * a.h < b.w * b.h : a.w < b.w; });
  f.d.maxFps = 0;
  if (ACameraMetadata_getConstEntry(meta, ACAMERA_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, &e) == ACAMERA_OK) {
    for (uint32_t i = 0; i + 1 < e.count; i += 2) {
      f.d.fpsRanges.emplace_back(e.data.i32[i], e.data.i32[i + 1]);
      if (e.data.i32[i + 1] > f.d.maxFps) f.d.maxFps = e.data.i32[i + 1];
    }
  }
  if (f.d.maxFps <= 0) f.d.maxFps = 30;
  f.d.label = std::string("camera2 ") + id + ", facing " + facing;
  if (f.source == 0 && f.position == 0) f.d.label += " (left)";
  else if (f.source == 0 && f.position == 1) f.d.label += " (right)";
  ACameraMetadata_free(meta);
  *out = std::move(f);
  return true;
}

const char* statusText(camera_status_t s) {
  switch (s) {
    case ACAMERA_ERROR_PERMISSION_DENIED: return "permission denied";
    case ACAMERA_ERROR_CAMERA_IN_USE: return "the camera is in use";
    case ACAMERA_ERROR_MAX_CAMERA_IN_USE: return "too many cameras are open";
    case ACAMERA_ERROR_CAMERA_DISABLED: return "the camera is disabled by policy";
    case ACAMERA_ERROR_CAMERA_DISCONNECTED: return "the camera is disconnected";
    case ACAMERA_ERROR_CAMERA_DEVICE: return "a fatal camera device error";
    case ACAMERA_ERROR_CAMERA_SERVICE: return "a fatal camera service error";
    case ACAMERA_ERROR_INVALID_PARAMETER: return "an invalid parameter";
    default: return "an error";
  }
}

class NdkSource : public Source {
 public:
  ~NdkSource() override { close(); }
  bool open(const DeviceInfo& dev, const Format& want, Format* actual, std::string* err) override;
  void close() override;

 private:
  static void onDisconnected(void* ctx, ACameraDevice*) { HOST_LOGW("camera: device disconnected"); ((NdkSource*)ctx)->failed.store(true); }
  static void onError(void* ctx, ACameraDevice*, int error) { HOST_LOGW("camera: device error %d", error); ((NdkSource*)ctx)->failed.store(true); }
  static void onSession(void*, ACameraCaptureSession*) {}
  static void onImage(void* ctx, AImageReader* reader);
  void deliver(AImage* img);
  bool fail(std::string* err, const char* what, int code) {
    *err = std::string("NotReadableError: ") + what + " (" + std::to_string(code) + ")";
    close(); return false;
  }

  ACameraManager* mgr_ = nullptr; ACameraDevice* dev_ = nullptr; AImageReader* reader_ = nullptr;
  ACaptureSessionOutputContainer* outputs_ = nullptr; ACaptureSessionOutput* output_ = nullptr; ACameraOutputTarget* target_ = nullptr;
  ACaptureRequest* request_ = nullptr; ACameraCaptureSession* session_ = nullptr;
  ACameraDevice_StateCallbacks devCb_{}; ACameraCaptureSession_stateCallbacks sessCb_{}; AImageReader_ImageListener listener_{};
  std::mutex mu_;        // the image callback against close()
  bool closing_ = false, first_ = true;
  RateLimit limit_;      // a device that only runs faster than asked: its extra images are passed over
};

bool NdkSource::open(const DeviceInfo& dev, const Format& want, Format* actual, std::string* err) {
  close();
  { std::lock_guard<std::mutex> g(mu_); closing_ = false; first_ = true; }
  failed.store(false);
  mgr_ = ACameraManager_create();
  if (!mgr_) { *err = "NotReadableError: no camera service"; return false; }
  devCb_.context = this; devCb_.onDisconnected = onDisconnected; devCb_.onError = onError;
  camera_status_t st = ACameraManager_openCamera(mgr_, dev.id.c_str(), &devCb_, &dev_);
  if (st != ACAMERA_OK || !dev_) {
    dev_ = nullptr;
    *err = std::string(st == ACAMERA_ERROR_PERMISSION_DENIED ? "NotAllowedError: " : "NotReadableError: ") + "the camera could not be opened: " + statusText(st) + " (" + std::to_string((int)st) + ")";
    close(); return false;
  }
  const Size size = nearestSize(dev.sizes, want.width > 0 ? want.width : 640, want.height > 0 ? want.height : 480);
  if (size.w <= 0) { *err = "NotReadableError: the camera lists no YUV output size"; close(); return false; }

  // The frame rate: the narrowest range that reaches what is asked (30 by default), else the fastest there is.
  const int wantFps = want.fps > 0 ? want.fps : 30;
  std::pair<int, int> range{0, 0};
  for (auto& r : dev.fpsRanges) {
    const bool reaches = r.second >= wantFps, bestReaches = range.second >= wantFps;
    if (range.second == 0) range = r;
    else if (reaches && (!bestReaches || r.second < range.second || (r.second == range.second && r.first > range.first))) range = r;
    else if (!reaches && !bestReaches && r.second > range.second) range = r;
  }
  const int fps = range.second > 0 && range.second < wantFps ? range.second : wantFps;
  // A device that only runs faster delivers more than asked: the extra images are passed over (deliver), so that
  // what the page gets is the rate its track reports.
  limit_.set(range.second > fps ? fps : 0);

  media_status_t ms = AImageReader_new(size.w, size.h, AIMAGE_FORMAT_YUV_420_888, 3, &reader_);
  if (ms != AMEDIA_OK || !reader_) { reader_ = nullptr; return fail(err, "no image reader", (int)ms); }
  listener_.context = this; listener_.onImageAvailable = onImage;
  AImageReader_setImageListener(reader_, &listener_);
  ANativeWindow* window = nullptr;  // the reader's own: not released here
  ms = AImageReader_getWindow(reader_, &window);
  if (ms != AMEDIA_OK || !window) return fail(err, "the image reader has no window", (int)ms);

  if ((st = ACaptureSessionOutputContainer_create(&outputs_)) != ACAMERA_OK) return fail(err, "no output container", (int)st);
  if ((st = ACaptureSessionOutput_create(window, &output_)) != ACAMERA_OK) return fail(err, "no session output", (int)st);
  ACaptureSessionOutputContainer_add(outputs_, output_);
  if ((st = ACameraOutputTarget_create(window, &target_)) != ACAMERA_OK) return fail(err, "no output target", (int)st);
  if ((st = ACameraDevice_createCaptureRequest(dev_, TEMPLATE_PREVIEW, &request_)) != ACAMERA_OK) return fail(err, "no capture request", (int)st);
  ACaptureRequest_addTarget(request_, target_);
  if (range.second > 0) {
    const int32_t r[2] = {range.first, range.second};
    ACaptureRequest_setEntry_i32(request_, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, r);
  }
  sessCb_.context = this; sessCb_.onClosed = onSession; sessCb_.onReady = onSession; sessCb_.onActive = onSession;
  if ((st = ACameraDevice_createCaptureSession(dev_, outputs_, &sessCb_, &session_)) != ACAMERA_OK) { session_ = nullptr; return fail(err, "the capture session was refused", (int)st); }
  if ((st = ACameraCaptureSession_setRepeatingRequest(session_, nullptr, 1, &request_, nullptr)) != ACAMERA_OK) return fail(err, "the capture did not start", (int)st);
  actual->width = size.w; actual->height = size.h; actual->fps = fps;
  HOST_LOGI("camera: %s capturing %dx%d YUV_420_888, fps range %d-%d, delivering %d", dev.id.c_str(), size.w, size.h, range.first, range.second, fps);
  return true;
}

void NdkSource::close() {
  { std::lock_guard<std::mutex> g(mu_); closing_ = true; }
  if (reader_) AImageReader_setImageListener(reader_, nullptr);
  if (session_) { ACameraCaptureSession_stopRepeating(session_); ACameraCaptureSession_close(session_); session_ = nullptr; }
  if (dev_) { ACameraDevice_close(dev_); dev_ = nullptr; }
  if (request_) { ACaptureRequest_free(request_); request_ = nullptr; }
  if (target_) { ACameraOutputTarget_free(target_); target_ = nullptr; }
  if (output_) { ACaptureSessionOutput_free(output_); output_ = nullptr; }
  if (outputs_) { ACaptureSessionOutputContainer_free(outputs_); outputs_ = nullptr; }
  if (reader_) { AImageReader_delete(reader_); reader_ = nullptr; }
  if (mgr_) { ACameraManager_delete(mgr_); mgr_ = nullptr; }
}

void NdkSource::onImage(void* ctx, AImageReader* reader) {
  NdkSource* s = (NdkSource*)ctx;
  AImage* img = nullptr;
  if (AImageReader_acquireLatestImage(reader, &img) != AMEDIA_OK || !img) return;
  {
    std::lock_guard<std::mutex> g(s->mu_);
    if (!s->closing_) s->deliver(img);
  }
  AImage_delete(img);
}

void NdkSource::deliver(AImage* img) {
  int64_t ts = 0; AImage_getTimestamp(img, &ts);
  if (!limit_.take(ts)) { dropped.fetch_add(1, std::memory_order_relaxed); return; }
  int32_t w = 0, h = 0, yStride = 0, uvStride = 0, uvStep = 0; int yLen = 0, uLen = 0, vLen = 0;
  uint8_t *y = nullptr, *u = nullptr, *v = nullptr;
  if (AImage_getWidth(img, &w) != AMEDIA_OK || AImage_getHeight(img, &h) != AMEDIA_OK || w <= 0 || h <= 0) return;
  if (AImage_getPlaneData(img, 0, &y, &yLen) != AMEDIA_OK || AImage_getPlaneData(img, 1, &u, &uLen) != AMEDIA_OK || AImage_getPlaneData(img, 2, &v, &vLen) != AMEDIA_OK) return;
  AImage_getPlaneRowStride(img, 0, &yStride); AImage_getPlaneRowStride(img, 1, &uvStride); AImage_getPlanePixelStride(img, 1, &uvStep);
  // The planes must hold what the conversion reads: the last row's last sample.
  const int cw = (w + 1) / 2, ch = (h + 1) / 2;
  const int64_t yNeed = (int64_t)yStride * (h - 1) + w, uvNeed = (int64_t)uvStride * (ch - 1) + (int64_t)(cw - 1) * uvStep + 1;
  if (!y || !u || !v || uvStep < 1 || yLen < yNeed || uLen < uvNeed || vLen < uvNeed) {
    if (first_) HOST_LOGW("camera: an image the conversion cannot read (%dx%d, strides %d/%d, chroma step %d, planes %d/%d/%d bytes)", w, h, yStride, uvStride, uvStep, yLen, uLen, vLen);
    first_ = false; return;
  }
  if (first_) { first_ = false; HOST_LOGI("camera: first image %dx%d, row strides %d/%d, chroma step %d, timestamp %lld ns", w, h, yStride, uvStride, uvStep, (long long)ts); }
  yuv420ToRgba(y, yStride, u, v, uvStride, uvStep, w, h, frames.begin(w, h));
  frames.publish(loop ? loop->now() : 0);
  if (onFrame) onFrame();
}

}  // namespace

const char* platformName() { return "android"; }
void platformHeadset(bool on) { g_headset = on; }

std::vector<DeviceInfo> platformDevices() {
  std::vector<DeviceInfo> out;
  ACameraManager* mgr = ACameraManager_create();
  if (!mgr) return out;
  ACameraIdList* ids = nullptr;
  const camera_status_t st = ACameraManager_getCameraIdList(mgr, &ids);
  if (st != ACAMERA_OK || !ids) { HOST_LOGW("camera: no camera list (%d)", (int)st); ACameraManager_delete(mgr); return out; }
  std::vector<Found> all; bool anyPassthrough = false;
  for (int i = 0; i < ids->numCameras; i++) {
    Found f;
    if (!readCamera(mgr, ids->cameraIds[i], &f)) { HOST_LOGW("camera: %s has no readable characteristics", ids->cameraIds[i]); continue; }
    if (f.source == 0) anyPassthrough = true;
    all.push_back(std::move(f));
  }
  static size_t logged = (size_t)-1;  // the list once, and again when its length changes (the permission's grant)
  if (logged != all.size()) {
    logged = all.size();
    HOST_LOGI("camera: %zu device(s)%s", all.size(), anyPassthrough ? ", passthrough cameras among them" : "");
    for (const Found& f : all) HOST_LOGI("camera:   %s  source %d position %d  %s", f.d.label.c_str(), f.source, f.position, describe(f.d).c_str());
  }
  // A headset's page gets its passthrough cameras, the left one first; anything else there (an avatar camera) is not one.
  if (anyPassthrough || g_headset) {
    all.erase(std::remove_if(all.begin(), all.end(), [](const Found& f) { return f.source != 0; }), all.end());
    std::stable_sort(all.begin(), all.end(), [](const Found& a, const Found& b) { return (a.position < 0 ? 99 : a.position) < (b.position < 0 ? 99 : b.position); });
  }
  for (Found& f : all) if (!f.d.sizes.empty()) out.push_back(std::move(f.d));
  ACameraManager_deleteCameraIdList(ids);
  ACameraManager_delete(mgr);
  return out;
}

std::unique_ptr<Source> platformSource() { return std::unique_ptr<Source>(new NdkSource()); }

}  // namespace camera
}  // namespace host
