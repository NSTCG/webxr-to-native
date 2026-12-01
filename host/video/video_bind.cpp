// __native.video: video decoding and playback for <video> elements (host.json video.elements).
// Handles are small integers; the JS side (runtime/src/video/) maps them to HTMLVideoElement instances.
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>
#include "core/log.h"
#include "js/bind.h"
#include "js/engine.h"
#include "js/natives.h"
#include "video/player.h"

namespace host {
namespace {

struct VideoBinding {
  HostServices* svc = nullptr;
  std::unordered_map<uint32_t, std::unique_ptr<video::VideoPlayer>> players;
  uint32_t nextHandle = 1;
  // One Uint8Array a handle, the frame's size: every frame is copied into the same one, so a playing video makes
  // no garbage. It is replaced when the frame size changes.
  std::unordered_map<uint32_t, v8::Global<v8::Uint8Array>> frameViews;
};
VideoBinding* g = nullptr;

using Args = v8::FunctionCallbackInfo<v8::Value>;

// open(arrayBuffer) → handle (0 on failure)
void v8_open(const Args& a) {
  auto b = bind::bytes(a[0]);
  if (!b.ok || !b.len) { a.GetReturnValue().Set(0u); return; }

  auto player = std::make_unique<video::VideoPlayer>();
  std::string err;
  if (!player->open(b.data, b.len, &err)) {
    HOST_LOGW("video.open: %s", err.c_str());
    a.GetReturnValue().Set(0u);
    return;
  }
  uint32_t h = g->nextHandle++;
  g->players[h] = std::move(player);
  a.GetReturnValue().Set(h);
}

// info(handle) → { width, height, duration, hasAudio }
void v8_info(const Args& a) {
  auto iso = a.GetIsolate(); auto ctx = iso->GetCurrentContext();
  uint32_t h = bind::u32(a, 0);
  auto it = g->players.find(h);
  if (it == g->players.end()) return;
  auto info = it->second->info();
  v8::Local<v8::Object> o = v8::Object::New(iso);
  bind::setNum(ctx, o, "width", info.width);
  bind::setNum(ctx, o, "height", info.height);
  bind::setNum(ctx, o, "duration", info.durationSec);
  bind::setBool(ctx, o, "hasAudio", info.hasAudio);
  a.GetReturnValue().Set(o);
}

// play(handle)
void v8_play(const Args& a) {
  uint32_t h = bind::u32(a, 0);
  auto it = g->players.find(h);
  if (it != g->players.end()) it->second->play();
}

// pause(handle)
void v8_pause(const Args& a) {
  uint32_t h = bind::u32(a, 0);
  auto it = g->players.find(h);
  if (it != g->players.end()) it->second->pause();
}

// seek(handle, timeSec)
void v8_seek(const Args& a) {
  uint32_t h = bind::u32(a, 0);
  double t = bind::num(a, 1);
  auto it = g->players.find(h);
  if (it != g->players.end()) it->second->seek(t);
}

// ended(handle) → bool
void v8_ended(const Args& a) {
  uint32_t h = bind::u32(a, 0);
  auto it = g->players.find(h);
  a.GetReturnValue().Set(it != g->players.end() && it->second->ended());
}

// paused(handle) → bool
void v8_paused(const Args& a) {
  uint32_t h = bind::u32(a, 0);
  auto it = g->players.find(h);
  a.GetReturnValue().Set(it != g->players.end() && it->second->paused());
}

// currentTime(handle) → number
void v8_currentTime(const Args& a) {
  uint32_t h = bind::u32(a, 0);
  auto it = g->players.find(h);
  if (it != g->players.end()) a.GetReturnValue().Set(it->second->currentTime());
}

// frame(handle) → { data: Uint8Array, width, height } when the frame changed since the last call, else null.
// `data` is the handle's one buffer (top-down RGBA8): the next frame overwrites it.
void v8_frame(const Args& a) {
  auto iso = a.GetIsolate(); auto ctx = iso->GetCurrentContext();
  uint32_t h = bind::u32(a, 0);
  a.GetReturnValue().SetNull();
  auto it = g->players.find(h);
  if (it == g->players.end()) return;

  auto f = it->second->frame();
  if (!f.rgba || !f.changed) return;

  const size_t bytes = (size_t)f.width * f.height * 4;
  auto& slot = g->frameViews[h];
  v8::Local<v8::Uint8Array> view;
  if (!slot.IsEmpty()) view = slot.Get(iso);
  if (view.IsEmpty() || view->ByteLength() != bytes) {
    view = v8::Uint8Array::New(v8::ArrayBuffer::New(iso, bytes), 0, bytes);
    slot.Reset(iso, view);
  }
  memcpy(view->Buffer()->GetBackingStore()->Data(), f.rgba, bytes);

  v8::Local<v8::Object> o = v8::Object::New(iso);
  bind::set(ctx, o, "data", view);
  bind::setNum(ctx, o, "width", f.width);
  bind::setNum(ctx, o, "height", f.height);
  a.GetReturnValue().Set(o);
}

// tick(handle, dtSec)
void v8_tick(const Args& a) {
  uint32_t h = bind::u32(a, 0);
  double dt = bind::num(a, 1);
  auto it = g->players.find(h);
  if (it != g->players.end()) it->second->tick(dt);
}

// close(handle)
void v8_close(const Args& a) {
  uint32_t h = bind::u32(a, 0);
  g->players.erase(h);
  g->frameViews.erase(h);
}

// hasAudio(handle) → bool
void v8_hasAudio(const Args& a) {
  uint32_t h = bind::u32(a, 0);
  auto it = g->players.find(h);
  a.GetReturnValue().Set(it != g->players.end() && it->second->hasAudio());
}

}  // namespace

void installVideo(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc) {
  if (!svc.config || !svc.config->at("video").bo("elements", false)) return;

  if (!g) g = new VideoBinding();
  g->svc = &svc;
  v8::Local<v8::Object> o = bind::obj(ctx, native, "video");
  bind::fn(ctx, o, "open", v8_open);
  bind::fn(ctx, o, "info", v8_info);
  bind::fn(ctx, o, "play", v8_play);
  bind::fn(ctx, o, "pause", v8_pause);
  bind::fn(ctx, o, "seek", v8_seek);
  bind::fn(ctx, o, "ended", v8_ended);
  bind::fn(ctx, o, "paused", v8_paused);
  bind::fn(ctx, o, "currentTime", v8_currentTime);
  bind::fn(ctx, o, "frame", v8_frame);
  bind::fn(ctx, o, "tick", v8_tick);
  bind::fn(ctx, o, "close", v8_close);
  bind::fn(ctx, o, "hasAudio", v8_hasAudio);
}

}  // namespace host
