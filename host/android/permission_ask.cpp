#include "android/permission_ask.h"
#include <cstdio>
#include <deque>
#include <sys/stat.h>
#include "android/jni_env.h"
#include "android/permissions.h"
#include "core/log.h"
#include "core/loop.h"
#include "js/natives.h"
#include "xr/openxr_device.h"

namespace host {
namespace {
bool activityBool(HostServices* svc, const char* method, const char* sig, const char* arg = nullptr) {
  if (!svc->javaVm || !svc->activity) return false;
  JniEnv e(svc->javaVm); if (!e.env) return false;
  jobject act = (jobject)svc->activity; jclass cls = e.env->GetObjectClass(act);
  jmethodID m = e.env->GetMethodID(cls, method, sig); jboolean r = JNI_FALSE;
  if (!m) e.env->ExceptionClear();
  else if (arg) { jstring s = e.env->NewStringUTF(arg); r = e.env->CallBooleanMethod(act, m, s); e.env->DeleteLocalRef(s); }
  else r = e.env->CallBooleanMethod(act, m);
  if (e.env->ExceptionCheck()) { e.env->ExceptionClear(); r = JNI_FALSE; }
  e.env->DeleteLocalRef(cls);
  return r == JNI_TRUE;
}
// What a system dialog over the app takes away: the activity resumed, its window focused, the XR session FOCUSED.
void signals(HostServices* svc, bool out[3]) {
  out[0] = svc->appResumed && *svc->appResumed;
  out[1] = activityBool(svc, "hasWindowFocus", "()Z");
  out[2] = svc->xr && svc->xr->state() == XR_SESSION_STATE_FOCUSED;
}
}  // namespace

bool PermissionAsk::granted() const {
  for (const std::string& n : names_) if (!hasPermission(svc_->javaVm, svc_->activity, n.c_str())) return false;
  return true;
}
bool PermissionAsk::deniedBefore() const { struct stat st; return stat((svc_->filesDir + "/" + marker_).c_str(), &st) == 0; }
bool PermissionAsk::rationale() const {
  for (const std::string& n : names_)
    if (!hasPermission(svc_->javaVm, svc_->activity, n.c_str()) && activityBool(svc_, "shouldShowRequestPermissionRationale", "(Ljava/lang/String;)Z", n.c_str())) return true;
  return false;
}
std::string PermissionAsk::names() const {
  std::string s; for (const std::string& n : names_) { if (!s.empty()) s += ", "; s += n.substr(n.rfind('.') + 1); }
  return s;
}
const char* PermissionAsk::state() const {
  if (granted()) return "granted";
  if (deniedThisRun_ || (deniedBefore() && !rationale())) return "denied";
  return "prompt";
}

namespace {
// The app's one permission request at a time: who is being asked, who waits, and since when the next has been
// held back for the dialog before it to leave.
struct Queue { std::deque<PermissionAsk*> waiting; PermissionAsk* active = nullptr; uint32_t timer = 0; double heldSince = -1; } g_queue;
constexpr double kHoldMs = 5000;  // at most this long for the app to be resumed again before the next request
}  // namespace

void PermissionAsk::request(std::function<void(bool)> done) {
  if (granted()) { done(true); return; }
  waiters_.push_back(std::move(done));
  if (queued_) return;
  queued_ = true; g_queue.waiting.push_back(this);
  pump(svc_);
}

void PermissionAsk::pump(HostServices* svc) {
  if (g_queue.active || g_queue.waiting.empty()) return;
  // Not while the app is paused: a dialog (the request before this one, answered a moment ago) is still leaving,
  // and Android would cancel a request made under it.
  const double now = svc->loop->now();
  if (svc->appResumed && !*svc->appResumed) {
    if (g_queue.heldSince < 0) g_queue.heldSince = now;
    if (now - g_queue.heldSince < kHoldMs) {
      if (!g_queue.timer) g_queue.timer = svc->loop->setTimer(100, true, [svc] { pump(svc); });
      return;
    }
  }
  if (g_queue.timer) { svc->loop->clearTimer(g_queue.timer); g_queue.timer = 0; }
  g_queue.heldSince = -1;
  PermissionAsk* a = g_queue.waiting.front(); g_queue.waiting.pop_front();
  g_queue.active = a;
  a->start();
}

void PermissionAsk::finish(bool ok) {
  if (g_queue.active == this) g_queue.active = nullptr;
  queued_ = false;
  if (!ok) deniedThisRun_ = true;
  std::vector<std::function<void(bool)>> waiters; waiters.swap(waiters_);
  HostServices* svc = svc_;
  for (auto& w : waiters) w(ok);  // one of them may ask again: the queue is free by now
  pump(svc);
}

void PermissionAsk::start() {
  if (granted()) { finish(true); return; }  // granted while it waited (by the request before it, or in the settings)
  if (deniedBefore() && !rationale()) {
    HOST_LOGW("%s: %s was denied for good; the system shows no dialog (allow it in the app's settings)", tag_, names().c_str());
    finish(false); return;
  }
  std::vector<std::string> ask;
  for (const std::string& n : names_) if (!hasPermission(svc_->javaVm, svc_->activity, n.c_str())) ask.push_back(n);
  requestPermissions(svc_->javaVm, svc_->activity, ask);
  watch_ = Watch{}; watch_.t0 = svc_->loop->now();
  signals(svc_, watch_.seen);
  HOST_LOGI("%s: asked for %s (resumed %d, window focus %d, XR focused %d)", tag_, names().c_str(), watch_.seen[0], watch_.seen[1], watch_.seen[2]);
  timer_ = svc_->loop->setTimer(100, true, [this] {
    const double now = svc_->loop->now();
    bool sig[3]; signals(svc_, sig);
    bool away = false;
    for (int i = 0; i < 3; i++) if (watch_.seen[i] && !sig[i]) away = true;
    if (!away) for (int i = 0; i < 3; i++) watch_.seen[i] = watch_.seen[i] || sig[i];  // what the app has had since it asked
    bool finished = false, ok = false;
    if (granted()) {
      // Granted: the page carries on once the dialog has left the screen (a camera opens only in a resumed app),
      // or a second later where that never shows.
      if (watch_.grantedAt == 0) watch_.grantedAt = now;
      if (!away || now - watch_.grantedAt >= 1000) finished = ok = true;
    } else if (away) {
      if (!watch_.away) HOST_LOGI("%s: permission dialog up (the page lost focus)", tag_);
      watch_.away = true; watch_.backAt = 0;
    } else if (watch_.away) {
      if (watch_.backAt == 0) watch_.backAt = now;
      else if (now - watch_.backAt >= 400) {
        finished = true; ok = granted();
        // This asker's own dialog (no other request is out while it is watched) was answered with no: remembered,
        // so a later "denied for good" can be told from "never asked".
        if (!ok) { if (FILE* f = fopen((svc_->filesDir + "/" + marker_).c_str(), "w")) fclose(f); }
      }
    } else if (now - watch_.t0 > 10000) { HOST_LOGW("%s: no permission dialog appeared in 10 s", tag_); finished = true; }
    if (!finished) return;
    PermissionAsk* self = this;  // clearing the timer may free this closure, and its captured `this` with it
    self->svc_->loop->clearTimer(self->timer_); self->timer_ = 0;
    self->finish(ok);
  });
}

}  // namespace host
