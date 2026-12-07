#pragma once
// A runtime permission asked for when the page first needs it (getUserMedia), not at launch, through
// Activity.requestPermissions. The dialog's answer never reaches a NativeActivity, so the request is watched from
// a loop timer: granted once checkSelfPermission says so; otherwise over once the dialog has come and gone. The
// dialog is a system activity over ours, which shows as any of three things the app had: the activity resumed, its
// window focused, the XR session FOCUSED. Whichever of them the app has had since it asked is watched; one dropping
// is the dialog up, all of them back is the dialog gone. (Not only what it had when it asked: a page that asks as
// it loads does so before its window has focus and before any XR session, and the dialog pauses the activity all
// the same.) An XR session that ends meanwhile is no longer waited for, and a dialog nobody answers for two minutes
// is given up on, so one request can never hold up the ones behind it for good.
//
// What a dialog that went away without the grant meant is read off Android's rationale flag, which it raises after
// a first "don't allow" and drops again after the second (or "don't ask again"), and which a dismissal leaves as it
// was (Android 11+):
//   not raised before, raised after     refused: 'denied' for this run; Android shows the dialog again another time
//   raised before, not after            refused for good: remembered with the marker
//   the same before and after           not answered (dismissed, the system menu, the headset taken off): 'prompt'
// Horizon OS has its own rule (a person tapping, Quest 3, v210): its dialog asks whether to save the selection.
// "Don't allow" alone raises the flag and leaves it raised however often it is tapped, and the dialog shows again
// on every later request; "don't allow" with the selection saved is the refusal for good, from the first dialog on
// (the flag never raised then). So on a headset "raised before and after" is read as refused, for this run, like
// the first: it cannot be told from a dismissal, and of the two mistakes the dialog coming straight back after a
// "don't allow" is the worse one. And a first dialog refused with the selection saved looks like one dismissed
// (not raised before or after) until the next request, which Android then answers itself.
// A permission refused for good gets no dialog to answer: Android answers the request itself. On Horizon OS that
// still starts its permission activity, which finishes at once, so the app loses focus for a few tenths of a second.
// A dialog gone that fast is "refused for good" too where the marker already said none would come, or when it
// happens twice running; once, with no record, it is left as not answered (a real dialog the system closed as it
// opened looks the same). So is a request that showed no dialog at all. Gone that fast can be 50 ms, between two of
// the watcher's looks: the activity's pauses are counted (HostServices::appPauses), so it is seen all the same. "Twice
// running" holds across runs (a second file, the marker's name + ".once"): after a "don't allow" with the selection
// saved, the next run's request settles it in half a second, where it used to wait out the ten for a dialog. The marker is what remembers "refused for
// good": with it the state is 'denied' from the start of a later run. The request is made all the same wherever
// something asks, and a dialog that then stays removes the marker: the person reset the permission in the
// system's settings.
//
// One request at a time, for the whole app: Android cancels a requestPermissions made while another is pending, and
// a watcher started then would take the other request's dialog for its own. Every asker (the microphone, the
// camera, the scene data of an XR session) goes through one queue; the next request is made once the dialog before
// it has left the screen (the app is resumed again, however long that takes: a request made under a dialog would be
// cancelled, and its silence read as an answer), and its watcher starts then. Loop thread only.
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace host {
struct HostServices;

class PermissionAsk {
 public:
  // tag: the log's prefix ("mic"). names: asked for together, all of them needed. marker: a file in the app's
  // files directory that says Android shows no dialog for it any more (it keeps no such record an app can read).
  PermissionAsk(const char* tag, std::vector<std::string> names, const char* marker) : tag_(tag), names_(std::move(names)), marker_(marker) {}
  void init(HostServices* svc) { svc_ = svc; }
  bool granted() const;
  const char* state() const;                      // "granted" | "denied" | "prompt"
  // The state is "denied" on the marker alone: nothing was refused in this run. A request is still worth making
  // then (once: its answer settles the state for the run), since the marker cannot know of a permission reset
  // since, in the system's settings or by Android's auto-reset of an unused app. Where Android still refuses, the
  // request costs a few tenths of a second and the marker stays; where it shows the dialog, the marker goes.
  bool deniedOnRecordOnly() const;
  // Refused in this run, by a person or by Android itself: asking again before the next run changes nothing.
  bool refusedThisRun() const { return deniedThisRun_; }
  // done(granted) once, from the loop (or at once). A second call while this asker waits or is being asked hears
  // the same answer.
  void request(std::function<void(bool)> done);

 private:
  static void pump(HostServices* svc);            // starts the queue's next asker when none is being asked
  void start();
  enum class Outcome { Granted, Refused, RefusedForGood, Unanswered };
  void finish(Outcome o);
  void mark(bool on, const char* suffix = "");    // writes or removes the marker (or its ".once")
  bool marked(const char* suffix) const;
  bool rationale() const;                         // Android would show the dialog again for one of them
  std::string names() const;
  const char* tag_; std::vector<std::string> names_; const char* marker_;
  HostServices* svc_ = nullptr;
  bool deniedThisRun_ = false;
  int blips_ = 0;                                 // dialogs gone at once, running (see the header); kept in ".once"
  bool deniedBefore() const;
  // final: the marker said no dialog would come. rationale0: Android's rationale flag when the request was made.
  // front0: the app was in front then (only such a request can be said to have shown no dialog).
  struct Watch { double t0 = 0, backAt = 0, grantedAt = 0, awayAt = 0; uint32_t pauses0 = 0; bool seen[3] = {false, false, false}; bool away = false, final = false, rationale0 = false, front0 = false; } watch_;
  uint32_t timer_ = 0;
  bool queued_ = false;                           // waiting in the queue or being asked
  std::vector<std::function<void(bool)>> waiters_;
};

}  // namespace host
