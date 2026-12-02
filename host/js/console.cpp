#include "js/console.h"
#include "core/log.h"
#include "js/bind.h"
#include <atomic>
#include <map>
#include <memory>
#include <chrono>
namespace host { std::string Engine_toString(v8::Isolate* iso, v8::Local<v8::Value> v); }

namespace host {
namespace {
// What each console method does for logcat; every one of them is also V8's own (console.* in a V8 context), which
// it calls while DevTools is attached so the session gets Runtime.consoleAPICalled with live objects and the
// caller's stack (V8's console reports to the inspector; our native frame is not a JS frame, so the top frame
// DevTools shows is the page's call).
enum Kind { kLog, kAssert, kGroup, kGroupEnd, kCount, kCountReset, kTime, kTimeLog, kTimeEnd, kQuiet };
struct Method { const char* name; int level; Kind kind; };
const Method kMethods[] = {
  {"log", ANDROID_LOG_INFO, kLog}, {"info", ANDROID_LOG_INFO, kLog}, {"debug", ANDROID_LOG_DEBUG, kLog}, {"trace", ANDROID_LOG_DEBUG, kLog},
  {"warn", ANDROID_LOG_WARN, kLog}, {"error", ANDROID_LOG_ERROR, kLog}, {"assert", ANDROID_LOG_ERROR, kAssert},
  {"table", ANDROID_LOG_INFO, kLog}, {"dir", ANDROID_LOG_INFO, kLog}, {"dirxml", ANDROID_LOG_INFO, kLog},
  {"group", ANDROID_LOG_INFO, kGroup}, {"groupCollapsed", ANDROID_LOG_INFO, kGroup}, {"groupEnd", ANDROID_LOG_INFO, kGroupEnd},
  {"count", ANDROID_LOG_INFO, kCount}, {"countReset", ANDROID_LOG_INFO, kCountReset},
  {"time", ANDROID_LOG_INFO, kTime}, {"timeLog", ANDROID_LOG_INFO, kTimeLog}, {"timeEnd", ANDROID_LOG_INFO, kTimeEnd},
  {"timeStamp", ANDROID_LOG_INFO, kQuiet}, {"clear", ANDROID_LOG_INFO, kQuiet}, {"profile", ANDROID_LOG_INFO, kQuiet}, {"profileEnd", ANDROID_LOG_INFO, kQuiet},
};
constexpr int kMethodCount = sizeof kMethods / sizeof kMethods[0];

// One console per thread: the page's on the host thread, each worker's on its own (a worker thread runs one isolate).
// Eternal handles: nothing to release when the thread or the isolate goes.
struct ConsoleState {
  std::function<void(int, const std::string&)> sink;
  bool forward = false;  // the page's console (it has a sink): it reaches DevTools
  v8::Eternal<v8::Function> v8Method[kMethodCount]; v8::Eternal<v8::Object> v8Console;
  std::map<std::string, double> timers; std::map<std::string, int> counts; int group = 0;
};
thread_local std::unique_ptr<ConsoleState> t_console;
std::atomic<bool> g_inspectorAttached{false};

std::string fmtArgs(const v8::FunctionCallbackInfo<v8::Value>& a, int from = 0) {
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext(); std::string out;
  for (int i = from; i < a.Length(); ++i) {
    if (i > from) out += ' ';
    v8::Local<v8::Value> v = a[i];
    if (v->IsString() || v->IsNumber() || v->IsBoolean() || v->IsNullOrUndefined() || v->IsSymbol()) out += bind::string(a, i);
    else if (v->IsNativeError() || (v->IsObject() && v.As<v8::Object>()->Has(ctx, bind::str(iso, "stack")).FromMaybe(false))) {
      v8::Local<v8::Value> st; if (v.As<v8::Object>()->Get(ctx, bind::str(iso, "stack")).ToLocal(&st) && st->IsString()) out += Engine_toString(iso, st); else out += bind::string(a, i);
    } else if (v->IsFunction()) { out += "[Function " + Engine_toString(iso, v.As<v8::Function>()->GetName()) + "]"; }
    else {
      v8::Local<v8::String> json; v8::TryCatch tc(iso);
      if (v8::JSON::Stringify(ctx, v).ToLocal(&json) && !json.IsEmpty()) { std::string s = Engine_toString(iso, json); if (s.size() > 2000) s = s.substr(0, 2000) + "…"; out += s; }
      else out += bind::string(a, i);
    }
  }
  return out;
}
void emit(ConsoleState& st, int level, const std::string& msg) {
  std::string pad(st.group * 2, ' ');
  JS_LOG(level, "%s%s", pad.c_str(), msg.c_str());
  if (st.sink) st.sink(level, msg);
}
double nowMs() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
std::string label(const v8::FunctionCallbackInfo<v8::Value>& a) { return a.Length() && !a[0]->IsUndefined() ? bind::string(a, 0) : "default"; }

// The same call on V8's console, so an attached DevTools session hears it. Nothing here unless one is.
void toV8Console(ConsoleState& st, int m, const v8::FunctionCallbackInfo<v8::Value>& a) {
  if (!st.forward || !g_inspectorAttached.load(std::memory_order_relaxed) || st.v8Method[m].IsEmpty()) return;
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  v8::Local<v8::Value> small[16]; std::unique_ptr<v8::Local<v8::Value>[]> big;
  v8::Local<v8::Value>* argv = small; int n = a.Length();
  if (n > 16) { big.reset(new v8::Local<v8::Value>[n]); argv = big.get(); }
  for (int i = 0; i < n; ++i) argv[i] = a[i];
  v8::TryCatch tc(iso);
  (void)st.v8Method[m].Get(iso)->Call(ctx, st.v8Console.Get(iso), n, argv);
}

void consoleCall(const v8::FunctionCallbackInfo<v8::Value>& a) {
  ConsoleState* stp = t_console.get(); if (!stp) return;
  ConsoleState& st = *stp; int m = host::callbackData(a).As<v8::Int32>()->Value(); const Method& d = kMethods[m];
  switch (d.kind) {
    case kLog: emit(st, d.level, fmtArgs(a)); break;
    case kAssert: if (!bind::boolean(a, 0)) emit(st, d.level, "Assertion failed" + std::string(a.Length() > 1 ? ": " + fmtArgs(a, 1) : "")); break;
    case kGroup: if (a.Length()) emit(st, d.level, fmtArgs(a)); st.group++; break;
    case kGroupEnd: if (st.group > 0) st.group--; break;
    case kCount: { std::string k = label(a); emit(st, d.level, k + ": " + std::to_string(++st.counts[k])); break; }
    case kCountReset: st.counts.erase(label(a)); break;
    case kTime: st.timers[label(a)] = nowMs(); break;
    case kTimeLog: case kTimeEnd: {
      std::string k = label(a); auto it = st.timers.find(k); if (it == st.timers.end()) break;
      char b[64]; snprintf(b, sizeof b, ": %.3f ms", nowMs() - it->second);
      std::string line = k + b; if (d.kind == kTimeLog && a.Length() > 1) line += " " + fmtArgs(a, 1);
      if (d.kind == kTimeEnd) st.timers.erase(it);
      emit(st, d.level, line); break;
    }
    case kQuiet: break;
  }
  toV8Console(st, m, a);
}
}  // namespace

std::string Engine_toString(v8::Isolate* iso, v8::Local<v8::Value> v) { v8::String::Utf8Value s(iso, v); return s.length() ? std::string(*s, s.length()) : std::string(); }

void consoleInspectorAttached(bool on) { g_inspectorAttached.store(on, std::memory_order_relaxed); }

void installConsole(v8::Local<v8::Context> ctx, std::function<void(int, const std::string&)> sink) {
  v8::Isolate* iso = isolateOf(ctx);
  auto st = std::make_unique<ConsoleState>(); st->forward = sink != nullptr; st->sink = std::move(sink);
  // V8's own console (every V8 context has one): kept for DevTools before ours replaces it on the global.
  v8::Local<v8::Value> orig;
  if (st->forward && ctx->Global()->Get(ctx, bind::str(iso, "console")).ToLocal(&orig) && orig->IsObject()) {
    v8::Local<v8::Object> o = orig.As<v8::Object>(); st->v8Console.Set(iso, o);
    for (int i = 0; i < kMethodCount; ++i) { v8::Local<v8::Value> f; if (o->Get(ctx, bind::str(iso, kMethods[i].name)).ToLocal(&f) && f->IsFunction()) st->v8Method[i].Set(iso, f.As<v8::Function>()); }
  }
  v8::Local<v8::Object> c = v8::Object::New(iso);
  for (int i = 0; i < kMethodCount; ++i) bind::fn(ctx, c, kMethods[i].name, consoleCall, v8::Int32::New(iso, i));
  ctx->Global()->Set(ctx, bind::str(iso, "console"), c).Check();
  t_console = std::move(st);
}

}  // namespace host
