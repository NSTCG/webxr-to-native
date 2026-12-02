// WP-09: Meta Platform SDK → __native.platform (entitlement, user, leaderboards, achievements, in-app purchases).
// The SDK's C API through the loader in the APK (platform/ovr_api.h: Maven Central's Android Platform SDK, put in by
// tools/pack.mjs when host.json sets app.metaAppId), opened at run time. Without an app id, without the loader (a
// phone build, the desktop hosts) installPlatform installs nothing and navigator.horizon stays absent, which is the
// web providers' cue.
#include "js/natives.h"
#include "js/bind.h"
#include "js/engine.h"
#include "core/log.h"
#include <map>
#include <string>
#include <vector>

#ifdef __ANDROID__
#include "platform/ovr_api.h"
#include <dlfcn.h>
#include <jni.h>

namespace host {
namespace ovr {
bool load() {
  static int state = -1;  // -1 not tried, 0 failed, 1 loaded
  if (state >= 0) return state == 1;
  state = 0;
  void* lib = dlopen("libovrplatformloader.so", RTLD_NOW | RTLD_LOCAL);
  if (!lib) { HOST_LOGW("Meta Platform SDK: %s", dlerror()); return false; }
  const char* missing = nullptr;
#define HOST_OVR_RESOLVE(ret, name, params) name = reinterpret_cast<ret(*) params>(dlsym(lib, #name)); if (!name && !missing) missing = #name;
  HOST_OVR_FUNCTIONS(HOST_OVR_RESOLVE)
#undef HOST_OVR_RESOLVE
  if (missing) {
    HOST_LOGE("Meta Platform SDK: libovrplatformloader.so has no %s", missing);
#define HOST_OVR_RESET(ret, name, params) name = nullptr;
    HOST_OVR_FUNCTIONS(HOST_OVR_RESET)
#undef HOST_OVR_RESET
    return false;
  }
  state = 1; return true;
}
}  // namespace ovr
using namespace ovr;
namespace {
HostServices* g_svc = nullptr;
bool g_inited = false;
struct Pending { v8::Global<v8::Promise::Resolver> resolver; std::string kind; v8::Global<v8::Array> rows; };  // rows: a paged answer's pages so far
std::map<ovrRequest, Pending> g_pending;

v8::Local<v8::Promise> promiseFor(v8::Isolate* iso, ovrRequest req, const char* kind) {
  v8::Local<v8::Context> ctx = iso->GetCurrentContext(); auto r = v8::Promise::Resolver::New(ctx).ToLocalChecked();
  if (req == invalidRequestID) { r->Reject(ctx, v8::Exception::Error(bind::str(iso, std::string(kind) + ": request failed"))).Check(); return r->GetPromise(); }
  Pending p; p.resolver.Reset(iso, r); p.kind = kind; g_pending[req] = std::move(p); return r->GetPromise();
}
void rejectError(v8::Isolate* iso, v8::Local<v8::Context> ctx, v8::Local<v8::Promise::Resolver> r, ovrMessageHandle m) {
  ovrErrorHandle e = ovr_Message_GetError(m); std::string msg = e ? ovr_Error_GetMessage(e) : "unknown"; int code = e ? ovr_Error_GetCode(e) : 0;
  v8::Local<v8::Object> err = v8::Exception::Error(bind::str(iso, msg)).As<v8::Object>(); bind::setNum(ctx, err, "code", code); r->Reject(ctx, err).Check();
}

void pInit(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate(); std::string appId = bind::string(a, 0);
  JNIEnv* env = nullptr; g_svc->host ? (void)0 : (void)0;
  JavaVM* vm = (JavaVM*)g_svc->javaVm; jobject activity = (jobject)g_svc->activity;
  vm->GetEnv((void**)&env, JNI_VERSION_1_6);
  ovrRequest req = ovr_PlatformInitializeAndroidAsynchronous(appId.c_str(), activity, env);
  g_inited = req != invalidRequestID; HOST_LOGI("ovr_PlatformInitializeAndroidAsynchronous(%s): %s", appId.c_str(), g_inited ? "ok" : "failed");
  a.GetReturnValue().Set(promiseFor(iso, req, "init"));
}
void pEntitled(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_Entitlement_GetIsViewerEntitled(), "entitled")); }
void pUser(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_User_GetLoggedInUser(), "user")); }
// The viewer's age category (Meta's Get Age Category API, mandatory for a Mixed Ages listing): "child" | "teen" | "adult" | "unknown".
void pAge(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_UserAgeCategory_Get(), "age")); }
void pLbWrite(const v8::FunctionCallbackInfo<v8::Value>& a) { std::string name = bind::string(a, 0); long long score = (long long)bind::num(a, 1); bool force = bind::boolean(a, 3, false); std::string extra = bind::string(a, 2);
  a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_Leaderboard_WriteEntry(name.c_str(), score, extra.empty() ? nullptr : extra.data(), (unsigned)extra.size(), force), "lbWrite")); }
