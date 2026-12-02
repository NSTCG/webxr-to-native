// WP-13: the /host JSON-RPC handler: eval (awaits promises), stats, shot (readback of the last XR frame or the panel), tail.
// A request's "id" comes back in its reply. eval of a promise replies when it settles, from the loop, without
// running the loop inside the call (WP-28a; a nested loop re-entered every task and timer, core/loop.cpp).
#include "js/bridge.h"
#include "core/log.h"
#include "js/bind.h"
#include "js/engine.h"
#include "gl/egl.h"
#include <deque>
#include <map>
#include <memory>
#include <mutex>
// stb_image_write's in-memory encoder lives in the implementation section; the implementation is compiled in img/decode.cpp (WP-05).
extern "C" unsigned char* stbi_write_png_to_mem(const unsigned char* pixels, int stride_bytes, int x, int y, int n, int* out_len);  // C linkage: stb_image_write.h declares it STBIWDEF = extern "C"

namespace host {
namespace {
std::mutex g_logMu; std::deque<std::string> g_log;
std::string b64(const unsigned char* d, size_t n) { static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"; std::string o; size_t i = 0;
  for (; i + 2 < n; i += 3) { uint32_t v = (d[i] << 16) | (d[i + 1] << 8) | d[i + 2]; o += T[v >> 18]; o += T[(v >> 12) & 63]; o += T[(v >> 6) & 63]; o += T[v & 63]; }
  if (i + 1 == n) { uint32_t v = d[i] << 16; o += T[v >> 18]; o += T[(v >> 12) & 63]; o += "=="; } else if (i + 2 == n) { uint32_t v = (d[i] << 16) | (d[i + 1] << 8); o += T[v >> 18]; o += T[(v >> 12) & 63]; o += T[(v >> 6) & 63]; o += '='; } return o; }
std::string jsonStr(const std::string& s) { Json j; j.type = Json::String; j.str = s; return j.dump(); }
}

std::string bridgeEncodeShot(int w, int h, const std::vector<unsigned char>& rgba) {
  std::vector<unsigned char> flipped(rgba.size()); for (int y = 0; y < h; ++y) memcpy(&flipped[(size_t)y * w * 4], &rgba[(size_t)(h - 1 - y) * w * 4], (size_t)w * 4);
  int len = 0; unsigned char* data = stbi_write_png_to_mem(flipped.data(), w * 4, w, h, 4, &len);
  if (!data) return "{\"error\":\"png encode failed\"}"; std::string png = b64(data, len); free(data);
  return "{\"width\":" + std::to_string(w) + ",\"height\":" + std::to_string(h) + ",\"png\":\"" + png + "\"}";
}
void bridgeLog(const std::string& line) { std::lock_guard<std::mutex> g(g_logMu); g_log.push_back(line); if (g_log.size() > 2000) g_log.pop_front(); }

namespace {
// The evals waiting on a promise, by token: the promise's handlers and the timeout each look theirs up, and the
// first to find it replies (the other then finds nothing). Host thread only.
struct PendingEval { std::function<void(const std::string&)> reply; Loop* loop = nullptr; uint32_t timer = 0; };
std::map<double, std::shared_ptr<PendingEval>> g_pending; double g_nextToken = 1;

// {"result": <the value as JSON>} (undefined as null; what JSON cannot spell, as its string).
std::string resultJson(v8::Isolate* iso, v8::Local<v8::Context> ctx, v8::Local<v8::Value> v) {
  if (v->IsUndefined()) return "{\"result\":null}";
  v8::TryCatch tc(iso); v8::Local<v8::String> js; std::string out;
  if (v8::JSON::Stringify(ctx, v).ToLocal(&js)) out = Engine::toStdString(iso, js);
  if (out.empty() || out == "undefined") out = jsonStr(Engine::toStdString(iso, v));
  return "{\"result\":" + out + "}";
}
std::string errorJson(const std::string& e) { return "{\"error\":" + jsonStr(e) + "}"; }

void settle(const v8::FunctionCallbackInfo<v8::Value>& a, bool fulfilled) {
  auto it = g_pending.find(host::callbackData(a).As<v8::Number>()->Value()); if (it == g_pending.end()) return;
  std::shared_ptr<PendingEval> p = it->second; g_pending.erase(it); p->loop->clearTimer(p->timer);
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Value> v = a.Length() ? a[0] : v8::Local<v8::Value>(v8::Undefined(iso));
  std::string text = fulfilled ? resultJson(iso, iso->GetCurrentContext(), v) : errorJson(Engine::toStdString(iso, v));
  p->loop->post([p, text] { p->reply(text); });
}
}  // namespace

void bridgeHandle(Bridge& b, const std::string& text, std::function<void(const std::string&)> replyRaw) {
  std::string err; Json req = Json::parse(text, &err); if (!err.empty()) return replyRaw("{\"error\":" + jsonStr("bad json: " + err) + "}");
  // Every reply is an object: the request's id (any JSON value) goes in first.
  const Json* idp = req.get("id"); std::string id = idp ? idp->dump() : "";
  std::function<void(const std::string&)> reply = id.empty() ? replyRaw : [replyRaw, id](const std::string& r) {
    if (r.size() < 2 || r[0] != '{') return replyRaw(r);
    replyRaw("{\"id\":" + id + (r.size() > 2 ? "," : "") + r.substr(1));
  };
  std::string method = req.s("method"); const Json& p = req.at("params");
  if (method == "eval") {
    std::string now;  // the reply when the value is not a promise
    double timeoutMs = p.n("timeoutMs", 30000); if (!(timeoutMs > 0)) timeoutMs = 30000;
    b.engine->run([&](v8::Isolate* iso, v8::Local<v8::Context> ctx) {
      v8::TryCatch tc(iso); v8::ScriptOrigin origin = HOST_SCRIPT_ORIGIN(iso, bind::str(iso, "bridge"));
      v8::Local<v8::Script> s; v8::Local<v8::Value> v;
      if (!v8::Script::Compile(ctx, bind::str(iso, p.s("expression")), &origin).ToLocal(&s) || !s->Run(ctx).ToLocal(&v)) { now = errorJson(tc.HasCaught() ? Engine::toStdString(iso, tc.Exception()) : "compile failed"); return; }
      if (!v->IsPromise() || !b.loop) { now = resultJson(iso, ctx, v); return; }
      double token = g_nextToken++;
      auto pe = std::make_shared<PendingEval>(); pe->reply = reply; pe->loop = b.loop;
      v8::Local<v8::Function> onOk, onErr;
      if (!v8::Function::New(ctx, [](const v8::FunctionCallbackInfo<v8::Value>& a) { settle(a, true); }, v8::Number::New(iso, token)).ToLocal(&onOk) ||
          !v8::Function::New(ctx, [](const v8::FunctionCallbackInfo<v8::Value>& a) { settle(a, false); }, v8::Number::New(iso, token)).ToLocal(&onErr) ||
          v.As<v8::Promise>()->Then(ctx, onOk, onErr).IsEmpty()) { now = errorJson("cannot wait on the promise"); return; }
      pe->timer = b.loop->setTimer(timeoutMs, false, [token, timeoutMs] {
        auto it = g_pending.find(token); if (it == g_pending.end()) return;
        auto pe = it->second; g_pending.erase(it);
        char m[96]; snprintf(m, sizeof m, "promise still pending after %.0f ms (timeoutMs)", timeoutMs); pe->reply(errorJson(m));
      });
      g_pending[token] = pe;
      iso->PerformMicrotaskCheckpoint();  // an already-settled promise replies now (a loop task: no JS below us)
    });
    if (!now.empty()) reply(now);
    return;
  }
  if (method == "stats") return reply(b.stats ? b.stats() : "{}");
  if (method == "tail") { int n = (int)p.n("n", 100); std::lock_guard<std::mutex> g(g_logMu); Json arr; arr.type = Json::Array; int start = std::max(0, (int)g_log.size() - n); for (size_t i = start; i < g_log.size(); ++i) { Json s; s.type = Json::String; s.str = g_log[i]; arr.arr.push_back(s); } return reply("{\"result\":" + arr.dump() + "}"); }
  if (method == "shot") { int eye = p.s("eye", "left") == "right" ? 1 : 0; if (!b.shot) return reply("{\"error\":\"no frame source\"}"); b.shot(eye, reply); return; }
  reply("{\"error\":" + jsonStr("unknown method " + method) + "}");
}
}  // namespace host
