// __native.img: decode / encodePng / resize over host/img/decode.cpp.
// fillRect / clearRect / shiftRect / blit / compositeMask / fillSolid over host/img/raster.cpp (the canvas pixel loops).
//   decode(bytes, cb(width, height, rgba: ArrayBuffer | null, error: string | null, flags), options?)
//     PNG/JPEG/WebP/GIF/BMP → RGBA8, top-down rows, EXIF orientation applied. Decoded on the image pool (two
//     threads, at most 256 MiB of pixels in flight) straight from the bytes' backing store, which the job keeps
//     alive (not copied; the runtime hands in buffers the page does not write); the callback runs on the host
//     loop. options (createImageBitmap's, all optional): { orientation: 0 from-image | 1 flipY | 2 EXIF ignored (unused by the runtime: HTML's 'none' is 'from-image'),
//     crop: [sx, sy, sw, sh], resizeWidth, resizeHeight, quality: 0 low | 1 medium | 2 high | 3 pixelated,
//     premultiply } — done on the pool thread too. flags: 1 premultiplied, 2 the options were applied.
//     Pictures past img::kMaxSide / kMaxPixels fail from their header, before anything is allocated.
//   encodePng(width, height, rgba): ArrayBuffer   — synchronous
//   resize(rgba, w, h, nw, nh): ArrayBuffer       — bilinear, synchronous
// Only with host.json web.canvasText in a build with HOST_HAS_CANVAS_TEXT (img/text.cpp; CMake HOST_CANVAS_TEXT):
//   fontLoad(bytes): id                            — TrueType/OpenType bytes (copied); throws when unreadable
//   fontSystem(): id | -1                          — the platform's sans-serif face
//   textMeasure(font, fallback, px, spacing, text, out: Float64Array(7))
//     out = width, ink left, ink right, ink ascent, ink descent, font ascent, font descent (CSS px)
//   textRaster(font, fallback, px, spacing, scaleX, scaleY, ox, oy, text, alpha: Uint8Array, out: Int32Array(4 or 5), rgba?: Uint8Array): bool
//     out[4]: the text has colour emoji, drawn into rgba (w * h * 4, straight alpha) rather than alpha
//     coverage into alpha, out = w, h, x0, y0 (device px); false with out set when alpha is too small or nothing inks
// decode takes SVG only with host.json web.svg in a build with HOST_HAS_SVG (nanosvg; CMake HOST_SVG), and then:
//   svgRaster(bytes, scale, out: Int32Array(2)): ArrayBuffer | null   — synchronous; the document drawn at `scale`
//     times its natural size, out = width, height. drawImage asks for an icon at the size it lands at.
// Result buffers are handed to V8 by backing store, no copy.
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/log.h"
#include "img/decode.h"
#include "img/raster.h"
#ifdef HOST_HAS_CANVAS_TEXT
#include "img/text.h"
#endif
#include "js/bind.h"
#include "js/engine.h"
#include "js/natives.h"