void pLbRead(const v8::FunctionCallbackInfo<v8::Value>& a) { std::string name = bind::string(a, 0); int limit = bind::i32(a, 1, 10); std::string filter = bind::string(a, 2), start = bind::string(a, 3);
  ovrLeaderboardFilterType f = filter == "friends" ? ovrLeaderboard_FilterFriends : ovrLeaderboard_FilterNone; ovrLeaderboardStartAt s = start == "centered" ? ovrLeaderboard_StartAtCenteredOnViewer : start == "viewer" ? ovrLeaderboard_StartAtCenteredOnViewerOrTop : ovrLeaderboard_StartAtTop;
  a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_Leaderboard_GetEntries(name.c_str(), limit, f, s), "lbRead")); }
void pAchUnlock(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_Achievements_Unlock(bind::string(a, 0).c_str()), "achUnlock")); }
void pAchAdd(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_Achievements_AddCount(bind::string(a, 0).c_str(), (unsigned long long)bind::num(a, 1, 1)), "achAdd")); }
void pAchBits(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_Achievements_AddFields(bind::string(a, 0).c_str(), bind::string(a, 1).c_str()), "achBits")); }
void pAchAll(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_Achievements_GetAllProgress(), "achAll")); }
// In-app purchases (add-ons: durables and consumables). iapProducts(skus[]) -> [{ sku, name, description, type,
// formattedPrice, currency, amountInHundredths }]; iapPurchases() -> [{ sku, purchaseId, type, grantTime,
// expirationTime, developerPayload }]; iapCheckout(sku) -> that purchase (rejects when the person backs out);
// iapConsume(sku) -> true. type: "durable" | "consumable" | "subscription" | "unknown".
void pIapProducts(const v8::FunctionCallbackInfo<v8::Value>& a) {
  v8::Isolate* iso = a.GetIsolate(); v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  std::vector<std::string> skus;
  if (a.Length() && a[0]->IsArray()) { auto arr = a[0].As<v8::Array>(); for (uint32_t i = 0; i < arr->Length(); ++i) { v8::Local<v8::Value> v; if (arr->Get(ctx, i).ToLocal(&v)) { v8::String::Utf8Value u(iso, v); if (u.length()) skus.emplace_back(*u, u.length()); } } }
  if (skus.empty()) { auto r = v8::Promise::Resolver::New(ctx).ToLocalChecked(); r->Resolve(ctx, v8::Array::New(iso)).Check(); a.GetReturnValue().Set(r->GetPromise()); return; }
  std::vector<const char*> ptrs; for (auto& s : skus) ptrs.push_back(s.c_str());
  a.GetReturnValue().Set(promiseFor(iso, ovr_IAP_GetProductsBySKU(ptrs.data(), (int)ptrs.size()), "iapProducts"));
}
void pIapPurchases(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_IAP_GetViewerPurchases(), "iapPurchases")); }
void pIapCheckout(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_IAP_LaunchCheckoutFlow(bind::string(a, 0).c_str()), "iapCheckout")); }
void pIapConsume(const v8::FunctionCallbackInfo<v8::Value>& a) { a.GetReturnValue().Set(promiseFor(a.GetIsolate(), ovr_IAP_ConsumePurchase(bind::string(a, 0).c_str()), "iapConsume")); }

