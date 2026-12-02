#include "js/engine.h"
#include "core/log.h"
#include "js/gc.h"
#include "js/v8compat.h"
#include "js/code_cache.h"

namespace host {

std::unique_ptr<v8::Platform> Engine::platform_;
std::string Engine::snapshot_;
v8::StartupData Engine::startup_;

namespace {
thread_local Rejections* t_rejections = nullptr;  // the isolate on this thread (the page's on the host thread, one per worker thread)
}  // namespace

void Rejections::attach(v8::Isolate* iso, v8::Local<v8::Context> ctx, const char* logPrefix) {
  iso_ = iso; ctx_.Reset(iso, ctx); prefix_ = logPrefix; t_rejections = this;
  iso->SetPromiseRejectCallback(onReject);
  iso->AddMicrotasksCompletedCallback(onCheckpoint, this);
}

void Rejections::detach() {
  if (!iso_) return;
  iso_->RemoveMicrotasksCompletedCallback(onCheckpoint, this);
  pending_.clear(); notify_.clear(); outstanding_.clear(); handled_.clear(); hook_.Reset(); ctx_.Reset(); post_ = nullptr;
  if (t_rejections == this) t_rejections = nullptr;
  iso_ = nullptr;
}

void Rejections::setHook(v8::Local<v8::Function> hook, std::function<void(std::function<void()>)> post) { hook_.Reset(iso_, hook); post_ = std::move(post); }

// A rejection with no handler is held until the checkpoint ends: a handler attached in a later microtask takes it back
// off (an async function returning a promise that rejected synchronously adopts it one microtask later).
void Rejections::onReject(v8::PromiseRejectMessage m) {
  Rejections* r = t_rejections; if (!r || !r->iso_) return;
  v8::Isolate* iso = r->iso_; v8::HandleScope hs(iso);
  v8::Local<v8::Promise> p = m.GetPromise();
  if (m.GetEvent() == v8::kPromiseRejectWithNoHandler) {
    v8::Local<v8::Value> v = m.GetValue();
    r->pending_.push_back({v8::Global<v8::Promise>(iso, p), v8::Global<v8::Value>(iso, v.IsEmpty() ? v8::Undefined(iso).As<v8::Value>() : v)});
  } else if (m.GetEvent() == v8::kPromiseHandlerAddedAfterReject) {
    for (auto* list : {&r->pending_, &r->notify_})
      for (size_t i = 0; i < list->size(); ++i) if ((*list)[i].promise == p) { list->erase(list->begin() + (long)i); return; }
    for (size_t i = 0; i < r->outstanding_.size(); ++i)
      if (r->outstanding_[i] == p) { r->outstanding_.erase(r->outstanding_.begin() + (long)i); r->handled_.emplace_back(iso, p); r->schedule(); return; }
  }
}

void Rejections::onCheckpoint(v8::Isolate*, void* self) {
  auto* r = (Rejections*)self; if (r->pending_.empty()) return;
  for (auto& e : r->pending_) r->notify_.push_back(std::move(e));
  r->pending_.clear();
  r->schedule();
}

void Rejections::schedule() {
  if (posted_) return;
  if (!post_) { flush(); return; }  // no hook yet: log at once, as before the runtime is up
  posted_ = true; post_([this] { flush(); });
}

bool Rejections::call(const char* type, v8::Local<v8::Promise> p, v8::Local<v8::Value> reason) {
  if (hook_.IsEmpty()) return false;
  v8::Local<v8::Context> ctx = ctx_.Get(iso_); v8::TryCatch tc(iso_);
  v8::Local<v8::Value> argv[3] = {v8::String::NewFromUtf8(iso_, type).ToLocalChecked(), p, reason}, ret;
  if (!hook_.Get(iso_)->Call(ctx, ctx->Global(), 3, argv).ToLocal(&ret)) {
    if (tc.HasCaught() && !tc.HasTerminated()) JS_LOG(ANDROID_LOG_ERROR, "%s%s listener: %s", prefix_, type, Engine::toStdString(iso_, tc.Exception()).c_str());
    return false;
  }
  return ret->IsTrue();
}

void Rejections::log(v8::Local<v8::Context> ctx, v8::Local<v8::Value> v) {
  std::string text = v.IsEmpty() ? "?" : Engine::toStdString(iso_, v);
  if (!v.IsEmpty() && v->IsObject()) {
    v8::TryCatch tc(iso_);
    auto s = v.As<v8::Object>()->Get(ctx, v8::String::NewFromUtf8Literal(iso_, "stack"));
    if (!s.IsEmpty() && s.ToLocalChecked()->IsString()) text = Engine::toStdString(iso_, s.ToLocalChecked());
  }
  JS_LOG(ANDROID_LOG_ERROR, "%sUnhandled promise rejection: %s", prefix_, text.c_str());
}

// HTML's "notify about rejected promises", as a task. A checkpoint the host runs between tasks (Engine::pump) has no
// context entered, so this enters the isolate's own (V8 15.6 on the mac host crashed in ToString without one).
void Rejections::flush() {
  posted_ = false;
  if (!iso_) return;
  v8::HandleScope hs(iso_); v8::Local<v8::Context> ctx = ctx_.Get(iso_); v8::Context::Scope cs(ctx);
  std::vector<Entry> list = std::move(notify_); notify_.clear();
  for (auto& e : list) {
    v8::Local<v8::Promise> p = e.promise.Get(iso_);
    if (p->HasHandler()) continue;  // handled while the task waited
    v8::Local<v8::Value> reason = e.reason.Get(iso_);
    if (!call("unhandledrejection", p, reason)) log(ctx, reason);
    if (!hook_.IsEmpty() && !p->HasHandler()) { outstanding_.emplace_back(iso_, p); outstanding_.back().SetWeak(); }  // a listener may have handled it
  }
  std::vector<v8::Global<v8::Promise>> handled = std::move(handled_); handled_.clear();
  for (auto& h : handled) { v8::Local<v8::Promise> p = h.Get(iso_); call("rejectionhandled", p, p->Result()); }
  for (size_t i = 0; i < outstanding_.size();) { if (outstanding_[i].IsEmpty()) { outstanding_[i] = std::move(outstanding_.back()); outstanding_.pop_back(); } else ++i; }
}

v8::Platform* Engine::platform() { return platform_.get(); }

bool Engine::initPlatform(std::string snapshot, const std::string& flags) {
  if (platform_) return true;
  snapshot_ = std::move(snapshot);
  if (!snapshot_.empty()) { startup_.data = snapshot_.data(); startup_.raw_size = (int)snapshot_.size(); v8::V8::SetSnapshotDataBlob(&startup_); }
  else HOST_LOGI("snapshot: the one built into V8");  // every V8 the hosts ship carries its startup snapshot
  // Pointer compression and 31-bit smis are build-time. Flags before Initialize:
  //  --turbo-fast-api-calls  (on by default since V8 12; set anyway) lets TurboFan call the WebGL binding's
  //    v8::CFunction twins (host/gl/webgl_bind.gen.cpp) straight from optimized JS, skipping the
  //    FunctionCallbackInfo / HandleScope / exit-frame of a regular API call (apps/gl-bench measures
  //    it). Set first so host.json's gc.flags can turn it off again ("--no-turbo-fast-api-calls").
  v8::V8::SetFlagsFromString("--turbo-fast-api-calls");
  if (!flags.empty()) { v8::V8::SetFlagsFromString(flags.c_str(), flags.size()); HOST_LOGI("V8 flags: %s", flags.c_str()); }
  // Idle tasks on: the host hands V8 the slack after each frame submit (v8::platform::RunIdleTasks, js/gc.cpp).
  platform_ = v8::platform::NewDefaultPlatform(2, v8::platform::IdleTaskSupport::kEnabled);
  v8::V8::InitializePlatform(platform_.get());
  if (!v8::V8::Initialize()) { HOST_LOGE("V8::Initialize failed"); return false; }
  HOST_LOGI("V8 %s", v8::V8::GetVersion());
  return true;
}

// ONE allocator for the host isolate and every worker: an ArrayBuffer transferred between isolates
// carries its BackingStore across, and that store is freed through the allocator that made it —
// a per-worker allocator deleted with the worker crashed the host isolate's Dispose (double free
// in ~BackingStore at exit). Never deleted.
v8::ArrayBuffer::Allocator* Engine::sharedAllocator() { static v8::ArrayBuffer::Allocator* a = v8::ArrayBuffer::Allocator::NewDefaultAllocator(); return a; }

void Engine::shutdownPlatform() { if (!platform_) return; v8::V8::Dispose(); v8::V8::DisposePlatform(); platform_.reset(); }

bool Engine::create(const v8::ResourceConstraints* rc) {
  allocator_ = Engine::sharedAllocator();
  v8::Isolate::CreateParams params; params.array_buffer_allocator = allocator_;
  if (rc) params.constraints = *rc;
  isolate_ = v8::Isolate::New(params);
  if (!isolate_) { HOST_LOGE("Isolate::New failed"); return false; }
  // The JS thread stays entered for the isolate's whole life: timers, net replies and platform
  // callbacks run off the loop without a scope of their own, and V8 falls back to
  // Isolate::Current() on paths like BytecodeArrayIterator (SIGSEGV at 0xe8a8 on the first big compile).
  // Entered before anything is registered on it: V8 15 allocates the listener list in the current isolate.
  isolate_->Enter();
  isolate_->SetMicrotasksPolicy(v8::MicrotasksPolicy::kExplicit);
  isolate_->SetCaptureStackTraceForUncaughtExceptions(true, 20);
  isolate_->AddMessageListenerWithErrorLevel([](v8::Local<v8::Message> msg, v8::Local<v8::Value> data) {
    v8::Isolate* iso = v8::Isolate::GetCurrent(); v8::HandleScope hs(iso);
    std::string text = Engine::toStdString(iso, msg->Get());
    std::string file = msg->GetScriptResourceName().IsEmpty() ? "?" : Engine::toStdString(iso, msg->GetScriptResourceName());
    int line = msg->GetLineNumber(iso->GetCurrentContext()).FromMaybe(0);
    std::string stack; v8::Local<v8::StackTrace> st = msg->GetStackTrace();
    if (!st.IsEmpty()) for (int i = 0; i < st->GetFrameCount(); ++i) { auto f = st->GetFrame(iso, i); char b[512]; snprintf(b, sizeof b, "\n    at %s (%s:%d:%d)", f->GetFunctionName().IsEmpty() ? "<anon>" : Engine::toStdString(iso, f->GetFunctionName()).c_str(), f->GetScriptName().IsEmpty() ? "?" : Engine::toStdString(iso, f->GetScriptName()).c_str(), f->GetLineNumber(), f->GetColumn()); stack += b; }
    JS_LOG(ANDROID_LOG_ERROR, "Uncaught %s (%s:%d)%s", text.c_str(), file.c_str(), line, stack.c_str());
  }, v8::Isolate::kMessageError | v8::Isolate::kMessageWarning);
  // The page thread may not block: Atomics.wait throws there, as on a browser's main thread (workers may wait).
  isolate_->SetAllowAtomicsWait(false);
  isolate_->AddNearHeapLimitCallback(nearHeapLimit, this);
  v8::HandleScope hs(isolate_);
  v8::Local<v8::Context> ctx = v8::Context::New(isolate_);
  context_.Reset(isolate_, ctx);
  rejections_.attach(isolate_, ctx, "");
  // --expose-gc-as (GcScheduler) installs the gc extension on every context; the host calls the C++ API, the page
  // must not see an extra global.
  { v8::Context::Scope cs(ctx); (void)ctx->Global()->Delete(ctx, v8::String::NewFromUtf8Literal(isolate_, GcScheduler::kGcGlobal)); }
  return true;
}

// The heap near its limit: raised once by a quarter, with the heap's numbers in the log, so a page that overshoots
// briefly lives on (and says so); at the raised limit V8's out-of-memory abort follows.
size_t Engine::nearHeapLimit(void* self, size_t current, size_t initial) {
  auto* e = (Engine*)self; v8::HeapStatistics hs; e->isolate_->GetHeapStatistics(&hs);
  if (!e->heapRaised_) {
    e->heapRaised_ = true; const size_t raised = current + current / 4;
    HOST_LOGE("JS heap near its limit: used %.1f MB of %.1f MB (limit %.1f MB, initial %.1f MB), external %.1f MB, malloced %.1f MB; raising the limit once to %.1f MB",
              hs.used_heap_size() / 1048576.0, hs.total_heap_size() / 1048576.0, current / 1048576.0, initial / 1048576.0, hs.external_memory() / 1048576.0, hs.malloced_memory() / 1048576.0, raised / 1048576.0);
    return raised;
  }
  HOST_LOGE("JS heap at its raised limit (%.1f MB, used %.1f MB): out of memory follows", current / 1048576.0, hs.used_heap_size() / 1048576.0);
  return current;
}

void Engine::destroy() {
  if (!isolate_) return;
  { v8::HandleScope hs(isolate_); rejections_.detach(); }
  context_.Reset();
  isolate_->Exit();
  isolate_->Dispose(); isolate_ = nullptr;
  allocator_ = nullptr;
}

std::string Engine::toStdString(v8::Isolate* iso, v8::Local<v8::Value> v) {
  if (v.IsEmpty()) return {};
  v8::String::Utf8Value s(iso, v); return s.length() ? std::string(*s, s.length()) : std::string();
}

void Engine::reportException(v8::TryCatch& tc) {
  v8::HandleScope hs(isolate_);
  v8::Local<v8::Message> msg = tc.Message();
  std::string text = toStdString(isolate_, tc.Exception());
  v8::Local<v8::Value> st; if (tc.StackTrace(context()).ToLocal(&st) && st->IsString()) text = toStdString(isolate_, st);
  if (!msg.IsEmpty()) { std::string file = toStdString(isolate_, msg->GetScriptResourceName()); int line = msg->GetLineNumber(context()).FromMaybe(0); JS_LOG(ANDROID_LOG_ERROR, "Exception at %s:%d: %s", file.c_str(), line, text.c_str()); }
  else JS_LOG(ANDROID_LOG_ERROR, "Exception: %s", text.c_str());
}

bool Engine::run(const std::function<void(v8::Isolate*, v8::Local<v8::Context>)>& f) {
  v8::Isolate::Scope is(isolate_); v8::HandleScope hs(isolate_);
  v8::Local<v8::Context> ctx = context(); v8::Context::Scope cs(ctx);
  v8::TryCatch tc(isolate_);
  f(isolate_, ctx);
  if (tc.HasCaught()) { reportException(tc); return false; }
  return true;
}

bool Engine::runScript(const std::string& source, const std::string& name, CodeCache* cache) {
  return run([&](v8::Isolate* iso, v8::Local<v8::Context> ctx) {
    v8::ScriptOrigin origin = HOST_SCRIPT_ORIGIN(iso, v8::String::NewFromUtf8(iso, name.c_str()).ToLocalChecked());
    v8::Local<v8::String> src = v8::String::NewFromUtf8(iso, source.data(), v8::NewStringType::kNormal, (int)source.size()).ToLocalChecked();
    v8::Local<v8::Script> script;
    if (cache && cache->enabled()) {
      v8::ScriptCompiler::CachedData* cached = cache->load(name, source);
      v8::ScriptCompiler::Source s(src, origin, cached);
      if (!v8::ScriptCompiler::Compile(ctx, &s, cached ? v8::ScriptCompiler::kConsumeCodeCache : v8::ScriptCompiler::kNoCompileOptions).ToLocal(&script)) return;
      const bool rejected = cached && s.GetCachedData()->rejected;
      cache->counted(cached, rejected);
      if (rejected) HOST_LOGI("code cache: rejected for %s, compiling afresh", name.c_str());
      if (!cached || rejected) { cache_ = cache; uncached_.push_back({v8::Global<v8::UnboundScript>(iso, script->GetUnboundScript()), name, CodeCache::hash(source), source.size()}); }
    } else if (!v8::Script::Compile(ctx, src, &origin).ToLocal(&script)) return;
    (void)script->Run(ctx);
  });
}

bool Engine::saveCodeCacheStep(size_t& bytes) {
  if (!cache_ || uncached_.empty()) return false;
  v8::Isolate::Scope is(isolate_); v8::HandleScope hs(isolate_);
  Uncached u = std::move(uncached_.back()); uncached_.pop_back();
  std::unique_ptr<v8::ScriptCompiler::CachedData> data(v8::ScriptCompiler::CreateCodeCache(u.script.Get(isolate_)));
  if (data) { bytes += (size_t)data->length; HOST_LOGI("code cache: %s, %d KB", u.name.c_str(), data->length / 1024); cache_->store(u.name, u.hash, u.len, std::move(data)); }
  return true;
}

void Engine::pump() {
  v8::Isolate::Scope is(isolate_); v8::HandleScope hs(isolate_);
  isolate_->PerformMicrotaskCheckpoint();
  while (v8::platform::PumpMessageLoop(platform_.get(), isolate_, v8::platform::MessageLoopBehavior::kDoNotWait)) {}
}

}  // namespace host
