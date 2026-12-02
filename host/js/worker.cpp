// WP-06: Web Workers — one V8 isolate per worker on its own thread, its own
// Loop, messages as ValueSerializer buffers (`__native.worker`; runtime/src/workers/index.js).
// A worker spawns workers of its own through the same five natives on its __native.worker: its children's messages
// and errors arrive on its loop, and they end when it does (closed, terminated or the host quitting), as in a browser.
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif
#include "js/natives.h"
#include "js/bind.h"
#include "js/engine.h"
#include "js/gc.h"
#include "js/console.h"
#include "js/intl.h"
#include "js/clone.h"
#include "js/code_cache.h"
#include <v8-wasm.h>
#include <algorithm>
#include <type_traits>
#include "core/log.h"
#include "core/fs.h"
#include <v8-value-serializer.h>
#include <atomic>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

namespace host {
namespace {
HostServices* g_svc = nullptr;
v8::Global<v8::Function> g_onMessage, g_onError;

// A message between isolates: the serializer's bytes, the ArrayBuffers it transfers (moved), and what it shares: the
// SharedArrayBuffers' backing stores (a shared WebAssembly.Memory travels as its buffer) and compiled
// WebAssembly.Modules. The stores stay alive with the message until the far side has made its own objects over them.
struct Msg { std::vector<uint8_t> bytes; std::vector<std::shared_ptr<v8::BackingStore>> transfers, shared; std::vector<v8::CompiledWasmModule> wasm; };
void throwDataCloneError(v8::Isolate* iso, v8::Local<v8::String> m) {
  auto e = v8::Exception::Error(m).As<v8::Object>(); e->Set(iso->GetCurrentContext(), bind::str(iso, "name"), bind::str(iso, "DataCloneError")).Check(); iso->ThrowException(e);
}

// Serialize `v` (with transferables) into a Msg. Shared between host and worker isolates.
bool serialize(v8::Isolate* iso, v8::Local<v8::Context> ctx, v8::Local<v8::Value> v, v8::Local<v8::Value> transferList, Msg& out) {
  // Blobs and Files as host objects (clone.h); SharedArrayBuffers and WebAssembly.Modules shared, not copied.
  struct D : clone::SerializerDelegate { using clone::SerializerDelegate::SerializerDelegate; Msg* out = nullptr; std::vector<v8::Local<v8::ArrayBuffer>> tl; std::vector<v8::Local<v8::SharedArrayBuffer>> sabs;
    v8::Maybe<uint32_t> GetSharedArrayBufferId(v8::Isolate*, v8::Local<v8::SharedArrayBuffer> sab) override {
      for (size_t i = 0; i < sabs.size(); ++i) if (sabs[i] == sab) return v8::Just((uint32_t)i);
      sabs.push_back(sab); out->shared.push_back(sab->GetBackingStore()); return v8::Just((uint32_t)(sabs.size() - 1));
    }
    v8::Maybe<uint32_t> GetWasmModuleTransferId(v8::Isolate*, v8::Local<v8::WasmModuleObject> m) override { out->wasm.push_back(m->GetCompiledModule()); return v8::Just((uint32_t)(out->wasm.size() - 1)); } };
  D d(iso, ctx); d.out = &out;
  v8::ValueSerializer ser(iso, &d); d.ser = &ser; ser.WriteHeader();
  if (transferList->IsArray()) { auto arr = transferList.As<v8::Array>(); for (uint32_t i = 0; i < arr->Length(); ++i) { v8::Local<v8::Value> t; if (arr->Get(ctx, i).ToLocal(&t) && t->IsArrayBuffer()) { auto ab = t.As<v8::ArrayBuffer>(); ser.TransferArrayBuffer((uint32_t)d.tl.size(), ab); d.tl.push_back(ab); } } }
  bool ok = false; if (!ser.WriteValue(ctx, v).To(&ok) || !ok) return false;
  for (auto& ab : d.tl) { out.transfers.push_back(ab->GetBackingStore()); if (ab->IsDetachable()) ab->Detach(); }
  auto pair = ser.Release(); out.bytes.assign(pair.first, pair.first + pair.second); free(pair.first); return true;
}
v8::MaybeLocal<v8::Value> deserialize(v8::Isolate* iso, v8::Local<v8::Context> ctx, Msg& m) {
  struct D : clone::DeserializerDelegate { using clone::DeserializerDelegate::DeserializerDelegate; Msg* m = nullptr;
    v8::MaybeLocal<v8::SharedArrayBuffer> GetSharedArrayBufferFromId(v8::Isolate* i, uint32_t id) override {
      if (id < m->shared.size()) return v8::SharedArrayBuffer::New(i, m->shared[id]);
      throwDataCloneError(i, bind::str(i, "SharedArrayBuffer not in the message")); return {};
    }
    v8::MaybeLocal<v8::WasmModuleObject> GetWasmModuleFromId(v8::Isolate* i, uint32_t id) override {
      if (id < m->wasm.size()) return v8::WasmModuleObject::FromCompiledModule(i, m->wasm[id]);
      throwDataCloneError(i, bind::str(i, "WebAssembly.Module not in the message")); return {};
    } };
  D d(iso, ctx); d.m = &m; v8::ValueDeserializer de(iso, m.bytes.data(), m.bytes.size(), &d); d.des = &de;
  for (size_t i = 0; i < m.transfers.size(); ++i) de.TransferArrayBuffer((uint32_t)i, v8::ArrayBuffer::New(iso, m.transfers[i]));
  bool hdr = false; if (!de.ReadHeader(ctx).To(&hdr) || !hdr) return {};
  return de.ReadValue(ctx);
}

struct WorkerCtx; struct Worker;
// Whether a worker is still there, for work that finishes on another thread (a fetch on the http pool): it posts to
// the worker's loop under `mu` only while `w` is set, and the worker clears `w` before it tears its loop down.
struct Alive { std::mutex mu; Worker* w = nullptr; };
struct Worker {
  int id; std::string source, url; bool isModule;
  int parent = 0;  // the worker that spawned this one; 0: the page
  // spawn's options (a worker flavour built on the prelude, WP-27's service worker): the prelude asset that runs
  // before the script (default host-worker.js) and a structured-clone value it finds as __native.init.
  std::string prelude = "host-worker.js"; Msg init; bool hasInit = false;
  std::thread thread; std::atomic<bool> stop{false};
  std::mutex mu; std::vector<Msg> inbox;  // host → worker
  v8::Isolate* iso = nullptr;
  std::mutex isoMu; bool live = false;  // live: iso may take TerminateExecution from another thread
  size_t heapLimit = 0; bool oom = false;  // host.json js.workerHeapMB; oom: terminated at that limit
  static size_t nearHeapLimit(void* self, size_t current, size_t initial);
  WorkerCtx* wc = nullptr;  // this worker's JS side, while run() is running (its loop's tasks see it)
  std::shared_ptr<Alive> alive = std::make_shared<Alive>();
  std::atomic<bool> done{false};  // run() has returned: the thread joins at once (a worker that called close())
  Loop loop;
  void run();
  void kill() { stop = true; std::lock_guard<std::mutex> g(isoMu); if (live) iso->TerminateExecution(); }
};
// Every live worker, nested ones included, by id. g_mu guards it: the page's thread and every worker's spawn, post
// and terminate. A Worker is destroyed only after its thread and its children's threads are joined, so a child that
// finds its parent here under g_mu may post to the parent's loop.
std::mutex g_mu;
std::map<int, std::unique_ptr<Worker>> g_workers; int g_nextId = 1;

// Takes `id` (if `parent` spawned it) and every worker under it out of the registry, parents before children; with
// `self` false only the workers under it. The caller ends them (endAll).
std::vector<std::unique_ptr<Worker>> takeTree(int id, int parent, bool self) {
  std::lock_guard<std::mutex> g(g_mu); std::vector<std::unique_ptr<Worker>> out; std::vector<int> ids;
  if (self) { auto it = g_workers.find(id); if (it == g_workers.end() || it->second->parent != parent) return out; ids.push_back(id); }
  else for (auto& [k, w] : g_workers) if (w->parent == id) ids.push_back(k);
  for (size_t i = 0; i < ids.size(); ++i) for (auto& [k, w] : g_workers) if (w->parent == ids[i]) ids.push_back(k);
  for (int k : ids) { auto it = g_workers.find(k); out.push_back(std::move(it->second)); g_workers.erase(it); }
  return out;
}
// Takes the workers whose run() has returned (they called self.close(), or failed to start) out of the registry, so
// they no longer count against kMaxWorkers; their threads have ended and join at once (endAll). Under g_mu.
std::vector<std::unique_ptr<Worker>> takeFinishedLocked() {
  std::vector<std::unique_ptr<Worker>> out;
  for (auto it = g_workers.begin(); it != g_workers.end();) { if (it->second->done) { out.push_back(std::move(it->second)); it = g_workers.erase(it); } else ++it; }
  return out;
}
// Stops every worker in `ws`, then joins them children first and destroys them.
void endAll(std::vector<std::unique_ptr<Worker>>& ws) {
  for (auto& w : ws) w->kill();
  for (auto it = ws.rbegin(); it != ws.rend(); ++it) if ((*it)->thread.joinable()) (*it)->thread.join();
  ws.clear();
}

// Host-side delivery
void deliverToHost(int id, Msg m) {
  auto shared = std::make_shared<Msg>(std::move(m));
  g_svc->loop->post([id, shared] {
    if (g_onMessage.IsEmpty()) return; v8::Isolate* iso = g_svc->engine->isolate(); v8::HandleScope hs(iso); v8::Local<v8::Context> ctx = g_svc->engine->context(); v8::Context::Scope cs(ctx); v8::TryCatch tc(iso);
    v8::Local<v8::Value> v; if (!deserialize(iso, ctx, *shared).ToLocal(&v)) { HOST_LOGE("worker %d: deserialize failed", id); return; }
    v8::Local<v8::Value> argv[2] = {v8::Number::New(iso, id), v}; (void)g_onMessage.Get(iso)->Call(ctx, ctx->Global(), 2, argv);
    if (tc.HasCaught()) g_svc->engine->reportException(tc); iso->PerformMicrotaskCheckpoint();
  });
}
void errorToHost(int id, std::string msg) {
  g_svc->loop->post([id, msg] {
    JS_LOG(ANDROID_LOG_ERROR, "worker %d: %s", id, msg.c_str());
    if (g_onError.IsEmpty()) return; v8::Isolate* iso = g_svc->engine->isolate(); v8::HandleScope hs(iso); v8::Local<v8::Context> ctx = g_svc->engine->context(); v8::Context::Scope cs(ctx); v8::TryCatch tc(iso);
    v8::Local<v8::Value> argv[2] = {v8::Number::New(iso, id), bind::str(iso, msg)}; (void)g_onError.Get(iso)->Call(ctx, ctx->Global(), 2, argv); iso->PerformMicrotaskCheckpoint();
  });
}

// ---- module loading inside a worker: specifiers resolve against the worker's own URL, sources come from assets ----
struct WorkerModules { std::vector<std::pair<std::string, v8::Global<v8::Module>>> mods; std::string origin; };
thread_local WorkerModules* t_mods = nullptr;

// Code caches for a worker's scripts (its prelude, its script, the modules it imports), as for the page's: loaded at
// compile, serialized on the worker's own thread some seconds after it started, written by the cache's writer.
// A script with no stable URL (blob:, data:) is keyed on its source.
constexpr double kWorkerCacheDelayMs = 10000;
struct WorkerCache {
  CodeCache* cc = nullptr;
  struct Uncached { v8::Global<v8::UnboundScript> script; v8::Global<v8::UnboundModuleScript> module; std::string name; uint64_t hash; size_t len; };
  std::vector<Uncached> uncached;
};
thread_local WorkerCache* t_cache = nullptr;
std::string cacheKey(const std::string& url, const std::string& src) { return url.rfind("blob:", 0) == 0 || url.rfind("data:", 0) == 0 ? CodeCache::sourceKey(src) : url; }
v8::ScriptCompiler::CachedData* cacheLoad(const std::string& key, const std::string& src) { return t_cache && t_cache->cc ? t_cache->cc->load(key, src) : nullptr; }
// After the compile: counted, and kept for serializing when there was no usable cache.
template <class Unbound> void cacheCompiled(v8::Isolate* iso, const std::string& key, const std::string& src, v8::ScriptCompiler::Source& s, v8::ScriptCompiler::CachedData* had, v8::Local<Unbound> unbound) {
  if (!t_cache || !t_cache->cc) return;
  const bool rejected = had && s.GetCachedData()->rejected; t_cache->cc->counted(had, rejected);
  if (had && !rejected) return;
  WorkerCache::Uncached u; u.name = key; u.hash = CodeCache::hash(src); u.len = src.size();
  if constexpr (std::is_same_v<Unbound, v8::UnboundScript>) u.script.Reset(iso, unbound); else u.module.Reset(iso, unbound);
  t_cache->uncached.push_back(std::move(u));
}
void cacheSave(v8::Isolate* iso) {
  if (!t_cache || !t_cache->cc) return;
  v8::HandleScope hs(iso); int n = 0; size_t bytes = 0;
  for (auto& u : t_cache->uncached) {
    if (t_cache->cc->has(u.name)) continue;  // another worker of the same script made it already
    std::unique_ptr<v8::ScriptCompiler::CachedData> data(u.module.IsEmpty() ? v8::ScriptCompiler::CreateCodeCache(u.script.Get(iso)) : v8::ScriptCompiler::CreateCodeCache(u.module.Get(iso)));
    if (data) { bytes += (size_t)data->length; if (t_cache->cc->store(u.name, u.hash, u.len, std::move(data))) n++; }
  }
  t_cache->uncached.clear();
  if (n) HOST_LOGI("code cache: worker scripts, %d serialized, %zu KB", n, bytes / 1024);
}
std::string resolveUrl(const std::string& spec, const std::string& ref) {
  if (spec.rfind("https://", 0) == 0 || spec.rfind("http://", 0) == 0 || spec.rfind("blob:", 0) == 0) return spec;
  std::string base = ref.substr(0, ref.find_first_of("?#"));
  std::string joined; if (spec[0] == '/') { size_t s = base.find("://"); size_t h = base.find('/', s == std::string::npos ? 0 : s + 3); joined = (h == std::string::npos ? base : base.substr(0, h)) + spec; } else joined = base.substr(0, base.rfind('/') + 1) + spec;
  size_t s = joined.find("://"); size_t ps = joined.find('/', s == std::string::npos ? 0 : s + 3); if (ps == std::string::npos) return joined;
  std::string auth = joined.substr(0, ps), path = joined.substr(ps); std::vector<std::string> segs; size_t i = 1;
  while (i <= path.size()) { size_t j = path.find('/', i); std::string seg = path.substr(i, (j == std::string::npos ? path.size() : j) - i); if (seg == "..") { if (!segs.empty()) segs.pop_back(); } else if (seg != "." && !(seg.empty() && j != std::string::npos)) segs.push_back(seg); if (j == std::string::npos) break; i = j + 1; }
  std::string out = auth; for (auto& g : segs) out += "/" + g; return out;
}
v8::MaybeLocal<v8::Module> workerLoadModule(v8::Isolate* iso, v8::Local<v8::Context> ctx, const std::string& url, const std::string* inlineSource) {
  for (auto& e : t_mods->mods) if (e.first == url) return e.second.Get(iso);
  std::string src;
  if (inlineSource) src = *inlineSource;
  else { std::string p = url; if (p.rfind(t_mods->origin, 0) == 0) p = p.substr(t_mods->origin.size()); p = p.substr(0, p.find_first_of("?#")); while (!p.empty() && p[0] == '/') p.erase(0, 1);
    if (!g_svc->assets->read("www/" + p, src)) { bind::throwError(iso, "worker module not found: " + url); return {}; } }
  v8::ScriptOrigin o = HOST_SCRIPT_ORIGIN(iso, bind::str(iso, url), 0, 0, false, -1, v8::Local<v8::Value>(), false, false, true);
  const std::string key = cacheKey(url, src); v8::ScriptCompiler::CachedData* cd = cacheLoad(key, src);
  v8::ScriptCompiler::Source s(bind::str(iso, src), o, cd); v8::Local<v8::Module> m;
  if (!v8::ScriptCompiler::CompileModule(iso, &s, cd ? v8::ScriptCompiler::kConsumeCodeCache : v8::ScriptCompiler::kNoCompileOptions).ToLocal(&m)) return {};
  cacheCompiled(iso, key, src, s, cd, m->GetUnboundModuleScript());  // before evaluation: V8 hands it out only then
  t_mods->mods.emplace_back(url, v8::Global<v8::Module>(iso, m)); return m;
}
v8::MaybeLocal<v8::Module> workerResolve(v8::Local<v8::Context> ctx, v8::Local<v8::String> spec, v8::Local<v8::FixedArray>, v8::Local<v8::Module> referrer) {
  v8::Isolate* iso = isolateOf(ctx); std::string ref = t_mods->origin + "/";
  for (auto& e : t_mods->mods) if (e.second.Get(iso) == referrer) { ref = e.first; break; }
  return workerLoadModule(iso, ctx, resolveUrl(Engine::toStdString(iso, spec), ref), nullptr);
}

void installBlobStore(v8::Local<v8::Context> ctx, v8::Local<v8::Object> w);  // below: blob: URLs of scripts

// ---- worker-global natives (installed in the worker isolate) ----
struct WorkerCtx {
  Worker* w; v8::Global<v8::Function> onmessage; v8::Global<v8::Context> ctx; v8::Global<v8::Function> childMessage, childError;
  std::map<uint32_t, v8::Global<v8::Function>> fetches; uint32_t nextFetch = 1;  // fetch callbacks, kept on this thread
  Rejections rejections;  // unhandledrejection on the worker's global (__native.onRejection)
};

// ---- what a worker sends up: to the page (parent 0) or onto the parent worker's loop ----
void errorUp(Worker* w, std::string msg);
template <class Fn> void toParentLoop(Worker* w, Fn fn) {
  std::lock_guard<std::mutex> g(g_mu); auto it = g_workers.find(w->parent); if (it == g_workers.end()) return;  // the parent is ending
  Worker* p = it->second.get(); p->loop.post([p, fn] { if (p->wc) fn(p, p->wc); });
}
void deliverUp(Worker* w, Msg m) {
  if (!w->parent) return deliverToHost(w->id, std::move(m));
  auto shared = std::make_shared<Msg>(std::move(m)); int id = w->id;
  toParentLoop(w, [id, shared](Worker* p, WorkerCtx* wc) {
    if (wc->childMessage.IsEmpty()) return; v8::Isolate* iso = p->iso; v8::HandleScope hs(iso); v8::Local<v8::Context> ctx = wc->ctx.Get(iso); v8::Context::Scope cs(ctx); v8::TryCatch tc(iso);
    v8::Local<v8::Value> v; if (!deserialize(iso, ctx, *shared).ToLocal(&v)) { JS_LOG(ANDROID_LOG_ERROR, "worker %d: deserialize failed", id); return; }
    v8::Local<v8::Value> argv[2] = {v8::Number::New(iso, id), v}; (void)wc->childMessage.Get(iso)->Call(ctx, ctx->Global(), 2, argv);
    if (tc.HasCaught() && !tc.HasTerminated()) errorUp(p, Engine::toStdString(iso, tc.Exception())); iso->PerformMicrotaskCheckpoint();
  });
}
void errorUp(Worker* w, std::string msg) {
  if (!w->parent) return errorToHost(w->id, std::move(msg));
  JS_LOG(ANDROID_LOG_ERROR, "worker %d: %s", w->id, msg.c_str()); int id = w->id;
  toParentLoop(w, [id, msg](Worker* p, WorkerCtx* wc) {
    if (wc->childError.IsEmpty()) return; v8::Isolate* iso = p->iso; v8::HandleScope hs(iso); v8::Local<v8::Context> ctx = wc->ctx.Get(iso); v8::Context::Scope cs(ctx); v8::TryCatch tc(iso);
    v8::Local<v8::Value> argv[2] = {v8::Number::New(iso, id), bind::str(iso, msg)}; (void)wc->childError.Get(iso)->Call(ctx, ctx->Global(), 2, argv);
    if (tc.HasCaught() && !tc.HasTerminated()) errorUp(p, Engine::toStdString(iso, tc.Exception())); iso->PerformMicrotaskCheckpoint();
  });
}
void spawnFrom(const v8::FunctionCallbackInfo<v8::Value>& a, int parent);
void postFrom(const v8::FunctionCallbackInfo<v8::Value>& a, int parent);
void terminateFrom(int id, int parent) { auto ws = takeTree(id, parent, true); endAll(ws); }
void wPostMessage(const v8::FunctionCallbackInfo<v8::Value>& a) {
  auto* wc = (WorkerCtx*)externalValue(host::callbackData(a)); v8::Isolate* iso = a.GetIsolate(); Msg m;
  if (!serialize(iso, iso->GetCurrentContext(), a[0], a.Length() > 1 ? a[1] : v8::Local<v8::Value>(v8::Undefined(iso)), m)) return;
  deliverUp(wc->w, std::move(m));
}
void wOnMessage(const v8::FunctionCallbackInfo<v8::Value>& a) { auto* wc = (WorkerCtx*)externalValue(host::callbackData(a)); if (a[0]->IsFunction()) wc->onmessage.Reset(a.GetIsolate(), a[0].As<v8::Function>()); }
void wSetTimer(const v8::FunctionCallbackInfo<v8::Value>& a) {
  auto* wc = (WorkerCtx*)externalValue(host::callbackData(a)); v8::Isolate* iso = a.GetIsolate(); if (!a[2]->IsFunction()) return bind::throwType(iso, "setTimer(ms, repeat, fn)");
  auto fn = std::make_shared<v8::Global<v8::Function>>(iso, a[2].As<v8::Function>());
  uint32_t id = wc->w->loop.setTimer(bind::num(a, 0), bind::boolean(a, 1), [iso, fn, wc] { v8::HandleScope hs(iso); v8::Local<v8::Context> c = wc->ctx.Get(iso); v8::Context::Scope cs(c); v8::TryCatch tc(iso); (void)fn->Get(iso)->Call(c, c->Global(), 0, nullptr); if (tc.HasCaught() && !tc.HasTerminated()) errorUp(wc->w, Engine::toStdString(iso, tc.Exception())); iso->PerformMicrotaskCheckpoint(); });
  a.GetReturnValue().Set(id);
}
void wClearTimer(const v8::FunctionCallbackInfo<v8::Value>& a) { auto* wc = (WorkerCtx*)externalValue(host::callbackData(a)); wc->w->loop.clearTimer(bind::u32(a, 0)); }
void wNow(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(g_svc->loop->now()); }
void wLog(const v8::FunctionCallbackInfo<v8::Value>& a) { std::string s = bind::string(a, 1); int l = bind::i32(a, 0); JS_LOG(l >= 3 ? ANDROID_LOG_ERROR : l == 2 ? ANDROID_LOG_WARN : ANDROID_LOG_INFO, "[worker] %s", s.c_str()); }
void wAssetRead(const v8::FunctionCallbackInfo<v8::Value>& a) {
  std::string p = bind::string(a, 0); while (!p.empty() && p[0] == '/') p.erase(0, 1); std::string data;
  if (!g_svc->assets->read("www/" + p, data)) { a.GetReturnValue().SetNull(); return; }
  auto store = v8::ArrayBuffer::NewBackingStore(a.GetIsolate(), data.size()); memcpy(store->Data(), data.data(), data.size()); a.GetReturnValue().Set(v8::ArrayBuffer::New(a.GetIsolate(), std::move(store)));
}
void wAssetMime(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(bind::str(a.GetIsolate(), Assets::mime(bind::string(a, 0)))); }
void wOnRejection(const v8::FunctionCallbackInfo<v8::Value>& a) {
  auto* wc = (WorkerCtx*)externalValue(host::callbackData(a)); if (!a[0]->IsFunction()) return bind::throwType(a.GetIsolate(), "onRejection(fn)");
  Worker* w = wc->w; wc->rejections.setHook(a[0].As<v8::Function>(), [w](std::function<void()> t) { w->loop.post(std::move(t)); });
}
void wClose(const v8::FunctionCallbackInfo<v8::Value>& a) { auto* wc = (WorkerCtx*)externalValue(host::callbackData(a)); wc->w->stop = true; }
void wFetch(const v8::FunctionCallbackInfo<v8::Value>& a) {
  // Workers fetch over the host http pool; the reply hops back through the worker's loop.
  auto* wc = (WorkerCtx*)externalValue(host::callbackData(a)); v8::Isolate* iso = a.GetIsolate(); if (!a[4]->IsFunction()) return bind::throwType(iso, "fetch(method,url,headers,body,cb)");
  HttpRequest req; req.method = bind::string(a, 0); req.url = bind::string(a, 1);
  if (a[2]->IsArray()) {  // [[name, value], ...], as the page's netFetch (js/natives.cpp)
    v8::Local<v8::Context> ctx = iso->GetCurrentContext(); auto arr = a[2].As<v8::Array>();
    for (uint32_t i = 0; i < arr->Length(); ++i) { v8::Local<v8::Value> kv; if (!arr->Get(ctx, i).ToLocal(&kv) || !kv->IsArray()) continue; auto p = kv.As<v8::Array>(); v8::Local<v8::Value> k, v; if (p->Get(ctx, 0).ToLocal(&k) && p->Get(ctx, 1).ToLocal(&v)) req.headers.push_back({Engine::toStdString(iso, k), Engine::toStdString(iso, v)}); }
  }
  if (a[3]->IsString()) req.body = bind::string(a, 3); else { auto b = bind::bytes(a[3]); if (b.ok) req.body.assign((const char*)b.data, b.len); }
  // The reply hops to this worker's loop only if the worker is still there (Alive); the callback stays in this worker's
  // table, so it is used and released on this thread, or dropped with the table before the isolate goes.
  const uint32_t rid = wc->nextFetch++; wc->fetches.emplace(rid, v8::Global<v8::Function>(iso, a[4].As<v8::Function>()));
  g_svc->http->request(std::move(req), [alive = wc->w->alive, rid](HttpResponse r) {
    auto rr = std::make_shared<HttpResponse>(std::move(r));
    std::lock_guard<std::mutex> g(alive->mu); Worker* w = alive->w; if (!w) return;
    w->loop.post([w, rid, rr] {
      WorkerCtx* wc = w->wc; if (!wc) return; auto it = wc->fetches.find(rid); if (it == wc->fetches.end()) return;
      v8::Isolate* iso = w->iso; v8::HandleScope hs(iso); v8::Local<v8::Function> fn = it->second.Get(iso); wc->fetches.erase(it);
      v8::Local<v8::Context> c = wc->ctx.Get(iso); v8::Context::Scope cs(c); v8::TryCatch tc(iso);
      auto store = v8::ArrayBuffer::NewBackingStore(iso, rr->body.size()); memcpy(store->Data(), rr->body.data(), rr->body.size());
      v8::Local<v8::Array> hdrs = v8::Array::New(iso, (int)rr->headers.size()); for (size_t i = 0; i < rr->headers.size(); ++i) { auto p = v8::Array::New(iso, 2); p->Set(c, 0, bind::str(iso, rr->headers[i].first)).Check(); p->Set(c, 1, bind::str(iso, rr->headers[i].second)).Check(); hdrs->Set(c, (uint32_t)i, p).Check(); }
      v8::Local<v8::Value> argv[6] = {v8::Number::New(iso, rr->status), bind::str(iso, rr->statusText), hdrs, v8::ArrayBuffer::New(iso, std::move(store)), rr->error.empty() ? v8::Local<v8::Value>(v8::Null(iso)) : v8::Local<v8::Value>(bind::str(iso, rr->error)), bind::str(iso, rr->url)};  // url: the one that answered (redirects)
      (void)fn->Call(c, c->Global(), 6, argv); if (tc.HasCaught() && !tc.HasTerminated()) errorUp(w, Engine::toStdString(iso, tc.Exception())); iso->PerformMicrotaskCheckpoint();
    });
  });
}

// The worker's heap at its limit (host.json js.workerHeapMB): the worker is terminated and its parent's Worker gets an
// error event, instead of V8's out-of-memory abort taking the whole app down. The headroom returned lets the
// terminated script unwind.
size_t Worker::nearHeapLimit(void* self, size_t current, size_t) {
  auto* w = (Worker*)self;
  if (w->oom) return current + (16u << 20);
  w->oom = true; w->stop = true;
  HOST_LOGE("worker %d: JS heap at its limit (%zu MB, host.json js.workerHeapMB): terminating the worker", w->id, w->heapLimit >> 20);
  w->iso->TerminateExecution();
  errorUp(w, "Worker terminated: out of memory (heap limit " + std::to_string(w->heapLimit >> 20) + " MB)");
  return current + (64u << 20);
}

// __native.worker inside a worker: the page's five natives, for this worker's own children.
void wSpawn(const v8::FunctionCallbackInfo<v8::Value>& a) { spawnFrom(a, ((WorkerCtx*)externalValue(host::callbackData(a)))->w->id); }
void wPost(const v8::FunctionCallbackInfo<v8::Value>& a) { postFrom(a, ((WorkerCtx*)externalValue(host::callbackData(a)))->w->id); }
void wTerminate(const v8::FunctionCallbackInfo<v8::Value>& a) { terminateFrom(bind::i32(a, 0), ((WorkerCtx*)externalValue(host::callbackData(a)))->w->id); }
void wChildMessage(const v8::FunctionCallbackInfo<v8::Value>& a) { auto* wc = (WorkerCtx*)externalValue(host::callbackData(a)); if (a[0]->IsFunction()) wc->childMessage.Reset(a.GetIsolate(), a[0].As<v8::Function>()); }
void wChildError(const v8::FunctionCallbackInfo<v8::Value>& a) { auto* wc = (WorkerCtx*)externalValue(host::callbackData(a)); if (a[0]->IsFunction()) wc->childError.Reset(a.GetIsolate(), a[0].As<v8::Function>()); }

void Worker::run() {
  { char name[16]; snprintf(name, sizeof name, "js-worker-%d", id);
#if defined(_WIN32)
    wchar_t wname[16]; for (int i = 0; i < 16; ++i) wname[i] = (wchar_t)name[i];
    SetThreadDescription(GetCurrentThread(), wname);
#elif defined(__APPLE__)
    pthread_setname_np(name);  // macOS names only the calling thread
#else
    pthread_setname_np(pthread_self(), name);
#endif
  }
  v8::Isolate::CreateParams params; params.array_buffer_allocator = Engine::sharedAllocator();
  if (heapLimit) params.constraints.set_max_old_generation_size_in_bytes(heapLimit);
  { std::lock_guard<std::mutex> g(isoMu); iso = v8::Isolate::New(params); live = true; if (stop) iso->TerminateExecution(); }
  iso->AddNearHeapLimitCallback(nearHeapLimit, this);
  iso->SetMicrotasksPolicy(v8::MicrotasksPolicy::kExplicit);
  WorkerCtx wc; wc.w = this; this->wc = &wc;
  WorkerCache cache; cache.cc = g_svc->codeCache && g_svc->codeCache->enabled() ? g_svc->codeCache : nullptr; t_cache = &cache;
  WorkerModules mods; mods.origin = g_svc->config->at("web").s("origin", "https://app.local"); while (!mods.origin.empty() && mods.origin.back() == '/') mods.origin.pop_back(); t_mods = &mods;
  {
    v8::Isolate::Scope is(iso); v8::HandleScope hs(iso);
    v8::Local<v8::Context> ctx = v8::Context::New(iso); v8::Context::Scope cs(ctx); wc.ctx.Reset(iso, ctx);
    wc.rejections.attach(iso, ctx, "[worker] ");  // unhandledrejection on the worker's global (__native.onRejection)
    (void)ctx->Global()->Delete(ctx, v8::String::NewFromUtf8Literal(iso, GcScheduler::kGcGlobal));  // --expose-gc-as is process-wide (js/gc.h)
    iso->AddMessageListener([](v8::Local<v8::Message> msg, v8::Local<v8::Value>) { v8::Isolate* i = v8::Isolate::GetCurrent(); v8::HandleScope h(i); JS_LOG(ANDROID_LOG_ERROR, "[worker] uncaught %s (%s:%d)", Engine::toStdString(i, msg->Get()).c_str(), Engine::toStdString(i, msg->GetScriptResourceName()).c_str(), msg->GetLineNumber(i->GetCurrentContext()).FromMaybe(0)); });
    installConsole(ctx, nullptr);
    v8::Local<v8::External> ext = newExternal(iso, &wc);
    v8::Local<v8::Object> n = v8::Object::New(iso);
    bind::fn(ctx, n, "postMessage", wPostMessage, ext); bind::fn(ctx, n, "onMessage", wOnMessage, ext); bind::fn(ctx, n, "setTimer", wSetTimer, ext); bind::fn(ctx, n, "clearTimer", wClearTimer, ext);
    bind::fn(ctx, n, "now", wNow); bind::fn(ctx, n, "log", wLog); bind::fn(ctx, n, "assetRead", wAssetRead); bind::fn(ctx, n, "assetMime", wAssetMime); bind::fn(ctx, n, "close", wClose, ext); bind::fn(ctx, n, "fetch", wFetch, ext); bind::fn(ctx, n, "onRejection", wOnRejection, ext);
    v8::Local<v8::Object> nested = bind::obj(ctx, n, "worker");
    bind::fn(ctx, nested, "spawn", wSpawn, ext); bind::fn(ctx, nested, "post", wPost, ext); bind::fn(ctx, nested, "terminate", wTerminate, ext);
    bind::fn(ctx, nested, "onMessage", wChildMessage, ext); bind::fn(ctx, nested, "onError", wChildError, ext); installBlobStore(ctx, nested);
    bind::setNum(ctx, n, "workerId", id); clone::install(ctx, n);
    bind::fn(ctx, n, "randomFill", nativeRandomFill);  // crypto, as on the page (js/natives.h)
    bind::setStr(ctx, n, "url", url); bind::setStr(ctx, n, "origin", g_svc->config->at("web").s("origin", "https://app.local")); bind::setStr(ctx, n, "userAgent", "webxr-host worker");
    bind::setBool(ctx, n, "crossOriginIsolated", g_svc->config->at("web").bo("crossOriginIsolated", false));
    {  // web.remote: the same-origin prefixes fetched from the network, as in the page (fetch/index.js)
      const Json& remote = g_svc->config->at("web").at("remote");
      v8::Local<v8::Array> list = v8::Array::New(iso); uint32_t k = 0;
      if (remote.type == Json::Array) for (const Json& p : remote.arr) if (p.type == Json::String) list->Set(ctx, k++, bind::str(iso, p.str)).Check();
      bind::set(ctx, n, "remote", list);
    }
    if (hasInit) { v8::Local<v8::Value> v; if (deserialize(iso, ctx, init).ToLocal(&v)) bind::set(ctx, n, "init", v); init = Msg(); }
    installWasmInterp(ctx, n, *g_svc);
#ifdef HOST_V8_INTL
    intl::install(ctx, n);  // the locale navigator.language names (host.json js.intl)
#endif
#ifdef HOST_HAS_STORAGE
    installStorage(ctx, n, *g_svc);  // IndexedDB + Cache API in workers too (WP-26; nothing unless host.json storage asks)
#endif
    ctx->Global()->Set(ctx, bind::str(iso, "__native"), n).Check();
    // The worker prelude (bundled into assets/host-worker.js by runtime/build.mjs, or the flavour spawn named) then the user script.
    std::string preludeSrc; if (!g_svc->assets->read(prelude, preludeSrc)) HOST_LOGW("assets/%s missing", prelude.c_str());
    v8::TryCatch tc(iso);
    auto runClassic = [&](const std::string& src, const std::string& name) {
      v8::ScriptOrigin o = HOST_SCRIPT_ORIGIN(iso, bind::str(iso, name));
      const std::string key = cacheKey(name, src); v8::ScriptCompiler::CachedData* cd = cacheLoad(key, src);
      v8::ScriptCompiler::Source compiled(bind::str(iso, src), o, cd); v8::Local<v8::Script> s;
      if (!v8::ScriptCompiler::Compile(ctx, &compiled, cd ? v8::ScriptCompiler::kConsumeCodeCache : v8::ScriptCompiler::kNoCompileOptions).ToLocal(&s)) return;
      cacheCompiled(iso, key, src, compiled, cd, s->GetUnboundScript());
      (void)s->Run(ctx);
    };
    if (!preludeSrc.empty()) runClassic(preludeSrc, prelude);
    // Module workers read import.meta.url (Havok locates its wasm beside the worker script).
    iso->SetHostInitializeImportMetaObjectCallback([](v8::Local<v8::Context> ctx, v8::Local<v8::Module> m, v8::Local<v8::Object> meta) {
      v8::Isolate* i = isolateOf(ctx); std::string found = t_mods ? t_mods->origin + "/" : "";
      if (t_mods) for (auto& e : t_mods->mods) if (e.second.Get(i) == m) { found = e.first; break; }
      bind::setStr(ctx, meta, "url", found); bind::set(ctx, meta, "env", v8::Object::New(i));
    });
    // terminate() during the prelude ends it with V8's termination exception; the script then never starts.
    if (!stop && isModule) {
      v8::Local<v8::Module> m; v8::Local<v8::Value> done;
      if (workerLoadModule(iso, ctx, url, &source).ToLocal(&m) && m->InstantiateModule(ctx, workerResolve).FromMaybe(false) && m->Evaluate(ctx).ToLocal(&done) && done->IsPromise()) {
        // A module's evaluation error rejects the promise Evaluate returns instead of throwing: report it as a classic script's.
        iso->PerformMicrotaskCheckpoint(); auto p = done.As<v8::Promise>();
        if (p->State() == v8::Promise::kRejected && !stop) errorUp(this, Engine::toStdString(iso, p->Result()));
      }
    } else if (!stop) runClassic(source, url);
    // terminate() while the script runs ends it the same way: not an error the page sees.
    if (tc.HasCaught() && !tc.HasTerminated() && !stop) errorUp(this, Engine::toStdString(iso, tc.Exception()));
    if (cache.cc && !cache.uncached.empty()) loop.setTimer(kWorkerCacheDelayMs, false, [this] { cacheSave(iso); });
    iso->PerformMicrotaskCheckpoint();
    while (!stop) {
      std::vector<Msg> in; { std::lock_guard<std::mutex> g(mu); in.swap(inbox); }
      for (auto& m : in) {
        if (stop) break;  // terminate() or close(): the rest of the inbox is not run
        if (wc.onmessage.IsEmpty()) continue; v8::HandleScope h2(iso); v8::TryCatch t2(iso); v8::Local<v8::Value> v;
        if (deserialize(iso, ctx, m).ToLocal(&v)) { v8::Local<v8::Value> argv[1] = {v}; (void)wc.onmessage.Get(iso)->Call(ctx, ctx->Global(), 1, argv); }
        if (t2.HasCaught() && !t2.HasTerminated()) errorUp(this, Engine::toStdString(iso, t2.Exception())); iso->PerformMicrotaskCheckpoint();
      }
      if (stop) break;
      double next = loop.runOnce(&stop); iso->PerformMicrotaskCheckpoint();
      while (v8::platform::PumpMessageLoop(Engine::platform(), iso, v8::platform::MessageLoopBehavior::kDoNotWait)) {}
      bool more; { std::lock_guard<std::mutex> g(mu); more = !inbox.empty(); }
      if (!more && !stop) { double wait = next < 0 ? 2 : std::min(next, 2.0); std::this_thread::sleep_for(std::chrono::microseconds((int)(wait * 1000))); }
    }
    { auto children = takeTree(id, 0, false); endAll(children); }  // a closed or terminated worker's workers end with it
    { std::lock_guard<std::mutex> g(alive->mu); alive->w = nullptr; }  // a fetch that completes from now on posts nothing
    this->wc = nullptr;
    loop.clear();  // its timers' and tasks' callbacks hold handles into this isolate: dropped while it is still up
    uninstallWasmInterp();  // its wasm instances and modules (the isolate still up: their handles reset here)
    wc.rejections.detach(); cache.uncached.clear(); t_cache = nullptr;
    wc.onmessage.Reset(); wc.childMessage.Reset(); wc.childError.Reset(); wc.fetches.clear(); wc.ctx.Reset(); mods.mods.clear(); t_mods = nullptr;
  }
  { std::lock_guard<std::mutex> g(isoMu); live = false; }
  iso->Dispose(); iso = nullptr;
  done = true;
}

// ---- blob: URLs of scripts, shared by every realm ----
// A browser's workers share their origin's blob URL store: a page mints a URL for a worker script and posts it to a
// worker, which starts a worker of its own from it (Emscripten's and ffmpeg.wasm's thread pools). Here each realm has
// its own store (fetch/index.js), so the bytes of script blobs (fetch/index.js decides which) are also kept here, by
// URL, until revokeObjectURL: blobPut(url, bytes), blobGet(url) -> ArrayBuffer | null, blobDel(url).
std::mutex g_blobMu; std::map<std::string, std::string> g_blobUrls;
void blobPut(const v8::FunctionCallbackInfo<v8::Value>& a) {
  bind::Bytes b = bind::bytes(a[1]); if (!b.ok) return;
  std::lock_guard<std::mutex> g(g_blobMu); g_blobUrls[bind::string(a, 0)].assign((const char*)b.data, b.len);
}
void blobGet(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate(); std::lock_guard<std::mutex> g(g_blobMu);
  auto it = g_blobUrls.find(bind::string(a, 0)); if (it == g_blobUrls.end()) { a.GetReturnValue().SetNull(); return; }
  auto store = v8::ArrayBuffer::NewBackingStore(iso, it->second.size()); if (!it->second.empty()) memcpy(store->Data(), it->second.data(), it->second.size());
  a.GetReturnValue().Set(v8::ArrayBuffer::New(iso, std::move(store)));
}
void blobDel(const v8::FunctionCallbackInfo<v8::Value>& a) { std::lock_guard<std::mutex> g(g_blobMu); g_blobUrls.erase(bind::string(a, 0)); }
void installBlobStore(v8::Local<v8::Context> ctx, v8::Local<v8::Object> w) { bind::fn(ctx, w, "blobPut", blobPut); bind::fn(ctx, w, "blobGet", blobGet); bind::fn(ctx, w, "blobDel", blobDel); }

// ---- host-side __native.worker ----
constexpr size_t kMaxWorkers = 64;  // each isolate reserves a 4 GB pointer cage; a runaway spawn loop must fail loudly, not abort in Isolate::New
// spawn(source, url, isModule, {prelude, init}?) -> id, from the page (parent 0) or a worker (its id).
void spawnFrom(const v8::FunctionCallbackInfo<v8::Value>& a, int parent) {
  v8::Isolate* iso = a.GetIsolate();
  auto w = std::make_unique<Worker>(); w->source = bind::string(a, 0); w->url = bind::string(a, 1); w->isModule = bind::boolean(a, 2); w->parent = parent;
  w->heapLimit = (size_t)std::max(16.0, g_svc->config->at("js").n("workerHeapMB", 512)) << 20;
  if (a.Length() > 3 && a[3]->IsObject()) {
    v8::Local<v8::Context> ctx = iso->GetCurrentContext(); auto o = a[3].As<v8::Object>(); v8::Local<v8::Value> v;
    if (o->Get(ctx, bind::str(iso, "prelude")).ToLocal(&v) && v->IsString()) {
      std::string p = Engine::toStdString(iso, v);  // one of the runtime's own bundles at the assets root, nothing else
      if (p.rfind("host-", 0) != 0 || p.size() < 9 || p.compare(p.size() - 3, 3, ".js") != 0 || p.find_first_of("/\\") != std::string::npos) return bind::throwType(iso, "Worker: bad prelude");
      w->prelude = p;
    }
    if (o->Get(ctx, bind::str(iso, "init")).ToLocal(&v) && !v->IsUndefined()) { if (!serialize(iso, ctx, v, v8::Undefined(iso), w->init)) return; w->hasInit = true; }
  }
  std::vector<std::unique_ptr<Worker>> finished;
  struct Reap { std::vector<std::unique_ptr<Worker>>& v; ~Reap() { endAll(v); } } reap{finished};  // joined after g_mu is released
  std::lock_guard<std::mutex> g(g_mu);
  finished = takeFinishedLocked();
  if (g_workers.size() >= kMaxWorkers) { HOST_LOGE("worker spawn refused: %zu live workers", g_workers.size()); return bind::throwType(iso, "Worker: too many live workers"); }
  if (parent) { auto it = g_workers.find(parent); if (it == g_workers.end() || it->second->stop) return bind::throwType(iso, "Worker: the spawning worker is ending"); }
  w->id = g_nextId++; w->alive->w = w.get(); Worker* raw = w.get(); int id = w->id; g_workers[id] = std::move(w);
  raw->thread = std::thread([raw] { raw->run(); });
  a.GetReturnValue().Set(id);
  if (parent) HOST_LOGI("worker %d spawned by worker %d (%s, %zu bytes)", id, parent, raw->url.c_str(), raw->source.size());
  else HOST_LOGI("worker %d spawned (%s, %zu bytes)", id, raw->url.c_str(), raw->source.size());
}
// post(id, message, transfer): only to a worker this one (the page: 0) spawned.
void postFrom(const v8::FunctionCallbackInfo<v8::Value>& a, int parent) {
  int id = bind::i32(a, 0);
  { std::lock_guard<std::mutex> g(g_mu); auto it = g_workers.find(id); if (it == g_workers.end() || it->second->parent != parent) return; }
  v8::Isolate* iso = a.GetIsolate(); Msg m; if (!serialize(iso, iso->GetCurrentContext(), a[1], a.Length() > 2 ? a[2] : v8::Local<v8::Value>(v8::Undefined(iso)), m)) return;
  std::lock_guard<std::mutex> g(g_mu); auto it = g_workers.find(id); if (it == g_workers.end()) return;  // terminated while the message was cloned
  std::lock_guard<std::mutex> g2(it->second->mu); it->second->inbox.push_back(std::move(m));
}
void spawn(const v8::FunctionCallbackInfo<v8::Value>& a) { spawnFrom(a, 0); }
void post(const v8::FunctionCallbackInfo<v8::Value>& a) { postFrom(a, 0); }
void terminate(const v8::FunctionCallbackInfo<v8::Value>& a) { terminateFrom(bind::i32(a, 0), 0); }
void onMessage(const v8::FunctionCallbackInfo<v8::Value>& a) { if (a[0]->IsFunction()) g_onMessage.Reset(a.GetIsolate(), a[0].As<v8::Function>()); }
void onError(const v8::FunctionCallbackInfo<v8::Value>& a) { if (a[0]->IsFunction()) g_onError.Reset(a.GetIsolate(), a[0].As<v8::Function>()); }

// ---- __native.worker.registry (WP-27, host.json web.serviceWorker): the service-worker registrations, one small JSON
// file in the app's files dir that the runtime reads at start and rewrites when a registration changes (never per frame).
std::string registryPath() { return g_svc->filesDir + "/service-workers.json"; }
void registryLoad(const v8::FunctionCallbackInfo<v8::Value>& a) {
  std::ifstream f(fsPath(registryPath()), std::ios::binary); if (!f) { a.GetReturnValue().SetNull(); return; }
  std::stringstream ss; ss << f.rdbuf(); a.GetReturnValue().Set(bind::str(a.GetIsolate(), ss.str()));
}
void registrySave(const v8::FunctionCallbackInfo<v8::Value>& a) {
  std::string text = bind::string(a, 0), path = registryPath(), tmp = path + ".tmp";
  { std::ofstream f(fsPath(tmp), std::ios::binary | std::ios::trunc); f << text; if (!f) { HOST_LOGW("service workers: cannot write %s", tmp.c_str()); a.GetReturnValue().Set(false); return; } }
  std::error_code ec; std::filesystem::rename(fsPath(tmp), fsPath(path), ec);  // replaces the old file atomically
  if (ec) HOST_LOGW("service workers: save failed: %s", ec.message().c_str());
  a.GetReturnValue().Set(!ec);
}
}  // namespace

void shutdownWorkers() {
  std::vector<std::unique_ptr<Worker>> all;
  { std::lock_guard<std::mutex> g(g_mu); for (auto& [id, w] : g_workers) all.push_back(std::move(w)); g_workers.clear(); }
  endAll(all);  // a worker still ending its own children joins those itself: they left the registry with it
  g_onMessage.Reset(); g_onError.Reset();
}

void installWorkers(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc) {
  g_svc = &svc; v8::Local<v8::Object> w = bind::obj(ctx, native, "worker");
  bind::fn(ctx, w, "spawn", spawn); bind::fn(ctx, w, "post", post); bind::fn(ctx, w, "terminate", terminate); bind::fn(ctx, w, "onMessage", onMessage); bind::fn(ctx, w, "onError", onError);
  installBlobStore(ctx, w);
  if (svc.config->at("web").bo("serviceWorker", false)) { v8::Local<v8::Object> r = bind::obj(ctx, w, "registry"); bind::fn(ctx, r, "load", registryLoad); bind::fn(ctx, r, "save", registrySave); }
}

}  // namespace host
