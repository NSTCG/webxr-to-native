// Structured clone as a browser does it: V8's ValueSerializer, with the runtime's Blob and File as host objects.
// Used by __native.clone (structuredClone in the page and in workers), worker and MessagePort messages (js/worker.cpp) and IndexedDB values
// (storage/storage_bind.cpp), so a Blob a page posts to a worker, or stores, arrives as a Blob.
//
// A Blob is the runtime's (runtime/src/fetch/index.js): its bytes in _buf (a Uint8Array) and type; a File adds name,
// lastModified and webkitRelativePath. They are read and made from those data properties and the two prototypes
// setBlobHooks registered for the context, without calling into JS: V8 runs ReadHostObject where JS must not run.
#pragma once
#include <v8.h>
#include <v8-value-serializer.h>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace host::clone {

// The context's Blob and File prototypes (fetch/index.js registers them through __native.blobHooks).
void setBlobHooks(v8::Isolate* iso, v8::Local<v8::Context> ctx, v8::Local<v8::Object> blobProto, v8::Local<v8::Object> fileProto);
// blob, file: the prototypes; plain, array: Object.prototype and Array.prototype, the answer for most objects V8 asks about.
struct Hooks { v8::Local<v8::Object> blob, file; v8::Local<v8::Value> plain, array; bool ok = false; };
Hooks hooks(v8::Isolate* iso, v8::Local<v8::Context> ctx);

// Throws DataCloneError for what cannot be cloned; writes a Blob or File as a host object. Subclass it to add
// transfer handling (SharedArrayBuffer refusal and so on); set `ser` to the serializer before WriteValue.
struct SerializerDelegate : v8::ValueSerializer::Delegate {
  v8::Isolate* iso; v8::Local<v8::Context> ctx; Hooks h; v8::ValueSerializer* ser = nullptr;
  SerializerDelegate(v8::Isolate* i, v8::Local<v8::Context> c) : iso(i), ctx(c), h(hooks(i, c)) {}
  void ThrowDataCloneError(v8::Local<v8::String> message) override;
  bool HasCustomHostObject(v8::Isolate*) override { return h.ok; }
  v8::Maybe<bool> IsHostObject(v8::Isolate*, v8::Local<v8::Object> o) override;
  v8::Maybe<bool> WriteHostObject(v8::Isolate*, v8::Local<v8::Object> o) override;
};
struct DeserializerDelegate : v8::ValueDeserializer::Delegate {
  v8::Isolate* iso; v8::Local<v8::Context> ctx; Hooks h; v8::ValueDeserializer* des = nullptr;
  DeserializerDelegate(v8::Isolate* i, v8::Local<v8::Context> c) : iso(i), ctx(c), h(hooks(i, c)) {}
  v8::MaybeLocal<v8::Object> ReadHostObject(v8::Isolate*) override;
};

// __native.clone(value) (structuredClone) and __native.blobHooks(Blob.prototype, File.prototype): installed on the
// page's and every worker's __native.
void install(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native);

}  // namespace host::clone
