// __native.video: video decoding and playback for <video> elements (host.json video.elements).
// Handles are small integers; the JS side (runtime/src/video/) maps them to HTMLVideoElement instances.
// A player decodes on a thread of its own (video/player.h): open() answers through a callback once the first frame
// is decoded, a seek is done when seeking() says so, and tick() and frame() only take what is ready.
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>
#include "core/log.h"
#include "core/loop.h"
#include "js/bind.h"
#include "js/engine.h"
#include "js/natives.h"
#include "video/player.h"

namespace host {
namespace {

struct VideoBinding {
  HostServices* svc = nullptr;
  v8::Isolate* iso = nullptr;
  bool hardware = true;  // host.json video.hardware: the platform's decoder where there is one
  std::unordered_map<uint32_t, std::unique_ptr<video::VideoPlayer>> players;
  uint32_t nextHandle = 1;
  // The callbacks of the players still loading.
  struct Pending { v8::Global<v8::Function> cb; v8::Global<v8::Context> ctx; };
  std::unordered_map<uint32_t, Pending> loading;
  // One Uint8Array a handle, the frame's size: every frame is copied into the same one, so a playing video makes
  // no garbage. It is replaced when the frame size changes.
  std::unordered_map<uint32_t, v8::Global<v8::Uint8Array>> frameViews;
};
VideoBinding* g = nullptr;

using Args = v8::FunctionCallbackInfo<v8::Value>;

video::VideoPlayer* player(const Args& a) {
  auto it = g->players.find(bind::u32(a, 0));
  return it == g->players.end() ? nullptr : it->second.get();
}

// The page's thread: a player has its first frame, or has failed. Its callback gets (ok, message).
void loaded(VideoBinding* b, uint32_t h) {
  if (b != g) return;  // another page's
  auto pending = b->loading.find(h);
  if (pending == b->loading.end()) return;  // closed while it loaded
  auto it = b->players.find(h);
  v8::Isolate* iso = b->iso;
  v8::Isolate::Scope is(iso);
  v8::HandleScope hs(iso);
  v8::Local<v8::Context> ctx = pending->second.ctx.Get(iso);
  v8::Context::Scope cs(ctx);
  v8::Local<v8::Function> cb = pending->second.cb.Get(iso);
  b->loading.erase(pending);
  const bool ok = it != b->players.end() && it->second->state() == video::VideoPlayer::State::Ready;
  const std::string message = it == b->players.end() ? std::string("closed") : ok ? it->second->stats().decoder : it->second->error();
  v8::TryCatch tc(iso);
  v8::Local<v8::Value> argv[2] = {v8::Boolean::New(iso, ok), bind::str(iso, message)};
  (void)cb->Call(ctx, v8::Undefined(iso), 2, argv);
  if (tc.HasCaught()) {
    if (b->svc && b->svc->engine) b->svc->engine->reportException(tc);
    else HOST_LOGE("video.open: callback threw");
  }
}

// open(bytes, callback) → handle, or 0 with nothing more to come when the bytes are not a WebM video. The callback
// runs later, once: (true, the decoder's name) when the first frame is there, (false, the reason) when no decoder
// makes one of it.
void v8_open(const Args& a) {
  a.GetReturnValue().Set(0u);
  auto b = bind::bytes(a[0]);
  if (!b.ok || !b.len) return;
  if (a.Length() < 2 || !a[1]->IsFunction()) { bind::throwType(a.GetIsolate(), "video.open: callback required"); return; }

  VideoBinding* self = g; Loop* loop = g->svc->loop;
  const uint32_t h = g->nextHandle++;
  auto p = std::make_unique<video::VideoPlayer>();
  std::string err;
  // from the decode thread: over to the page's
  if (!p->open(b.data, b.len, g->hardware, [self, loop, h] { if (loop) loop->post([self, h] { loaded(self, h); }); }, &err)) {
    HOST_LOGW("video.open: %s", err.c_str());
    return;
  }
  auto& pending = g->loading[h];
  pending.cb.Reset(a.GetIsolate(), a[1].As<v8::Function>());
  pending.ctx.Reset(a.GetIsolate(), a.GetIsolate()->GetCurrentContext());
  g->players[h] = std::move(p);
  a.GetReturnValue().Set(h);
}

// info(handle) → { width, height, duration, hasAudio }
void v8_info(const Args& a) {
  auto iso = a.GetIsolate(); auto ctx = iso->GetCurrentContext();
  auto* p = player(a);
  if (!p) return;
  auto info = p->info();
  v8::Local<v8::Object> o = v8::Object::New(iso);
  bind::setNum(ctx, o, "width", info.width);
  bind::setNum(ctx, o, "height", info.height);
  bind::setNum(ctx, o, "duration", info.durationSec);
  bind::setBool(ctx, o, "hasAudio", info.hasAudio);
  a.GetReturnValue().Set(o);
}

// stats(handle) → { decoder, hardware, decoded, shown, dropped }: which decoder plays it, the pictures it has put
// out, those that became the current frame, and those passed over because the clock was past them.
void v8_stats(const Args& a) {
  auto iso = a.GetIsolate(); auto ctx = iso->GetCurrentContext();
  auto* p = player(a);
  if (!p) return;
  const auto s = p->stats();
  v8::Local<v8::Object> o = v8::Object::New(iso);
  bind::set(ctx, o, "decoder", bind::str(iso, s.decoder));
  bind::setBool(ctx, o, "hardware", s.hardware);
  bind::setNum(ctx, o, "decoded", (double)s.decoded);
  bind::setNum(ctx, o, "shown", (double)s.shown);
  bind::setNum(ctx, o, "dropped", (double)s.dropped);
  a.GetReturnValue().Set(o);
}

void v8_play(const Args& a) { if (auto* p = player(a)) p->play(); }
void v8_pause(const Args& a) { if (auto* p = player(a)) p->pause(); }
// seek(handle, timeSec): the clock moves now; the frame follows, and seeking(handle) is true until tick has it
void v8_seek(const Args& a) { if (auto* p = player(a)) p->seek(bind::num(a, 1)); }
void v8_seeking(const Args& a) { auto* p = player(a); a.GetReturnValue().Set(p && p->seeking()); }
void v8_ended(const Args& a) { auto* p = player(a); a.GetReturnValue().Set(p && p->ended()); }
void v8_paused(const Args& a) { auto* p = player(a); a.GetReturnValue().Set(!p || p->paused()); }
void v8_currentTime(const Args& a) { if (auto* p = player(a)) a.GetReturnValue().Set(p->currentTime()); }
void v8_hasAudio(const Args& a) { auto* p = player(a); a.GetReturnValue().Set(p && p->info().hasAudio); }
// tick(handle, dtSec, loop): takes the frames that are due; while playing the clock advances by dtSec first
void v8_tick(const Args& a) { if (auto* p = player(a)) p->tick(bind::num(a, 1), bind::boolean(a, 2)); }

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

// close(handle)
void v8_close(const Args& a) {
  uint32_t h = bind::u32(a, 0);
  g->players.erase(h);
  g->loading.erase(h);
  g->frameViews.erase(h);
}

}  // namespace

void installVideo(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc) {
  if (!svc.config || !svc.config->at("video").bo("elements", false)) return;

  g = new VideoBinding();
  g->svc = &svc;
  g->iso = isolateOf(ctx);
  g->hardware = svc.config->at("video").bo("hardware", true);
  v8::Local<v8::Object> o = bind::obj(ctx, native, "video");
  bind::fn(ctx, o, "open", v8_open);
  bind::fn(ctx, o, "info", v8_info);
  bind::fn(ctx, o, "stats", v8_stats);
  bind::fn(ctx, o, "play", v8_play);
  bind::fn(ctx, o, "pause", v8_pause);
  bind::fn(ctx, o, "seek", v8_seek);
  bind::fn(ctx, o, "seeking", v8_seeking);
  bind::fn(ctx, o, "ended", v8_ended);
  bind::fn(ctx, o, "paused", v8_paused);
  bind::fn(ctx, o, "currentTime", v8_currentTime);
  bind::fn(ctx, o, "frame", v8_frame);
  bind::fn(ctx, o, "tick", v8_tick);
  bind::fn(ctx, o, "close", v8_close);
  bind::fn(ctx, o, "hasAudio", v8_hasAudio);
}

}  // namespace host
