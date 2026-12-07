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
// Is an XR session running (begun and not on its way out)? One that has ended gives its focus back to nobody.
bool xrRunning(HostServices* svc) {
  if (!svc->xr) return false;
  const XrSessionState s = svc->xr->state();
  return s == XR_SESSION_STATE_READY || s == XR_SESSION_STATE_SYNCHRONIZED || s == XR_SESSION_STATE_VISIBLE || s == XR_SESSION_STATE_FOCUSED;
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
bool PermissionAsk::marked(const char* suffix) const { struct stat st; return stat((svc_->filesDir + "/" + marker_ + suffix).c_str(), &st) == 0; }
bool PermissionAsk::deniedBefore() const { return marked(""); }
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
bool PermissionAsk::deniedOnRecordOnly() const { return !deniedThisRun_ && !granted() && deniedBefore() && !rationale(); }

namespace {
// The app's one permission request at a time: who is being asked, who waits, and since when the next has been
// held back for the dialog before it to leave.
struct Queue { std::deque<PermissionAsk*> waiting; PermissionAsk* active = nullptr; uint32_t timer = 0; } g_queue;
constexpr double kNoDialogMs = 10000;     // a request that shows no dialog in this long shows none
constexpr double kNoDialogFinalMs = 2000; // the same where the marker says none will come (they show within half a second)
constexpr double kBackMs = 400;           // the app has to stay back this long for the dialog to count as gone
constexpr double kAwayMaxMs = 120000;     // a dialog left unanswered this long is given up on
// A dialog that is gone again within this long was not shown to anybody: for a permission refused for good, Android
// (Horizon OS v210) starts its permission activity and finishes it at once, 0.1 to 0.3 s of lost focus on a Quest 3.
constexpr double kSelfAnswerMs = 700;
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
  // Not while the app is paused, however long that lasts: a dialog is over it (the request before this one,
  // answered a moment ago and still leaving, or given up on and still up), and Android would cancel a request made
  // under it. Nothing a page asked for can use a permission before the app is back anyway.
  if (svc->appResumed && !*svc->appResumed) {
    if (!g_queue.timer) g_queue.timer = svc->loop->setTimer(100, true, [svc] { pump(svc); });
    return;
  }
  if (g_queue.timer) { svc->loop->clearTimer(g_queue.timer); g_queue.timer = 0; }
  PermissionAsk* a = g_queue.waiting.front(); g_queue.waiting.pop_front();
  g_queue.active = a;
  a->start();
}

void PermissionAsk::mark(bool on, const char* suffix) {
  const std::string path = svc_->filesDir + "/" + marker_ + suffix;
  if (on) { if (FILE* f = fopen(path.c_str(), "w")) fclose(f); } else remove(path.c_str());
}

void PermissionAsk::finish(Outcome o) {
  if (g_queue.active == this) g_queue.active = nullptr;
  queued_ = false;
  // Refused is 'denied' for the rest of this run; a dialog nobody answered leaves the state as it was ('prompt').
  if (o == Outcome::Refused || o == Outcome::RefusedForGood) deniedThisRun_ = true;
  if (o == Outcome::RefusedForGood) mark(true);
  if (o != Outcome::Unanswered && blips_) { blips_ = 0; mark(false, ".once"); }
  const bool ok = o == Outcome::Granted;
  std::vector<std::function<void(bool)>> waiters; waiters.swap(waiters_);
  HostServices* svc = svc_;
  for (auto& w : waiters) w(ok);  // one of them may ask again: the queue is free by now
  pump(svc);
}

void PermissionAsk::start() {
  if (granted()) { finish(Outcome::Granted); return; }  // granted while it waited (by the request before it, or in the settings)
  // Asked whatever the marker says: where Android shows no dialog the request costs nothing, and where it shows
  // one after all (the permission was reset in the settings) the marker was out of date.
  watch_ = Watch{}; watch_.t0 = svc_->loop->now(); watch_.pauses0 = svc_->appPauses ? *svc_->appPauses : 0;
  if (!blips_ && marked(".once")) blips_ = 1;  // the run before ended on one dialog gone without an answer
  watch_.rationale0 = rationale(); watch_.final = deniedBefore() && !watch_.rationale0;
  std::vector<std::string> ask;
  for (const std::string& n : names_) if (!hasPermission(svc_->javaVm, svc_->activity, n.c_str())) ask.push_back(n);
  requestPermissions(svc_->javaVm, svc_->activity, ask);
  signals(svc_, watch_.seen);
  watch_.front0 = watch_.seen[0] || watch_.seen[1] || watch_.seen[2];
  HOST_LOGI("%s: asked for %s (resumed %d, window focus %d, XR focused %d%s%s)", tag_, names().c_str(), watch_.seen[0], watch_.seen[1], watch_.seen[2],
            watch_.rationale0 ? "; refused once before" : "", watch_.final ? "; refused for good before, no dialog expected" : "");
  timer_ = svc_->loop->setTimer(100, true, [this] {
    const double now = svc_->loop->now();
    bool sig[3]; signals(svc_, sig);
    // A session that ended since (the page left XR while the dialog was up) is not coming back into focus.
    if (watch_.seen[2] && !sig[2] && !xrRunning(svc_)) watch_.seen[2] = false;
    bool away = false;
    for (int i = 0; i < 3; i++) if (watch_.seen[i] && !sig[i]) away = true;
    if (!away) for (int i = 0; i < 3; i++) watch_.seen[i] = watch_.seen[i] || sig[i];  // what the app has had since it asked
    // Paused and back between two looks: a permission activity Android started and finished by itself (50 ms on a
    // Quest 3), gone before it could be seen. The dialog came and went now.
    if (!away && !watch_.away && svc_->appPauses && *svc_->appPauses != watch_.pauses0) {
      HOST_LOGI("%s: the app was paused and back between two looks", tag_);
      watch_.away = true; watch_.awayAt = watch_.backAt = now;
    }
    bool finished = false; Outcome outcome = Outcome::Unanswered;
    if (granted()) {
      // Granted: the page carries on once the dialog has left the screen (a camera opens only in a resumed app),
      // or a second later where that never shows.
      if (watch_.grantedAt == 0) watch_.grantedAt = now;
      if (!away || now - watch_.grantedAt >= 1000) { finished = true; outcome = Outcome::Granted; }
    } else if (away) {
      if (!watch_.away) {
        HOST_LOGI("%s: permission dialog up (the page lost focus)", tag_);
        watch_.awayAt = now;
      }
      watch_.away = true; watch_.backAt = 0;
      // A dialog that stays, where the marker said none would: the permission was reset in the system's settings.
      if (watch_.final && now - watch_.awayAt >= kSelfAnswerMs) { watch_.final = false; mark(false); HOST_LOGI("%s: a dialog after all: the permission was reset in the settings", tag_); }
      if (now - watch_.awayAt > kAwayMaxMs) { HOST_LOGW("%s: the dialog was not answered in %.0f s; given up on", tag_, kAwayMaxMs / 1000); finished = true; }
    } else if (watch_.away) {
      if (watch_.backAt == 0) watch_.backAt = now;
      else if (now - watch_.backAt >= kBackMs) {
        // The dialog is gone without the grant. Android's rationale flag tells a "don't allow" from a dialog that
        // was only dismissed, and one that answered itself is gone before anybody could have read it (see the header).
        finished = true;
        const bool before = watch_.rationale0, after = rationale(), blip = watch_.backAt - watch_.awayAt < kSelfAnswerMs;
        const char* what = "not answered";
        if (!before && after) { outcome = Outcome::Refused; what = "refused"; }                        // the first "don't allow" raises the flag
        else if (before && !after) { outcome = Outcome::RefusedForGood; what = "refused for good"; }  // the second drops it
        else if (before) {
          // Raised and still raised. On Android that is a dismissal (a second "don't allow" would have dropped the
          // flag). Horizon OS never drops it: a second and a third "don't allow" leave it up (Quest 3, v210, a
          // person tapping), exactly as a dismissal does, and the dialog comes back with every request. There it is
          // taken as the refusal it most likely is: a page that asks again must not put the dialog straight back in
          // front of somebody who just said no. A dialog that was only dismissed costs the rest of this run.
          if (svc_->formFactor != "phone") { outcome = Outcome::Refused; what = "refused again (or dismissed: Horizon OS does not tell)"; }
          else what = "not answered (refused once before)";
        }
        else if (blip) {
          // Never raised, and gone before anybody could have read it: Android answering for a permission refused for
          // good, if the marker said so, or if it happens twice running. Once, with no record, it may as well be a
          // real dialog the system closed as it opened (the headset coming off).
          if (watch_.final || ++blips_ >= 2) { outcome = Outcome::RefusedForGood; what = "refused for good (Android answered it itself)"; }
          else what = "not answered (gone at once: taken as an answer if it happens again)";
        } else {
          // Never raised, and a dialog that stayed: dismissed, or, on Horizon OS, "don't allow" with the selection
          // saved, which makes the refusal final without ever raising the flag. The next request tells the two
          // apart (Android answers that one itself), so this dialog counts as the first of the two "gone at once".
          blips_ = 1;
        }
        if (outcome != Outcome::Unanswered) blips_ = 0;
        mark(blips_ > 0, ".once");  // for the next run: the second of two, in a row, is the refusal for good
        HOST_LOGI("%s: the dialog went without a grant after %.1f s: %s", tag_, (watch_.backAt - watch_.awayAt) / 1000, what);
      }
    } else if (now - watch_.t0 > (watch_.final ? kNoDialogFinalMs : kNoDialogMs)) {
      // No dialog: Android answered the request itself, as it does for a permission refused for good. Only where
      // the app was in front when it asked: a request made from behind something else may have been cancelled, or
      // its dialog be up unseen, and the app coming to the front later says nothing about either.
      const bool inFront = watch_.front0;
      if (!inFront) HOST_LOGW("%s: the app was not in front to see a dialog; not taken as an answer", tag_);
      else if (!watch_.final) HOST_LOGW("%s: no permission dialog appeared in %.0f s; taken as refused for good", tag_, kNoDialogMs / 1000);
      finished = true; outcome = inFront ? Outcome::RefusedForGood : Outcome::Unanswered;
    }
    if (!finished) return;
    PermissionAsk* self = this;  // clearing the timer may free this closure, and its captured `this` with it
    self->svc_->loop->clearTimer(self->timer_); self->timer_ = 0;
    self->finish(outcome);
  });
}

}  // namespace host
