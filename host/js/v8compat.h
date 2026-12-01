#pragma once
// The few V8 API spots that moved between the Quest's V8 10.0 (npm v8-android-jit) and the experimental
// Mac host's Homebrew V8 (15.x, host/mac/). Everything else compiles unchanged against both.
#include <v8.h>
#include <v8-version.h>

namespace host {
// Context::GetIsolate is gone in V8 14: the isolate is the current one (the host thread keeps its isolate
// entered for life, Engine::create; every worker thread enters its own).
inline v8::Isolate* isolateOf(v8::Local<v8::Context> ctx) {
#if V8_MAJOR_VERSION >= 14
  (void)ctx; return v8::Isolate::GetCurrent();
#else
  return ctx->GetIsolate();
#endif
}

// String::WriteV2 came after V8 13.0 (the Windows host's V8, and the npm v8-ios 11.0, have Write alone); Write is
// deprecated in the newer ones. `n` UTF-16 units from the start, no terminator.
inline void writeUtf16(v8::Isolate* iso, v8::Local<v8::String> s, uint16_t* out, uint32_t n) {
#if V8_MAJOR_VERSION >= 14
  s->WriteV2(iso, 0, n, out);
#else
  s->Write(iso, out, 0, (int)n, v8::String::NO_NULL_TERMINATION);
#endif
}

// v8::External carries a type tag from V8 14 (one tag for everything the host hands JS).
inline v8::Local<v8::External> newExternal(v8::Isolate* iso, void* p) {
#if V8_MAJOR_VERSION >= 14
  return v8::External::New(iso, p, v8::kExternalPointerTypeTagDefault);
#else
  return v8::External::New(iso, p);
#endif
}
inline void* externalValue(v8::Local<v8::Value> v) {
#if V8_MAJOR_VERSION >= 14
  return v.As<v8::External>()->Value(v8::kExternalPointerTypeTagDefault);
#else
  return v.As<v8::External>()->Value();
#endif
}

// The minor collector's GC type (a young-generation mark phase beside the scavenger) was renamed in V8 12.
#if V8_MAJOR_VERSION >= 12
constexpr v8::GCType kGCTypeMinor = v8::kGCTypeMinorMarkSweep;
#else
constexpr v8::GCType kGCTypeMinor = v8::kGCTypeMinorMarkCompact;
#endif
// FunctionCallbackInfo::Data() -> DataV2() (returns Local<Data>) in V8 15.
template <typename T>
inline v8::Local<v8::Value> callbackData(const v8::FunctionCallbackInfo<T>& a) {
#if V8_MAJOR_VERSION >= 15
  return a.DataV2().template As<v8::Value>();
#else
  return a.Data();
#endif
}
}  // namespace host

// ScriptOrigin's leading Isolate* went away in V8 12 (10.0 has both forms; the isolate-less one is deprecated).
#if V8_MAJOR_VERSION >= 12
#define HOST_SCRIPT_ORIGIN(iso, ...) v8::ScriptOrigin(__VA_ARGS__)
#else
#define HOST_SCRIPT_ORIGIN(iso, ...) v8::ScriptOrigin(iso, __VA_ARGS__)
#endif