const char* productType(ovrProductType t) { return t == ovrProductType_DURABLE ? "durable" : t == ovrProductType_CONSUMABLE ? "consumable" : t == ovrProductType_SUBSCRIPTION ? "subscription" : "unknown"; }
const char* orEmpty(const char* s) { return s ? s : ""; }
v8::Local<v8::Object> productObject(v8::Isolate* iso, v8::Local<v8::Context> ctx, ovrProductHandle p) {
  v8::Local<v8::Object> o = v8::Object::New(iso);
  bind::setStr(ctx, o, "sku", orEmpty(ovr_Product_GetSKU(p))); bind::setStr(ctx, o, "name", orEmpty(ovr_Product_GetName(p))); bind::setStr(ctx, o, "description", orEmpty(ovr_Product_GetDescription(p)));
  bind::setStr(ctx, o, "type", productType(ovr_Product_GetType(p))); bind::setStr(ctx, o, "formattedPrice", orEmpty(ovr_Product_GetFormattedPrice(p)));
  ovrPriceHandle price = ovr_Product_GetPrice(p);
  bind::setStr(ctx, o, "currency", price ? orEmpty(ovr_Price_GetCurrency(price)) : ""); bind::setNum(ctx, o, "amountInHundredths", price ? (double)ovr_Price_GetAmountInHundredths(price) : 0);
  return o;
}
v8::Local<v8::Object> purchaseObject(v8::Isolate* iso, v8::Local<v8::Context> ctx, ovrPurchaseHandle p) {
  v8::Local<v8::Object> o = v8::Object::New(iso);
  bind::setStr(ctx, o, "sku", orEmpty(ovr_Purchase_GetSKU(p))); bind::setStr(ctx, o, "purchaseId", orEmpty(ovr_Purchase_GetPurchaseStrID(p))); bind::setStr(ctx, o, "type", productType(ovr_Purchase_GetType(p)));
  bind::setNum(ctx, o, "grantTime", (double)ovr_Purchase_GetGrantTime(p)); bind::setNum(ctx, o, "expirationTime", (double)ovr_Purchase_GetExpirationTime(p)); bind::setStr(ctx, o, "developerPayload", orEmpty(ovr_Purchase_GetDeveloperPayload(p)));
  return o;
}
// A paged answer: this page's rows after the ones before it; with another page to come the promise moves to that request.
template <class Elem> bool pageRows(v8::Isolate* iso, v8::Local<v8::Context> ctx, Pending& p, size_t n, Elem elem, bool more, ovrRequest next) {
  v8::Local<v8::Array> rows = p.rows.IsEmpty() ? v8::Array::New(iso) : p.rows.Get(iso);
  uint32_t at = rows->Length();
  for (size_t i = 0; i < n; ++i) rows->Set(ctx, at++, elem(i)).Check();
  if (more && next != invalidRequestID) { Pending q; q.resolver.Reset(iso, p.resolver.Get(iso)); q.kind = p.kind; q.rows.Reset(iso, rows); g_pending[next] = std::move(q); return false; }
  p.resolver.Get(iso)->Resolve(ctx, rows).Check(); return true;
}

