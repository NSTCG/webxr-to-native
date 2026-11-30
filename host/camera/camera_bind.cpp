// __native.camera (host.json media.camera): camera capture for runtime/src/media (getUserMedia({ video }), video
// tracks, a <video> that plays one). On Android only in a build with HOST_CAMERA (host/camera.cmake); the hosts
// without a headset always carry it, with the test pattern as their only device.
//   platform                          'android' | 'pattern' | 'none'
//   permission() → 'granted' | 'denied' | 'prompt'
//   mayAsk() → bool                   'denied' on an earlier run's record alone: request() is still worth one call
//   request(cb(state))                asks where the platform asks (Android's runtime-permission dialog); cb on
//                                     the loop with 'granted' or 'denied' for this request
//   devices() → [{ deviceId, groupId, label, facingMode, sizes: [w, h, w, h, ...], maxFrameRate }]
//   open(deviceId, width, height, frameRate) → { id, deviceId, groupId, label, facingMode, width, height,
//       frameRate, muted } | 'NotReadableError: ...' (a string). The device's nearest size; an open device is shared.
//   stop(id)        the track ends (the device closes with its last live one); release(id) forgets it too
//   seq(id) → n     the newest frame's number (0: none yet)
//   frame(id, dst: Uint8Array, info: Float64Array(4)) → bool
//       copies the newest frame into dst (top-down RGBA8) when it fits; info = [seq, width, height, timeMs]
//       either way, so a caller with the wrong size of buffer comes back with the right one
//   watch(on)       'frame' events while on
//   onEvent(cb(kind, id))   'ended' | 'mute' | 'unmute' | 'frame'
//   stats() → { live, opens, dropped }
#include "js/natives.h"
#include <cstring>
#include "camera/camera.h"
#include "core/log.h"
#include "core/loop.h"
#include "js/bind.h"
#include "js/engine.h"
#ifdef __ANDROID__
#include "android/permission_ask.h"
#endif

