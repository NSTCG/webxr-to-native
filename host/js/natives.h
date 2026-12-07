#pragma once
// Everything the native side hands JS. HostServices is the bag of host objects
// the bindings reach; each install* owns one namespace of __native.
#include <functional>
#include <string>
#include <v8.h>
#include "core/json.h"
#include "core/loop.h"
#include "net/assets.h"
#include "net/http.h"
#include "store/local_storage.h"

namespace host {

class Egl; class OpenXrDevice; class Engine; class Host; class CodeCache;

struct HostServices {
  Loop* loop = nullptr; Assets* assets = nullptr; Http* http = nullptr; LocalStorage* store = nullptr;
  Egl* egl = nullptr; OpenXrDevice* xr = nullptr; Engine* engine = nullptr; Host* host = nullptr;
  CodeCache* codeCache = nullptr;  // V8 code caches for the page's modules (js/code_cache.h); null: none
  const Json* config = nullptr; std::string filesDir, packageName, systemName;
  void* javaVm = nullptr; void* activity = nullptr;  // JavaVM*, jobject (the NativeActivity) for SDKs that need them
  // XR control implemented by Host (begins/ends the session loop).
  std::function<bool(const Json& opts, Json& out)> xrBegin; std::function<void()> xrEnd;
  std::function<void()> requestExit;
  // The headset's scene permission (USE_SCENE: planes, meshes, hit-test, environment depth), asked before an
  // immersive session that wants any of them (webxr/index.js) so its dialog shows while nothing is drawn over it.
  // scenePermission: "granted" | "denied" | "prompt"; unset on hosts without one (always granted there).
  // requestScenePermission(done): through the app's one permission queue; done(granted) on the loop.
  std::function<std::string()> scenePermission; std::function<void(std::function<void(bool)>)> requestScenePermission;
  // What the page is told it runs on (WP-20): "quest" (the headset, and the emulated-headset window hosts, which pass
  // for one) or "phone". pageInput: __native.input exists (js/dom_input.h); flatScaled: the window host scales the
  // page's main canvas into the window when their sizes differ.
  std::string formFactor = "quest"; bool pageInput = false, flatScaled = false;
  // Android: is the activity resumed (between APP_CMD_RESUME and APP_CMD_PAUSE)? A system dialog over the app, a
  // permission request's, pauses it (android/permission_ask.h). Null on the hosts without an activity.
  const bool* appResumed = nullptr;
  // How many times the activity has been paused. A permission activity Android starts and finishes at once (a
  // permission refused for good) pauses the app for 50 ms, between two of the asker's looks at appResumed.
  const uint32_t* appPauses = nullptr;
};

// Creates __native with loop/assets/net/store/clone/log/config/info and returns it.
v8::Local<v8::Object> installNativeCore(v8::Local<v8::Context> ctx, HostServices& svc);
// __native.randomFill (crypto.getRandomValues over the OS CSPRNG, core/random.h): the page's, also bound on every
// worker's __native (js/worker.cpp). __native.clone is js/clone.h's.
void nativeRandomFill(const v8::FunctionCallbackInfo<v8::Value>& a);
// The frame callback registered by the prelude (if any); Host calls these per frame.
void nativeFlatFrame(v8::Isolate* iso, v8::Local<v8::Context> ctx, double timeMs);

// Owned by other files (WP-04/05/07a/08/06); stubs until their WP lands.
void installWebGL(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
void installImages(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
void installAudio(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
void installXr(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
void shutdownWorkers();  // stop and join every worker (before the host isolate is destroyed)
void installWorkers(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
void installPlatform(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
// __native.rtc: WebSocket + WebRTC data channels (rtc/rtc_bind.cpp, WP-21); nothing in a build without HOST_WEBRTC.
void installRtc(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
// __native.steam (host/steam/steam_bind.cpp): Steamworks through the game's libsteam_api.so, for host.json steam.appId.
void installSteam(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
// __native.media: microphone capture (media/media_bind.cpp, WP-25), only in a build with HOST_MICROPHONE (host.json
// media.microphone); installed before installAudio, which then binds __native.audio.setInput to its tracks.
void installMedia(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
namespace audio { struct LiveInput; }
// The audio binding's source of capture tracks (id -> a LiveInput with one reference for the caller, or null).
void setAudioLiveInputs(audio::LiveInput* (*resolve)(uint32_t trackId));
// Remote audio tracks (rtc/rtc_bind.cpp in a build with WebRTC media: network.webrtc and media.microphone) take
// track ids from kRemoteTrackBase up; the media binding's resolver passes those to the rtc binding's.
constexpr uint32_t kRemoteTrackBase = 0x40000000u;
void setRtcLiveInputs(audio::LiveInput* (*resolve)(uint32_t trackId));
// A capture track's input, with one reference for the caller (null if unknown or ended), for what the rtc binding
// sends. Host thread only. media/media_bind.cpp, so only in a build with the microphone.
audio::LiveInput* captureInput(uint32_t trackId);
// __native.camera: camera capture (camera/camera_bind.cpp), for host.json media.camera: on Android only in a build
// with HOST_CAMERA, on the hosts without a headset always (the test pattern, debug.cameraPattern).
void installCamera(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
// The app left the foreground / came back: the cameras close and open again (no-ops before installCamera).
void cameraPause(); void cameraResume();
// __native.storage: IndexedDB + Cache API over SQLite (storage/storage_bind.cpp, WP-26), only in a build with
// HOST_STORAGE (host.json storage.indexedDB / storage.cache). Installed on the page's __native and on every worker's.
void installStorage(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
// __native.wasmi: WebAssembly through WAMR where V8 has none (js/wasm_interp.cpp; a no-op in builds without WAMR).
// Installed on the page's __native and on every worker's.
void installWasmInterp(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
// __native.video: <video> playback with VP9 decoding (video/video_bind.cpp), only in a build with HOST_HAS_VPX
// (host.json video.elements). Installed after WebGL and Audio so the runtime can wire up texture and audio output.
void installVideo(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc);
// A worker's thread ends: its modules and instances are freed (called inside the isolate's scope, before Dispose).
void uninstallWasmInterp();
void platformTick(HostServices& svc);
// Audio graph tick hooks (host thread), implemented by audio_bind.cpp
void audioTick(HostServices& svc);

}  // namespace host
