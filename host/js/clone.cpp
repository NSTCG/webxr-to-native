// Structured clone with Blob and File host objects (js/clone.h).
#include "js/clone.h"
#include "js/bind.h"
#include <cstdlib>
#include <cstring>
#include <string>

namespace host::clone {
namespace {
constexpr uint32_t kBlobTag = 0x424c4201, kFileTag = 0x424c4202;  // "BLB" + version/kind; IndexedDB files keep these
v8::Local<v8::Private> hooksKey(v8::Isolate* iso) { return v8::Private::ForApi(iso, bind::str(iso, "webxr-host.blobHooks")); }
bool inherits(v8::Local<v8::Object> o, v8::Local<v8::Object> proto) {
  v8::Local<v8::Value> p = o->GetPrototype();
  for (int depth = 0; depth < 32 && p->IsObject(); ++depth) { if (p == proto) return true; p = p.As<v8::Object>()->GetPrototype(); }
  return false;
}
void throwDataClone(v8::Isolate* iso, v8::Local<v8::Context> ctx, v8::Local<v8::String> m) {
  v8::Local<v8::Object> e = v8::Exception::Error(m).As<v8::Object>(); e->Set(ctx, bind::str(iso, "name"), bind::str(iso, "DataCloneError")).Check(); iso->ThrowException(e);
}
void nBlobHooks(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate();
  if (!a[0]->IsObject() || !a[1]->IsObject()) return bind::throwType(iso, "blobHooks(Blob.prototype, File.prototype)");
  setBlobHooks(iso, iso->GetCurrentContext(), a[0].As<v8::Object>(), a[1].As<v8::Object>());
}
void nClone(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  SerializerDelegate d(iso, ctx); v8::ValueSerializer ser(iso, &d); d.ser = &ser; ser.WriteHeader();
  bool ok = false; if (!ser.WriteValue(ctx, a[0]).To(&ok) || !ok) return;
  std::pair<uint8_t*, size_t> buf = ser.Release();
  DeserializerDelegate dd(iso, ctx); v8::ValueDeserializer de(iso, buf.first, buf.second, &dd); dd.des = &de; bool hdr = false;
  if (de.ReadHeader(ctx).To(&hdr) && hdr) { v8::Local<v8::Value> out; if (de.ReadValue(ctx).ToLocal(&out)) a.GetReturnValue().Set(out); }
  free(buf.first);
}
}  // namespace

void setBlobHooks(v8::Isolate* iso, v8::Local<v8::Context> ctx, v8::Local<v8::Object> blobProto, v8::Local<v8::Object> fileProto) {
  v8::Local<v8::Array> arr = v8::Array::New(iso, 2); arr->Set(ctx, 0, blobProto).Check(); arr->Set(ctx, 1, fileProto).Check();
  (void)ctx->Global()->SetPrivate(ctx, hooksKey(iso), arr);
}
Hooks hooks(v8::Isolate* iso, v8::Local<v8::Context> ctx) {
  Hooks h; v8::Local<v8::Value> v, b, f;
  if (!ctx->Global()->GetPrivate(ctx, hooksKey(iso)).ToLocal(&v) || !v->IsArray()) return h;
  auto arr = v.As<v8::Array>();
  if (!arr->Get(ctx, 0).ToLocal(&b) || !b->IsObject() || !arr->Get(ctx, 1).ToLocal(&f) || !f->IsObject()) return h;
  h.blob = b.As<v8::Object>(); h.file = f.As<v8::Object>(); h.ok = true;
  h.plain = v8::Object::New(iso)->GetPrototype(); h.array = v8::Array::New(iso)->GetPrototype();
  return h;
}

void SerializerDelegate::ThrowDataCloneError(v8::Local<v8::String> message) { throwDataClone(iso, ctx, message); }
// V8 asks for every object it writes: answer from the direct prototype when it can (plain objects and arrays,
// a Blob or a File), and walk the chain only for other classes (a subclass of Blob).
v8::Maybe<bool> SerializerDelegate::IsHostObject(v8::Isolate*, v8::Local<v8::Object> o) {
  if (!h.ok) return v8::Just(false);
  v8::Local<v8::Value> p = o->GetPrototype();
  if (p == h.plain || p == h.array || !p->IsObject()) return v8::Just(false);
  if (p == h.blob || p == h.file) return v8::Just(true);
  return v8::Just(inherits(o, h.blob));
}
v8::Maybe<bool> SerializerDelegate::WriteHostObject(v8::Isolate*, v8::Local<v8::Object> o) {
  if (!h.ok || !inherits(o, h.blob)) { ThrowDataCloneError(bind::str(iso, "an object that cannot be cloned")); return v8::Nothing<bool>(); }
  v8::Local<v8::Value> buf, type, name, lm;
  if (!o->Get(ctx, bind::str(iso, "_buf")).ToLocal(&buf) || !o->Get(ctx, bind::str(iso, "type")).ToLocal(&type)) return v8::Nothing<bool>();
  bind::Bytes b = bind::bytes(buf);
  if (!b.ok) { ThrowDataCloneError(bind::str(iso, "a Blob without its bytes")); return v8::Nothing<bool>(); }
  const bool file = inherits(o, h.file);
  v8::String::Utf8Value t(iso, type);
  ser->WriteUint32(file ? kFileTag : kBlobTag);
  ser->WriteUint32((uint32_t)t.length()); ser->WriteRawBytes(*t, (size_t)t.length());
  if (file) {
    if (!o->Get(ctx, bind::str(iso, "name")).ToLocal(&name) || !o->Get(ctx, bind::str(iso, "lastModified")).ToLocal(&lm)) return v8::Nothing<bool>();
    v8::String::Utf8Value nm(iso, name);
    ser->WriteUint32((uint32_t)nm.length()); ser->WriteRawBytes(*nm, (size_t)nm.length());
    ser->WriteDouble(lm->IsNumber() ? lm.As<v8::Number>()->Value() : 0);
  }
  ser->WriteUint64(b.len); ser->WriteRawBytes(b.data, b.len);
  return v8::Just(true);
}

v8::MaybeLocal<v8::Object> DeserializerDelegate::ReadHostObject(v8::Isolate*) {
  uint32_t tag = 0, n = 0; const void* p = nullptr; double lm = 0;
  auto bad = [&] { throwDataClone(iso, ctx, bind::str(iso, "an unreadable Blob in a cloned value")); return v8::MaybeLocal<v8::Object>(); };
  if (!h.ok || !des->ReadUint32(&tag) || (tag != kBlobTag && tag != kFileTag)) return bad();
  if (!des->ReadUint32(&n) || !des->ReadRawBytes(n, &p)) return bad();
  v8::Local<v8::Name> names[5] = {bind::str(iso, "_buf"), bind::str(iso, "type"), bind::str(iso, "name"), bind::str(iso, "lastModified"), bind::str(iso, "webkitRelativePath")};
  v8::Local<v8::Value> values[5] = {v8::Undefined(iso), bind::str(iso, std::string((const char*)p, n)), v8::Undefined(iso), v8::Undefined(iso), bind::str(iso, "")};
  if (tag == kFileTag) {
    if (!des->ReadUint32(&n) || !des->ReadRawBytes(n, &p)) return bad();
    values[2] = bind::str(iso, std::string((const char*)p, n));
    if (!des->ReadDouble(&lm)) return bad();
    values[3] = v8::Number::New(iso, lm);
  }
  uint64_t len = 0;
  if (!des->ReadUint64(&len) || !des->ReadRawBytes((size_t)len, &p)) return bad();
  auto store = v8::ArrayBuffer::NewBackingStore(iso, (size_t)len); if (len) memcpy(store->Data(), p, (size_t)len);
  values[0] = v8::Uint8Array::New(v8::ArrayBuffer::New(iso, std::move(store)), 0, (size_t)len);
  return v8::Object::New(iso, tag == kFileTag ? h.file : h.blob, names, values, tag == kFileTag ? 5 : 2);
}

void install(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native) { bind::fn(ctx, native, "clone", nClone); bind::fn(ctx, native, "blobHooks", nBlobHooks); }

}  // namespace host::clone
