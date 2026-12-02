#pragma once
// V8 code caches for the page's and the workers' scripts: the bytecode V8 compiled for them, stored after the page
// has warmed up and handed back to the compiler on the next launch, so a cold start skips parsing and compiling
// megabytes of JS again (seconds of black screen on a jitless V8, hundreds of ms on the Quest). One file per script
// under <files>/code-cache, checked against the build (V8 version, V8 flags, the app build: an update never consumes
// a stale cache) and the source (hash and length). V8 checks its own version and flags too and rejects a cache that
// does not fit; a rejected one is compiled afresh and stored again.
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <v8.h>

namespace host {

class CodeCache {
 public:
  ~CodeCache();  // waits for the writes still queued
  // dir empty: off. build: what identifies this build of the app and the engine (host: V8 version, flags, the APK's
  // versionCode and install time); a cache written by another build is ignored.
  void init(const std::string& dir, const std::string& build);
  bool enabled() const { return !dir_.empty(); }
  // The cache for `name` if there is one for this source, for ScriptCompiler::Source (which then owns it). Any thread.
  v8::ScriptCompiler::CachedData* load(const std::string& name, const std::string& source);
  // After the compile: the cache load returned (null: none) and whether V8 rejected it. Counts for stats().
  void counted(const v8::ScriptCompiler::CachedData* had, bool rejected);
  // Queues the cache for the writer thread (the file write stays off the JS threads). sourceHash/Len: of the source.
  // Returns false when `name` was stored already in this run (pthread pools spawn the same worker script N times).
  bool store(const std::string& name, uint64_t sourceHash, size_t sourceLen, std::unique_ptr<v8::ScriptCompiler::CachedData> data);
  bool has(const std::string& name);  // stored already in this run: no need to serialize it again
  static uint64_t hash(const std::string& s);
  // The key for a script that has no stable URL (a blob: or data: worker): its source.
  static std::string sourceKey(const std::string& source);
  struct Stats { int hits = 0, misses = 0, rejected = 0, stored = 0; size_t bytesIn = 0, bytesOut = 0; };
  Stats stats() const;
  std::string statsJson() const;  // {"hits":..,"misses":..,"rejected":..,"stored":..,"inKB":..,"outKB":..}
  std::string statsLine() const;  // "3 hits (4120 KB), 1 miss, 0 rejected"
  // Waits up to timeoutMs for the queued writes to reach the disk (an app being paused may be killed next).
  // False: some still pending.
  bool drain(int timeoutMs);

 private:
  std::string path(const std::string& name) const;
  void writer();
  std::string dir_; uint64_t build_ = 0;
  std::atomic<int> hits_{0}, misses_{0}, rejected_{0}, stored_{0}; std::atomic<size_t> bytesIn_{0}, bytesOut_{0};
  struct Job { std::string name; uint64_t hash; uint64_t len; std::unique_ptr<v8::ScriptCompiler::CachedData> data; };
  std::mutex mu_; std::condition_variable cv_, idle_; std::deque<Job> jobs_; std::set<std::string> claimed_; bool stop_ = false, writing_ = false; std::thread thread_;
};

// When the caches are made: the scripts compiled without a usable cache are serialized once the page has warmed up
// (the functions it compiled while booting are then in them). Serializing is the JS thread's: tens of ms for a
// multi-MB bundle, a dropped frame or more on a headset. Two ways:
//   - saveAll(): every script left, at once, at a moment when no frame is being watched: the Android host calls it
//     when the immersive session loses focus (system menu, headset off), when the page is hidden, and when the app
//     pauses. A session that never loses focus is saved when the app leaves.
//   - frame(): the desktop hosts' timed passes, ONE script per frame after the frame's submit, at kFirst and again at
//     kSecond frames (the chunks a late dynamic import() loaded).
// step() serializes one script and returns false when none is left.
struct CodeCachePasses {
  static constexpr int kFirst = 600, kSecond = 3600;  // frames: 10 s and 60 s at 60 Hz
  int frames = 0; bool active = false; int pass = 0, scripts = 0; double ms = 0, maxMs = 0; size_t bytes = 0;
  // Call once per frame, after the submit. now(): ms. step(bytes&): one script serialized (its size added); false: none left.
  template <class Now, class Step> void frame(CodeCache* cc, Now now, Step step);
  // Serializes every script left now; `why` names the moment for the log.
  template <class Now, class Step> void saveAll(CodeCache* cc, Now now, Step step, const char* why);
};

}  // namespace host

#include "core/log.h"
template <class Now, class Step> void host::CodeCachePasses::frame(CodeCache* cc, Now now, Step step) {
  if (!cc || !cc->enabled()) return;
  ++frames;
  if (!active && (frames == kFirst || frames == kSecond)) { active = true; pass++; scripts = 0; ms = maxMs = 0; bytes = 0; }
  if (!active) return;
  const double t = now(); size_t b = 0; const bool did = step(b); const double d = now() - t;
  if (did) { scripts++; bytes += b; ms += d; if (d > maxMs) maxMs = d; return; }
  active = false;
  if (scripts) HOST_LOGI("code cache: pass %d serialized %d script%s, %zu KB in %.1f ms (the longest %.1f ms, one per frame); written off the JS thread",
                         pass, scripts, scripts == 1 ? "" : "s", bytes / 1024, ms, maxMs);
}
template <class Now, class Step> void host::CodeCachePasses::saveAll(CodeCache* cc, Now now, Step step, const char* why) {
  if (!cc || !cc->enabled()) return;
  int n = 0; size_t b = 0; const double t = now();
  while (step(b)) n++;
  if (n) HOST_LOGI("code cache: %d script%s serialized, %zu KB in %.1f ms (%s); written off the JS thread", n, n == 1 ? "" : "s", b / 1024, now() - t, why);
}