void settle(v8::Isolate* iso, v8::Local<v8::Context> ctx, Pending& p, ovrMessageHandle m) {
  v8::Local<v8::Promise::Resolver> r = p.resolver.Get(iso);
  if (ovr_Message_IsError(m)) return rejectError(iso, ctx, r, m);
  const std::string& k = p.kind;
  if (k == "init") { r->Resolve(ctx, v8::Boolean::New(iso, true)).Check(); return; }
  if (k == "entitled") { r->Resolve(ctx, v8::Boolean::New(iso, true)).Check(); return; }
  if (k == "age") { ovrUserAccountAgeCategoryHandle h = ovr_Message_GetUserAccountAgeCategory(m); ovrAccountAgeCategory c = h ? ovr_UserAccountAgeCategory_GetAgeCategory(h) : ovrAccountAgeCategory_Unknown;
    const char* s = c == ovrAccountAgeCategory_Ch ? "child" : c == ovrAccountAgeCategory_Tn ? "teen" : c == ovrAccountAgeCategory_Ad ? "adult" : "unknown"; r->Resolve(ctx, bind::str(iso, s)).Check(); return; }
  if (k == "user") { ovrUserHandle u = ovr_Message_GetUser(m); v8::Local<v8::Object> o = v8::Object::New(iso); bind::setStr(ctx, o, "id", std::to_string(ovr_User_GetID(u))); bind::setStr(ctx, o, "displayName", ovr_User_GetDisplayName(u) ? ovr_User_GetDisplayName(u) : ""); bind::setStr(ctx, o, "oculusId", ovr_User_GetOculusID(u) ? ovr_User_GetOculusID(u) : ""); bind::setStr(ctx, o, "imageUrl", ovr_User_GetImageUrl(u) ? ovr_User_GetImageUrl(u) : ""); r->Resolve(ctx, o).Check(); return; }
  if (k == "lbWrite") { ovrLeaderboardUpdateStatusHandle s = ovr_Message_GetLeaderboardUpdateStatus(m); v8::Local<v8::Object> o = v8::Object::New(iso); bind::setBool(ctx, o, "updated", s ? ovr_LeaderboardUpdateStatus_GetDidUpdate(s) : false); r->Resolve(ctx, o).Check(); return; }
  if (k == "lbRead") { ovrLeaderboardEntryArrayHandle arr = ovr_Message_GetLeaderboardEntryArray(m); size_t n = ovr_LeaderboardEntryArray_GetSize(arr); v8::Local<v8::Array> rows = v8::Array::New(iso, (int)n);
    for (size_t i = 0; i < n; ++i) { ovrLeaderboardEntryHandle e = ovr_LeaderboardEntryArray_GetElement(arr, i); v8::Local<v8::Object> o = v8::Object::New(iso); bind::setNum(ctx, o, "rank", ovr_LeaderboardEntry_GetRank(e)); bind::setNum(ctx, o, "score", (double)ovr_LeaderboardEntry_GetScore(e)); bind::setNum(ctx, o, "timestamp", (double)ovr_LeaderboardEntry_GetTimestamp(e));
      ovrUserHandle u = ovr_LeaderboardEntry_GetUser(e); bind::setStr(ctx, o, "userId", u ? std::to_string(ovr_User_GetID(u)) : ""); bind::setStr(ctx, o, "displayName", u && ovr_User_GetDisplayName(u) ? ovr_User_GetDisplayName(u) : "");
      unsigned ex = ovr_LeaderboardEntry_GetExtraDataLength(e); const void* ed = ovr_LeaderboardEntry_GetExtraData(e); bind::setStr(ctx, o, "extra", ed && ex ? std::string((const char*)ed, ex) : ""); rows->Set(ctx, (uint32_t)i, o).Check(); }
    v8::Local<v8::Object> o = v8::Object::New(iso); bind::set(ctx, o, "entries", rows); bind::setNum(ctx, o, "total", (double)ovr_LeaderboardEntryArray_GetTotalCount(arr)); bind::setBool(ctx, o, "hasNext", ovr_LeaderboardEntryArray_HasNextPage(arr)); r->Resolve(ctx, o).Check(); return; }
  if (k == "achUnlock" || k == "achAdd" || k == "achBits") { ovrAchievementUpdateHandle u = ovr_Message_GetAchievementUpdate(m); v8::Local<v8::Object> o = v8::Object::New(iso); bind::setBool(ctx, o, "justUnlocked", u ? ovr_AchievementUpdate_GetJustUnlocked(u) : false); r->Resolve(ctx, o).Check(); return; }
  if (k == "achAll") { ovrAchievementProgressArrayHandle arr = ovr_Message_GetAchievementProgressArray(m); size_t n = ovr_AchievementProgressArray_GetSize(arr); v8::Local<v8::Array> rows = v8::Array::New(iso, (int)n);
    for (size_t i = 0; i < n; ++i) { ovrAchievementProgressHandle p2 = ovr_AchievementProgressArray_GetElement(arr, i); v8::Local<v8::Object> o = v8::Object::New(iso); bind::setStr(ctx, o, "name", ovr_AchievementProgress_GetName(p2)); bind::setBool(ctx, o, "unlocked", ovr_AchievementProgress_GetIsUnlocked(p2)); bind::setNum(ctx, o, "count", (double)ovr_AchievementProgress_GetCount(p2)); bind::setStr(ctx, o, "bitfield", ovr_AchievementProgress_GetBitfield(p2) ? ovr_AchievementProgress_GetBitfield(p2) : ""); bind::setNum(ctx, o, "unlockTime", (double)ovr_AchievementProgress_GetUnlockTime(p2)); rows->Set(ctx, (uint32_t)i, o).Check(); }
    r->Resolve(ctx, rows).Check(); return; }
  if (k == "iapProducts") { ovrProductArrayHandle arr = ovr_Message_GetProductArray(m); bool more = arr && ovr_ProductArray_HasNextPage(arr);
    pageRows(iso, ctx, p, arr ? ovr_ProductArray_GetSize(arr) : 0, [&](size_t i) { return productObject(iso, ctx, ovr_ProductArray_GetElement(arr, i)); }, more, more ? ovr_IAP_GetNextProductArrayPage(arr) : invalidRequestID); return; }
  if (k == "iapPurchases") { ovrPurchaseArrayHandle arr = ovr_Message_GetPurchaseArray(m); bool more = arr && ovr_PurchaseArray_HasNextPage(arr);
    pageRows(iso, ctx, p, arr ? ovr_PurchaseArray_GetSize(arr) : 0, [&](size_t i) { return purchaseObject(iso, ctx, ovr_PurchaseArray_GetElement(arr, i)); }, more, more ? ovr_IAP_GetNextPurchaseArrayPage(arr) : invalidRequestID); return; }
  if (k == "iapCheckout") { ovrPurchaseHandle pu = ovr_Message_GetPurchase(m); if (pu) r->Resolve(ctx, purchaseObject(iso, ctx, pu)).Check(); else r->Reject(ctx, v8::Exception::Error(bind::str(iso, "iapCheckout: no purchase"))).Check(); return; }
  if (k == "iapConsume") { r->Resolve(ctx, v8::Boolean::New(iso, true)).Check(); return; }
  r->Resolve(ctx, v8::Undefined(iso)).Check();
}
}  // namespace