namespace host {

namespace {

bool g_svg = false;  // host.json web.svg (set by installImages)

// The decode as the game's host.json allows it: SVG bytes are refused when web.svg is off, so a game that did not
// ask for it behaves the same in an APK built without nanosvg and on a desktop host built with it.
img::Image decodeAllowed(const uint8_t* bytes, size_t len, const img::DecodeOptions* opt) {
  if (!g_svg && img::isSvg(bytes, len)) { img::Image out; out.error = "unsupported image format (SVG images are off: host.json web.svg)"; return out; }
  return opt ? img::decodeWith(bytes, len, *opt) : img::decode(bytes, len);
}
struct DecodeJob;
void deliver(DecodeJob* raw);

// Moves a byte vector into an ArrayBuffer without copying; V8 frees it. With V8's sandbox (the Windows prebuilt)
// an ArrayBuffer cannot alias memory outside it: there the pixels are copied in, once per decode.
v8::Local<v8::ArrayBuffer> wrapBytes(v8::Isolate* iso, std::vector<uint8_t>&& bytes) {
  if (bytes.empty()) return v8::ArrayBuffer::New(iso, 0);
#ifdef V8_ENABLE_SANDBOX
  { auto copy = v8::ArrayBuffer::NewBackingStore(iso, bytes.size()); memcpy(copy->Data(), bytes.data(), bytes.size()); return v8::ArrayBuffer::New(iso, std::move(copy)); }
#endif
  auto* heap = new std::vector<uint8_t>(std::move(bytes));
  std::unique_ptr<v8::BackingStore> store = v8::ArrayBuffer::NewBackingStore(
      heap->data(), heap->size(),
      [](void*, size_t, void* data) { delete static_cast<std::vector<uint8_t>*>(data); }, heap);
  return v8::ArrayBuffer::New(iso, std::move(store));
}

struct DecodeJob {
  v8::Isolate* iso = nullptr;
  HostServices* svc = nullptr;
  v8::Global<v8::Context> ctx;
  v8::Global<v8::Function> cb;
  std::shared_ptr<v8::BackingStore> store;  // the input's memory, alive until the decode is done
  std::vector<uint8_t> copy;                 // only for a resizable buffer (its length can change under us)
  const uint8_t* data = nullptr; size_t len = 0;
  bool withOptions = false; img::DecodeOptions opt;
  size_t cost = 0;                           // the budget it holds while in flight
  img::Image out;
};

// Two decode threads, FIFO, with a budget on the pixels in flight (decoded and not yet handed to V8, where V8's own
// external-memory accounting takes over): a job waits while others hold the budget, but one always runs. Made on
// first use and never torn down (jobs post to the host loop, which outlives the page's isolate like before).
class DecodePool {
 public:
  static constexpr size_t kBudget = size_t(256) << 20;
  static DecodePool& get() { static DecodePool* p = new DecodePool(); return *p; }
  void submit(DecodeJob* job, Loop* loop) {
    { std::lock_guard<std::mutex> l(mu_); q_.push_back({job, loop}); }
    cv_.notify_one();
  }
  void release(size_t cost) {
    { std::lock_guard<std::mutex> l(mu_); inflight_ -= std::min(inflight_, cost); }
    budget_.notify_all();
  }
 private:
  DecodePool() { for (int i = 0; i < 2; i++) std::thread([this] { run(); }).detach(); }
  void run() {
    for (;;) {
      std::pair<DecodeJob*, Loop*> j;
      { std::unique_lock<std::mutex> l(mu_); cv_.wait(l, [&] { return !q_.empty(); }); j = q_.front(); q_.pop_front(); }
      DecodeJob* job = j.first;
      int w = 0, h = 0;  // the cost from the header (SVG and the like: a guess); the output if larger
      job->cost = img::probe(job->data, job->len, &w, &h) ? (size_t)w * h * 4 : job->len * 4;
      if (job->withOptions && job->opt.resizeWidth > 0 && job->opt.resizeHeight > 0) job->cost = std::max(job->cost, (size_t)job->opt.resizeWidth * job->opt.resizeHeight * 4);
      job->cost = std::min(job->cost, kBudget);
      { std::unique_lock<std::mutex> l(mu_); budget_.wait(l, [&] { return inflight_ == 0 || inflight_ + job->cost <= kBudget; }); inflight_ += job->cost; }
      job->out = decodeAllowed(job->data, job->len, job->withOptions ? &job->opt : nullptr);
      job->store.reset(); std::vector<uint8_t>().swap(job->copy); job->data = nullptr;
      j.second->post([job] { deliver(job); });
    }
  }
  std::mutex mu_; std::condition_variable cv_, budget_;
  std::deque<std::pair<DecodeJob*, Loop*>> q_;
  size_t inflight_ = 0;
};

// Host thread: hand the decoded image (or the error) to the JS callback; the pixels become V8's.
void deliver(DecodeJob* raw) {
  std::unique_ptr<DecodeJob> job(raw);
  v8::Isolate* iso = job->iso;
  v8::Isolate::Scope is(iso);
  v8::HandleScope hs(iso);
  v8::Local<v8::Context> ctx = job->ctx.Get(iso);
  v8::Context::Scope cs(ctx);
  v8::TryCatch tc(iso);
  v8::Local<v8::Value> argv[5];
  if (job->out.ok()) {
    argv[0] = v8::Number::New(iso, job->out.width);
    argv[1] = v8::Number::New(iso, job->out.height);
    argv[2] = wrapBytes(iso, std::move(job->out.rgba));
    argv[3] = v8::Null(iso);
  } else {
    argv[0] = v8::Number::New(iso, 0);
    argv[1] = v8::Number::New(iso, 0);
    argv[2] = v8::Null(iso);
    argv[3] = bind::str(iso, job->out.error.empty() ? std::string("decode failed") : job->out.error);
  }
  argv[4] = v8::Integer::New(iso, (job->out.premultiplied ? 1 : 0) | (job->withOptions ? 2 : 0));
  if (job->cost) DecodePool::get().release(job->cost);
  v8::Local<v8::Function> cb = job->cb.Get(iso);
  (void)cb->Call(ctx, v8::Undefined(iso), 5, argv);
  if (tc.HasCaught()) {
    if (job->svc && job->svc->engine) job->svc->engine->reportException(tc);
    else HOST_LOGE("img.decode: callback threw");
  }
}

// createImageBitmap's options from the runtime (image_bitmap.js), all optional.
bool readOptions(v8::Isolate* iso, v8::Local<v8::Value> v, img::DecodeOptions* o) {
  if (!v->IsObject()) return false;
  v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  v8::Local<v8::Object> obj = v.As<v8::Object>();
  auto num = [&](const char* k, double def) {
    v8::Local<v8::Value> x; if (!obj->Get(ctx, bind::str(iso, k)).ToLocal(&x) || !x->IsNumber()) return def;
    return x.As<v8::Number>()->Value();
  };
  auto clampInt = [](double d) { return d != d ? 0 : (int)std::max(-2147483647.0, std::min(2147483647.0, d)); };
  const int orientation = clampInt(num("orientation", 0));
  o->orientation = orientation == 1 ? img::DecodeOptions::FlipY : orientation == 2 ? img::DecodeOptions::None : img::DecodeOptions::FromImage;
  o->resizeWidth = std::max(0, clampInt(num("resizeWidth", 0))); o->resizeHeight = std::max(0, clampInt(num("resizeHeight", 0)));
  const int q = clampInt(num("quality", 0)); o->quality = (img::DecodeOptions::Quality)std::min(3, std::max(0, q));
  v8::Local<v8::Value> pm; o->premultiply = obj->Get(ctx, bind::str(iso, "premultiply")).ToLocal(&pm) && pm->BooleanValue(iso);
  v8::Local<v8::Value> crop;
  if (obj->Get(ctx, bind::str(iso, "crop")).ToLocal(&crop) && crop->IsArray() && crop.As<v8::Array>()->Length() == 4) {
    int r[4]; v8::Local<v8::Array> a = crop.As<v8::Array>();
    for (uint32_t i = 0; i < 4; i++) { v8::Local<v8::Value> x; r[i] = a->Get(ctx, i).ToLocal(&x) && x->IsNumber() ? clampInt(x.As<v8::Number>()->Value()) : 0; }
    o->crop = true; o->sx = r[0]; o->sy = r[1]; o->sw = r[2]; o->sh = r[3];
  }
  return true;
}

void Decode(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate();
  auto* svc = static_cast<HostServices*>(externalValue(host::callbackData(a)));
  if (a.Length() < 1 || !(a[0]->IsArrayBufferView() || a[0]->IsArrayBuffer())) { bind::throwType(iso, "img.decode: bytes must be an ArrayBuffer or a view"); return; }
  if (a.Length() < 2 || !a[1]->IsFunction()) { bind::throwType(iso, "img.decode: callback required"); return; }
  auto* job = new DecodeJob;
  job->iso = iso; job->svc = svc;
  job->ctx.Reset(iso, iso->GetCurrentContext());
  job->cb.Reset(iso, a[1].As<v8::Function>());
  if (a.Length() > 2) job->withOptions = readOptions(iso, a[2], &job->opt);
  // The input by its backing store: no copy. A resizable buffer can shrink under the decode, so that one is copied.
  v8::Local<v8::ArrayBuffer> ab; size_t off = 0, len = 0;
  if (a[0]->IsArrayBufferView()) { auto v = a[0].As<v8::ArrayBufferView>(); ab = v->Buffer(); off = v->ByteOffset(); len = v->ByteLength(); }
  else { ab = a[0].As<v8::ArrayBuffer>(); len = ab->ByteLength(); }
  std::shared_ptr<v8::BackingStore> store = ab->GetBackingStore();
  const uint8_t* base = static_cast<const uint8_t*>(store->Data());
  if (store->IsResizableByUserJavaScript()) { job->copy.assign(base + off, base + off + len); job->data = job->copy.data(); }
  else { job->store = std::move(store); job->data = base ? base + off : nullptr; }
  job->len = len;
  Loop* loop = svc ? svc->loop : nullptr;
  if (!loop) {  // no loop to post to (tests): decode and deliver inline
    job->out = decodeAllowed(job->data, job->len, job->withOptions ? &job->opt : nullptr);
    job->store.reset();
    deliver(job);
    return;
  }
  DecodePool::get().submit(job, loop);
}

void EncodePng(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate();
  int w = bind::i32(a, 0), h = bind::i32(a, 1);
  bind::Bytes b = a.Length() > 2 ? bind::bytes(a[2]) : bind::Bytes{};
  if (w <= 0 || h <= 0) { bind::throwType(iso, "img.encodePng: width and height must be positive"); return; }
  if (!b.ok) { bind::throwType(iso, "img.encodePng: rgba must be an ArrayBuffer or a view"); return; }
  if (b.len < static_cast<size_t>(w) * static_cast<size_t>(h) * 4) { bind::throwType(iso, "img.encodePng: rgba is shorter than width * height * 4"); return; }
  std::vector<uint8_t> png = img::encodePng(w, h, b.data);
  if (png.empty()) { bind::throwError(iso, "img.encodePng: encoding failed"); return; }
  a.GetReturnValue().Set(wrapBytes(iso, std::move(png)));
}

void Resize(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate();
  bind::Bytes b = a.Length() > 0 ? bind::bytes(a[0]) : bind::Bytes{};
  int w = bind::i32(a, 1), h = bind::i32(a, 2), nw = bind::i32(a, 3), nh = bind::i32(a, 4);
  if (!b.ok) { bind::throwType(iso, "img.resize: rgba must be an ArrayBuffer or a view"); return; }
  if (w <= 0 || h <= 0 || nw <= 0 || nh <= 0) { bind::throwType(iso, "img.resize: sizes must be positive"); return; }
  if (b.len < static_cast<size_t>(w) * static_cast<size_t>(h) * 4) { bind::throwType(iso, "img.resize: rgba is shorter than width * height * 4"); return; }
  std::vector<uint8_t> out = img::resize(b.data, w, h, nw, nh);
  if (out.empty()) { bind::throwError(iso, "img.resize: failed"); return; }
  a.GetReturnValue().Set(wrapBytes(iso, std::move(out)));
}

#ifdef HOST_HAS_SVG
void SvgRaster(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate();
  bind::Bytes b = a.Length() > 0 ? bind::bytes(a[0]) : bind::Bytes{};
  bind::Bytes out = a.Length() > 2 && a[2]->IsInt32Array() ? bind::bytes(a[2]) : bind::Bytes{};
  if (!b.ok) { bind::throwType(iso, "img.svgRaster: bytes must be an ArrayBuffer or a view"); return; }
  if (!out.ok || out.len < 2 * sizeof(int32_t)) { bind::throwType(iso, "img.svgRaster: out must be an Int32Array of 2"); return; }
  img::Image im = img::rasterSvg(b.data, b.len, (float)bind::num(a, 1, 1));
  const int32_t v[2] = {im.ok() ? im.width : 0, im.ok() ? im.height : 0};
  memcpy(out.data, v, sizeof v);
  if (!im.ok()) { a.GetReturnValue().SetNull(); return; }
  a.GetReturnValue().Set(wrapBytes(iso, std::move(im.rgba)));
}
#endif

#ifdef HOST_HAS_CANVAS_TEXT
void FontLoad(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate();
  bind::Bytes b = a.Length() > 0 ? bind::bytes(a[0]) : bind::Bytes{};
  if (!b.ok) { bind::throwType(iso, "img.fontLoad: bytes must be an ArrayBuffer or a view"); return; }
  std::string err;
  int id = img::fontLoad(b.data, b.len, err);
  if (id < 0) { bind::throwError(iso, "img.fontLoad: " + err); return; }
  a.GetReturnValue().Set(id);
}

void FontSystem(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(img::fontSystem()); }

// The text argument as UTF-16, into a reused buffer.
std::vector<uint16_t> g_text;
bool textArg(const v8::FunctionCallbackInfo<v8::Value>& a, int i) {
  if (i >= a.Length() || !a[i]->IsString()) return false;
  v8::Local<v8::String> s = a[i].As<v8::String>();
  const uint32_t n = (uint32_t)s->Length();
  g_text.resize(n);
  if (n) writeUtf16(a.GetIsolate(), s, g_text.data(), n);
  return true;
}

void TextMeasure(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate();
  if (!textArg(a, 4)) { bind::throwType(iso, "img.textMeasure: text must be a string"); return; }
  bind::Bytes out = a.Length() > 5 && a[5]->IsFloat64Array() ? bind::bytes(a[5]) : bind::Bytes{};
  if (!out.ok || out.len < 7 * sizeof(double)) { bind::throwType(iso, "img.textMeasure: out must be a Float64Array of 7"); return; }
  img::TextMetrics m;
  img::textMeasure(bind::i32(a, 0, -1), bind::i32(a, 1, -1), (float)bind::num(a, 2), (float)bind::num(a, 3), g_text.data(), g_text.size(), m);
  const double v[7] = {m.width, m.left, m.right, m.ascent, m.descent, m.fontAscent, m.fontDescent};
  memcpy(out.data, v, sizeof v);
}

void TextRaster(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate();
  if (!textArg(a, 8)) { bind::throwType(iso, "img.textRaster: text must be a string"); return; }
  bind::Bytes alpha = a.Length() > 9 && a[9]->IsUint8Array() ? bind::bytes(a[9]) : bind::Bytes{};
  bind::Bytes out = a.Length() > 10 && a[10]->IsInt32Array() ? bind::bytes(a[10]) : bind::Bytes{};
  if (!alpha.ok || !out.ok || out.len < 4 * sizeof(int32_t)) { bind::throwType(iso, "img.textRaster: alpha must be a Uint8Array and out an Int32Array of 4"); return; }
  bind::Bytes rgba = a.Length() > 11 && a[11]->IsUint8Array() ? bind::bytes(a[11]) : bind::Bytes{};
  int w = 0, h = 0, x0 = 0, y0 = 0; bool color = false;
  bool ok = img::textRaster(bind::i32(a, 0, -1), bind::i32(a, 1, -1), (float)bind::num(a, 2), (float)bind::num(a, 3), (float)bind::num(a, 4, 1), (float)bind::num(a, 5, 1),
                            (float)bind::num(a, 6), (float)bind::num(a, 7), g_text.data(), g_text.size(), alpha.data, alpha.len, w, h, x0, y0,
                            rgba.ok ? rgba.data : nullptr, rgba.ok ? rgba.len : 0, color);
  const int32_t v[5] = {w, h, x0, y0, color ? 1 : 0};
  memcpy(out.data, v, out.len >= 5 * sizeof(int32_t) ? sizeof v : 4 * sizeof(int32_t));
  a.GetReturnValue().Set(ok);
}
#endif  // HOST_HAS_CANVAS_TEXT

// Canvas 2D pixel loops (img/raster.cpp). False means the runtime keeps its JavaScript path.
void FillRect(const v8::FunctionCallbackInfo<v8::Value>& a) {
  bind::Bytes d = a.Length() > 0 ? bind::bytes(a[0]) : bind::Bytes{};
  const bool ok = d.ok && img::fillRect(d.data, d.len, bind::i32(a, 1), bind::i32(a, 2), bind::i32(a, 3), bind::i32(a, 4), bind::i32(a, 5),
                                         bind::num(a, 6), bind::num(a, 7), bind::num(a, 8), bind::num(a, 9), bind::i32(a, 10));
  a.GetReturnValue().Set(ok);
}
void ClearRect(const v8::FunctionCallbackInfo<v8::Value>& a) {
  bind::Bytes d = a.Length() > 0 ? bind::bytes(a[0]) : bind::Bytes{};
  a.GetReturnValue().Set(d.ok && img::clearRect(d.data, d.len, bind::i32(a, 1), bind::i32(a, 2), bind::i32(a, 3), bind::i32(a, 4), bind::i32(a, 5)));
}
void ShiftRect(const v8::FunctionCallbackInfo<v8::Value>& a) {
  bind::Bytes d = a.Length() > 0 ? bind::bytes(a[0]) : bind::Bytes{};
  a.GetReturnValue().Set(d.ok && img::shiftRect(d.data, d.len, bind::i32(a, 1), bind::i32(a, 2), bind::i32(a, 3), bind::i32(a, 4),
                                                 bind::i32(a, 5), bind::i32(a, 6), bind::i32(a, 7), bind::i32(a, 8)));
}
void Blit(const v8::FunctionCallbackInfo<v8::Value>& a) {
  bind::Bytes d = a.Length() > 0 ? bind::bytes(a[0]) : bind::Bytes{};
  bind::Bytes s = a.Length() > 3 ? bind::bytes(a[3]) : bind::Bytes{};
  bind::Bytes m = a.Length() > 21 && a[21]->IsUint8Array() ? bind::bytes(a[21]) : bind::Bytes{};
  bind::Bytes fade = a.Length() > 26 && a[26]->IsUint8Array() ? bind::bytes(a[26]) : bind::Bytes{};
  const bool ok = d.ok && s.ok && img::blit(d.data, d.len, bind::i32(a, 1), bind::i32(a, 2), s.data, s.len, bind::i32(a, 4), bind::i32(a, 5),
                                             bind::num(a, 6), bind::num(a, 7), bind::num(a, 8), bind::num(a, 9), bind::num(a, 10), bind::num(a, 11), bind::num(a, 12), bind::num(a, 13),
                                             bind::num(a, 14, 1), bind::i32(a, 15), bind::boolean(a, 16), bind::i32(a, 17), bind::i32(a, 18), bind::i32(a, 19), bind::i32(a, 20),
                                             m.ok ? m.data : nullptr, m.ok ? m.len : 0, bind::i32(a, 22), bind::i32(a, 23), bind::i32(a, 24), bind::i32(a, 25),
                                             fade.ok ? fade.data : nullptr, fade.ok ? fade.len : 0, bind::i32(a, 27), bind::i32(a, 28));
  a.GetReturnValue().Set(ok);
}
// fillRectLut(dst, dstW, x0, y0, x1, y1, lut: Float64Array, entries, perColumn, mode)
void FillRectLut(const v8::FunctionCallbackInfo<v8::Value>& a) {
  bind::Bytes d = a.Length() > 0 ? bind::bytes(a[0]) : bind::Bytes{};
  bind::Bytes l = a.Length() > 6 && a[6]->IsFloat64Array() ? bind::bytes(a[6]) : bind::Bytes{};
  const int n = bind::i32(a, 7);
  if (!d.ok || !l.ok || n < 0 || l.len < (size_t)n * 4 * sizeof(double)) { a.GetReturnValue().Set(false); return; }
  a.GetReturnValue().Set(img::fillRectLut(d.data, d.len, bind::i32(a, 1), bind::i32(a, 2), bind::i32(a, 3), bind::i32(a, 4), bind::i32(a, 5),
                                          reinterpret_cast<const double*>(l.data), (size_t)n, bind::boolean(a, 8), bind::i32(a, 9)));
}
void CompositeMask(const v8::FunctionCallbackInfo<v8::Value>& a) {
  bind::Bytes d = a.Length() > 0 ? bind::bytes(a[0]) : bind::Bytes{};
  bind::Bytes c = a.Length() > 2 ? bind::bytes(a[2]) : bind::Bytes{};
  const bool ok = d.ok && c.ok && img::compositeMask(d.data, d.len, bind::i32(a, 1), c.data, c.len, bind::i32(a, 3), bind::i32(a, 4), bind::i32(a, 5),
                                                      bind::i32(a, 6), bind::i32(a, 7), bind::i32(a, 8), bind::i32(a, 9),
                                                      bind::num(a, 10), bind::num(a, 11), bind::num(a, 12), bind::num(a, 13), bind::i32(a, 14));
  a.GetReturnValue().Set(ok);
}
// fillSolid(dst, dstW, dstH, xy, subs, nPoints, nSubs, evenodd, aa, r, g, b, a, mode, boxX0, boxY0, boxX1, boxY1, clips, nClips)
void FillSolid(const v8::FunctionCallbackInfo<v8::Value>& a) {
  bind::Bytes d = a.Length() > 0 ? bind::bytes(a[0]) : bind::Bytes{};
  bind::Bytes xy = a.Length() > 3 && a[3]->IsFloat64Array() ? bind::bytes(a[3]) : bind::Bytes{};
  bind::Bytes subs = a.Length() > 4 && a[4]->IsInt32Array() ? bind::bytes(a[4]) : bind::Bytes{};
  bind::Bytes clips = a.Length() > 18 && a[18]->IsInt32Array() ? bind::bytes(a[18]) : bind::Bytes{};
  const int nPoints = bind::i32(a, 5), nSubs = bind::i32(a, 6), nClips = bind::i32(a, 19);
  if (!d.ok || (nPoints > 0 && (!xy.ok || xy.len < (size_t)nPoints * 2 * sizeof(double))) || (nSubs > 0 && (!subs.ok || subs.len < (size_t)nSubs * 2 * sizeof(int32_t)))) {
    a.GetReturnValue().Set(false); return;
  }
  if (nClips < 0 || (nClips > 0 && (!clips.ok || clips.len < (size_t)nClips * 4 * sizeof(int32_t)))) { a.GetReturnValue().Set(false); return; }
  const bool ok = img::fillSolid(d.data, d.len, bind::i32(a, 1), bind::i32(a, 2),
                                  nPoints ? reinterpret_cast<const double*>(xy.data) : nullptr, nPoints,
                                  nSubs ? reinterpret_cast<const int*>(subs.data) : nullptr, nSubs,
                                  bind::boolean(a, 7), bind::boolean(a, 8), bind::num(a, 9), bind::num(a, 10), bind::num(a, 11), bind::num(a, 12), bind::i32(a, 13),
                                  bind::i32(a, 14), bind::i32(a, 15), bind::i32(a, 16), bind::i32(a, 17),
                                  nClips ? reinterpret_cast<const int*>(clips.data) : nullptr, nClips);
  a.GetReturnValue().Set(ok);
}

}  // namespace

void installImages(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc) {
  v8::Isolate* iso = isolateOf(ctx);
  v8::Local<v8::Object> img = bind::obj(ctx, native, "img");
  v8::Local<v8::Value> data = newExternal(iso, &svc);  // HostServices outlives the isolate
  bind::fn(ctx, img, "decode", Decode, data);
  bind::fn(ctx, img, "encodePng", EncodePng);
  bind::fn(ctx, img, "resize", Resize);
  bind::fn(ctx, img, "fillRect", FillRect);
  bind::fn(ctx, img, "clearRect", ClearRect);
  bind::fn(ctx, img, "shiftRect", ShiftRect);
  bind::fn(ctx, img, "blit", Blit);
  bind::fn(ctx, img, "fillRectLut", FillRectLut);
  bind::fn(ctx, img, "compositeMask", CompositeMask);
  bind::fn(ctx, img, "fillSolid", FillSolid);
  static const Json none;
  const Json& web = svc.config ? svc.config->at("web") : none;

  g_svg = web.bo("svg", false);
#ifdef HOST_HAS_SVG
  if (g_svg) bind::fn(ctx, img, "svgRaster", SvgRaster);
#endif
#ifdef HOST_HAS_CANVAS_TEXT
  // Absent, the runtime measures text by estimate and draws none, as before (runtime/src/images/canvas2d.js).
  if (web.bo("canvasText", false)) {
    bind::fn(ctx, img, "fontLoad", FontLoad);
    bind::fn(ctx, img, "fontSystem", FontSystem);
    bind::fn(ctx, img, "textMeasure", TextMeasure);
    bind::fn(ctx, img, "textRaster", TextRaster);
  }
#endif

}

}  // namespace host
