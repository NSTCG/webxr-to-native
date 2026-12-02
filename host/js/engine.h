#pragma once
// V8 embedding: platform, isolate, the main context, error reporting, the
// microtask checkpoint and the platform message pump. One Engine per process
// (workers create their own isolates through the same helpers, WP-06).
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <v8.h>
#include <libplatform/libplatform.h>

namespace host {

class CodeCache;

// HTML's tracking of rejected promises for one isolate (the page's or a worker's), on that isolate's thread: at the end
// of each microtask checkpoint the promises rejected without a handler are noted, and a task then fires
// `unhandledrejection` (cancelable) for each that still has none, through the JS hook the runtime registers
// (__native.onRejection); one nobody prevented is logged as before. A handler attached to one of those later queues
// `rejectionhandled`. Until the hook is there (the prelude still loading) the rejections are only logged.
class Rejections {
 public:
  void attach(v8::Isolate* iso, v8::Local<v8::Context> ctx, const char* logPrefix);  // on the isolate's thread
  // hook(type, promise, reason) -> true when the event's default was prevented; post queues a task on the isolate's loop.
  void setHook(v8::Local<v8::Function> hook, std::function<void(std::function<void()>)> post);
  void detach();  // releases the handles: before the isolate goes

 private:
  static void onReject(v8::PromiseRejectMessage m);
  static void onCheckpoint(v8::Isolate* iso, void* self);
  void schedule();
  void flush();
  bool call(const char* type, v8::Local<v8::Promise> p, v8::Local<v8::Value> reason);
  void log(v8::Local<v8::Context> ctx, v8::Local<v8::Value> reason);
  struct Entry { v8::Global<v8::Promise> promise; v8::Global<v8::Value> reason; };
  v8::Isolate* iso_ = nullptr; v8::Global<v8::Context> ctx_; v8::Global<v8::Function> hook_; const char* prefix_ = "";
  std::function<void(std::function<void()>)> post_; bool posted_ = false;
  std::vector<Entry> pending_;               // rejected without a handler during this checkpoint
  std::vector<Entry> notify_;                // waiting for the task that fires unhandledrejection
  std::vector<v8::Global<v8::Promise>> outstanding_;  // notified and still unhandled (weak: a collected one drops out)
  std::vector<v8::Global<v8::Promise>> handled_;      // notified, then given a handler: rejectionhandled pending
};

class Engine {
 public:
  // snapshot: contents of snapshot_blob.bin (kept alive by the engine). flags: V8 flags, set before
  // V8::Initialize (GcScheduler::v8Flags). The platform runs with idle-task support (GcScheduler::idleUntil).
  static bool initPlatform(std::string snapshot, const std::string& flags = std::string());
  static void shutdownPlatform();
  static v8::ArrayBuffer::Allocator* sharedAllocator();
  static v8::Platform* platform();

  bool create(const v8::ResourceConstraints* rc = nullptr);  // isolate + context; rc: heap sizing (main isolate)
  void destroy();
  v8::Isolate* isolate() const { return isolate_; }
  v8::Local<v8::Context> context() const { return context_.Get(isolate_); }

  // Compile+run a classic script. Returns false and logs on exception.
  bool runScript(const std::string& source, const std::string& name, CodeCache* cache = nullptr);
  // One of the scripts runScript compiled without a usable cache into the cache (call after warm-up, once per frame;
  // CodeCachePasses). bytes: its size added. False: none left.
  bool saveCodeCacheStep(size_t& bytes);
  Rejections& rejections() { return rejections_; }
  // Run f inside isolate/handle/context scopes with a TryCatch; reports exceptions.
  bool run(const std::function<void(v8::Isolate*, v8::Local<v8::Context>)>& f);
  void pump();                   // microtask checkpoint + platform message loop
  void reportException(v8::TryCatch& tc);
  static std::string toStdString(v8::Isolate* iso, v8::Local<v8::Value> v);

 private:
  v8::Isolate* isolate_ = nullptr;
  CodeCache* cache_ = nullptr; struct Uncached { v8::Global<v8::UnboundScript> script; std::string name; uint64_t hash; size_t len; }; std::vector<Uncached> uncached_;
  Rejections rejections_;
  bool heapRaised_ = false;
  static size_t nearHeapLimit(void* self, size_t current, size_t initial);
  v8::Global<v8::Context> context_;
  v8::ArrayBuffer::Allocator* allocator_ = nullptr;
  static std::unique_ptr<v8::Platform> platform_;
  static std::string snapshot_;
  static v8::StartupData startup_;
};

}  // namespace host