void installPlatform(v8::Local<v8::Context> ctx, v8::Local<v8::Object> native, HostServices& svc) {
  g_svc = &svc;
  const Json& id = svc.config->at("app").at("metaAppId");
  if (svc.formFactor == "phone" || id.type != Json::String || id.str.empty()) { HOST_LOGI("no app.metaAppId (a string): navigator.horizon absent"); return; }
  if (!ovr::load()) { HOST_LOGW("Meta Platform SDK loader missing from the APK: navigator.horizon absent"); return; }
  v8::Local<v8::Object> p = bind::obj(ctx, native, "platform");
  bind::fn(ctx, p, "init", pInit); bind::fn(ctx, p, "entitled", pEntitled); bind::fn(ctx, p, "user", pUser); bind::fn(ctx, p, "ageCategory", pAge);
  bind::fn(ctx, p, "lbWrite", pLbWrite); bind::fn(ctx, p, "lbRead", pLbRead);
  bind::fn(ctx, p, "achUnlock", pAchUnlock); bind::fn(ctx, p, "achAdd", pAchAdd); bind::fn(ctx, p, "achBits", pAchBits); bind::fn(ctx, p, "achAll", pAchAll);
  bind::fn(ctx, p, "iapProducts", pIapProducts); bind::fn(ctx, p, "iapPurchases", pIapPurchases); bind::fn(ctx, p, "iapCheckout", pIapCheckout); bind::fn(ctx, p, "iapConsume", pIapConsume);
  bind::setBool(ctx, p, "available", true);
}

void platformTick(HostServices& svc) {
  if (!g_inited) return;
  for (;;) {
    ovrMessageHandle m = ovr_PopMessage(); if (!m) break;
    ovrRequest req = ovr_Message_GetRequestID(m);
    auto it = g_pending.find(req);
    if (it != g_pending.end()) { v8::Isolate* iso = svc.engine->isolate(); v8::HandleScope hs(iso); v8::Local<v8::Context> ctx = svc.engine->context(); v8::Context::Scope cs(ctx); settle(iso, ctx, it->second, m); g_pending.erase(it); iso->PerformMicrotaskCheckpoint(); }
    ovr_FreeMessage(m);
  }
}
}  // namespace host

#else
namespace host {
void installPlatform(v8::Local<v8::Context>, v8::Local<v8::Object>, HostServices&) { HOST_LOGI("Meta Platform SDK not bundled; navigator.horizon absent"); }
void platformTick(HostServices&) {}
}
#endif