namespace host {
namespace {
using Args = v8::FunctionCallbackInfo<v8::Value>;
using camera::Camera;
HostServices* g_svc = nullptr;
v8::Global<v8::Function> g_onEvent;
std::vector<v8::Global<v8::Function>> g_waiters;  // request() callbacks while a request is in flight
bool g_requesting = false, g_pattern = false;

#ifdef __ANDROID__
// Both are runtime permissions. On a Quest the passthrough cameras are behind HEADSET_CAMERA (Horizon OS v74+);
// android.permission.CAMERA is the phone's, and what Horizon OS checks for its other cameras.
PermissionAsk g_headset("camera", {"horizonos.permission.HEADSET_CAMERA"}, ".camera-permission-asked");
PermissionAsk g_android("camera", {"android.permission.CAMERA"}, ".camera-permission-asked");
PermissionAsk& ask() { return g_svc->formFactor == "phone" ? g_android : g_headset; }
const char* permissionState() { return g_pattern ? "granted" : ask().state(); }
bool deniedOnRecordOnly() { return !g_pattern && ask().deniedOnRecordOnly(); }
#else
const char* permissionState() { return "granted"; }  // the test pattern has none
bool deniedOnRecordOnly() { return false; }
#endif

void settle(bool ok) {
  g_requesting = false;
  HOST_LOGI("camera: permission request %s", ok ? "granted" : "not granted");
  std::vector<v8::Global<v8::Function>> waiters; waiters.swap(g_waiters);
  g_svc->engine->run([&](v8::Isolate* iso, v8::Local<v8::Context> ctx) {
    for (auto& w : waiters) { v8::Local<v8::Value> argv[1] = {bind::str(iso, ok ? "granted" : "denied")}; (void)w.Get(iso)->Call(ctx, ctx->Global(), 1, argv); }
    iso->PerformMicrotaskCheckpoint();
  });
}

void permission(const Args& a) { a.GetReturnValue().Set(bind::str(a.GetIsolate(), permissionState())); }
void mayAsk(const Args& a) { a.GetReturnValue().Set(deniedOnRecordOnly()); }
void request(const Args& a) {
  if (a.Length() < 1 || !a[0]->IsFunction()) { bind::throwType(a.GetIsolate(), "request(cb)"); return; }
  g_waiters.emplace_back(a.GetIsolate(), a[0].As<v8::Function>());
  if (g_requesting) return;
  g_requesting = true;
  g_svc->loop->post([] {  // never synchronously: the page's promise settles from the loop
#ifdef __ANDROID__
    if (!g_pattern) { ask().request([](bool ok) { settle(ok); }); return; }
#endif
    settle(true);
  });
}

std::string groupId(const std::string& label) {
  uint32_t h = 2166136261u; for (unsigned char c : label) { h ^= c; h *= 16777619u; }
  char b[16]; snprintf(b, sizeof b, "%08x", h); return b;
}
void devices(const Args& a) {
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  v8::Local<v8::Array> arr = v8::Array::New(iso);
  uint32_t n = 0;
  for (const camera::DeviceInfo& d : Camera::get().devices()) {
    v8::Local<v8::Object> o = v8::Object::New(iso);
    bind::setStr(ctx, o, "deviceId", d.id); bind::setStr(ctx, o, "groupId", groupId(d.label)); bind::setStr(ctx, o, "label", d.label); bind::setStr(ctx, o, "facingMode", d.facing);
    v8::Local<v8::Array> sizes = v8::Array::New(iso, (int)d.sizes.size() * 2);
    for (size_t i = 0; i < d.sizes.size(); i++) {
      sizes->Set(ctx, (uint32_t)i * 2, v8::Integer::New(iso, d.sizes[i].w)).Check(); sizes->Set(ctx, (uint32_t)i * 2 + 1, v8::Integer::New(iso, d.sizes[i].h)).Check();
    }
    bind::set(ctx, o, "sizes", sizes); bind::setNum(ctx, o, "maxFrameRate", d.maxFps);
    arr->Set(ctx, n++, o).Check();
  }
  a.GetReturnValue().Set(arr);
}
void open(const Args& a) {
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  if (strcmp(permissionState(), "granted") != 0) { a.GetReturnValue().Set(bind::str(iso, "NotAllowedError: the camera permission is not granted")); return; }
  camera::Format want; want.width = bind::i32(a, 1); want.height = bind::i32(a, 2); want.fps = bind::i32(a, 3);
  camera::TrackInfo t; std::string err;
  if (!Camera::get().open(bind::string(a, 0), want, &t, &err)) { a.GetReturnValue().Set(bind::str(iso, err)); return; }
  v8::Local<v8::Object> o = v8::Object::New(iso);
  bind::setNum(ctx, o, "id", t.id); bind::setStr(ctx, o, "deviceId", t.deviceId); bind::setStr(ctx, o, "groupId", groupId(t.label)); bind::setStr(ctx, o, "label", t.label);
  bind::setStr(ctx, o, "facingMode", t.facing); bind::setNum(ctx, o, "width", t.format.width); bind::setNum(ctx, o, "height", t.format.height);
  bind::setNum(ctx, o, "frameRate", t.format.fps); bind::setBool(ctx, o, "muted", t.muted);
  a.GetReturnValue().Set(o);
}
void stop(const Args& a) { Camera::get().stop(bind::u32(a, 0)); }
void release(const Args& a) { Camera::get().release(bind::u32(a, 0)); }
void seq(const Args& a) { a.GetReturnValue().Set(Camera::get().seq(bind::u32(a, 0))); }
void frame(const Args& a) {
  if (a.Length() < 3) { bind::throwType(a.GetIsolate(), "frame(id, dst, info)"); return; }
  const bind::Bytes dst = bind::bytes(a[1]), info = bind::bytes(a[2]);
  camera::FrameInfo f;
  const bool ok = Camera::get().frame(bind::u32(a, 0), dst.ok ? dst.data : nullptr, dst.ok ? dst.len : 0, &f);
  if (info.ok && info.len >= 4 * sizeof(double)) {
    const double v[4] = {(double)f.seq, (double)f.width, (double)f.height, f.timeMs};
    memcpy(info.data, v, sizeof v);
  }
  a.GetReturnValue().Set(ok);
}
void watch(const Args& a) { Camera::get().watch(bind::boolean(a, 0)); }
void onEvent(const Args& a) { if (a.Length() > 0 && a[0]->IsFunction()) g_onEvent.Reset(a.GetIsolate(), a[0].As<v8::Function>()); else g_onEvent.Reset(); }
void stats(const Args& a) {
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext(); Camera& c = Camera::get();
  v8::Local<v8::Object> o = v8::Object::New(iso);
  bind::setNum(ctx, o, "live", c.live()); bind::setNum(ctx, o, "opens", c.opens()); bind::setNum(ctx, o, "dropped", c.dropped());
  a.GetReturnValue().Set(o);
}
}  // namespace

void cameraPause() { if (g_svc) camera::Camera::get().pause(); }
void cameraResume() { if (g_svc) camera::Camera::get().resume(); }

void installCamera(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc) {
  g_svc = &svc;
  g_pattern = svc.config && svc.config->at("debug").bo("cameraPattern", false);
#ifdef __ANDROID__
  g_headset.init(&svc); g_android.init(&svc);
  camera::platformHeadset(svc.formFactor != "phone");
#endif
  Camera& cam = Camera::get();
  cam.init(svc.loop, g_pattern);
  if (g_pattern) HOST_LOGW("camera: debug.cameraPattern: a test pattern in place of the cameras");
  cam.onEvent = [](const char* kind, uint32_t id) {
    if (g_onEvent.IsEmpty()) return;
    g_svc->engine->run([&](v8::Isolate* iso, v8::Local<v8::Context> c) {
      v8::Local<v8::Value> argv[2] = {bind::str(iso, kind), v8::Number::New(iso, id)};
      (void)g_onEvent.Get(iso)->Call(c, c->Global(), 2, argv);
      iso->PerformMicrotaskCheckpoint();
    });
  };
  v8::Local<v8::Object> o = bind::obj(ctx, native, "camera");
  bind::setStr(ctx, o, "platform", cam.platform());
  bind::fn(ctx, o, "permission", permission); bind::fn(ctx, o, "mayAsk", mayAsk); bind::fn(ctx, o, "request", request); bind::fn(ctx, o, "devices", devices);
  bind::fn(ctx, o, "open", open); bind::fn(ctx, o, "stop", stop); bind::fn(ctx, o, "release", release);
  bind::fn(ctx, o, "seq", seq); bind::fn(ctx, o, "frame", frame); bind::fn(ctx, o, "watch", watch);
  bind::fn(ctx, o, "onEvent", onEvent); bind::fn(ctx, o, "stats", stats);
  HOST_LOGI("media: camera capture (%s), permission %s", cam.platform(), permissionState());
}

}  // namespace host
