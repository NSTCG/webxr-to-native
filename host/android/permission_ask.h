#pragma once
// A runtime permission asked for when the page first needs it (getUserMedia), not at launch, through
// Activity.requestPermissions. The dialog's answer never reaches a NativeActivity, so the request is watched from
// a loop timer: granted once checkSelfPermission says so; denied once the dialog has come and gone without the
// grant. The dialog is a system activity over ours, which shows as any of three things the app had: the activity
// resumed, its window focused, the XR session FOCUSED. Whichever of them the app has had since it asked is watched;
// one dropping is the dialog up, all of them back is the dialog gone. (Not only what it had when it asked: a page
// that asks as it loads does so before its window has focus and before any XR session, and the dialog pauses the
// activity all the same.)
// Android answers at once, with no dialog, for a permission the person denied for good: that is denied without
// waiting. It is told by the marker, written when a dialog was answered with no, and by Android offering no
// rationale any more (it offers one after the first no, none after the second or "don't ask again").
//
// One request at a time, for the whole app: Android cancels a requestPermissions made while another is pending, and
// a watcher started then would take the other request's dialog for its own. Every asker (the microphone, the
// camera, the scene data of an XR session) goes through one queue; the next request is made once the dialog before
// it has left the screen, and its watcher starts then. Loop thread only.
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace host {
struct HostServices;

class PermissionAsk {
 public:
  // tag: the log's prefix ("mic"). names: asked for together, all of them needed. marker: a file in the app's
  // files directory that says a dialog was answered with no before (Android keeps no such record an app can read).
  PermissionAsk(const char* tag, std::vector<std::string> names, const char* marker) : tag_(tag), names_(std::move(names)), marker_(marker) {}
  void init(HostServices* svc) { svc_ = svc; }
  bool granted() const;
  const char* state() const;                      // "granted" | "denied" | "prompt"
  // done(granted) once, from the loop (or at once). A second call while this asker waits or is being asked hears
  // the same answer.
  void request(std::function<void(bool)> done);

 private:
  static void pump(HostServices* svc);            // starts the queue's next asker when none is being asked
  void start();
  void finish(bool ok);
  bool rationale() const;                         // Android would show the dialog again for one of them
  std::string names() const;
  const char* tag_; std::vector<std::string> names_; const char* marker_;
  HostServices* svc_ = nullptr;
  bool deniedThisRun_ = false;
  bool deniedBefore() const;
  struct Watch { double t0 = 0, backAt = 0, grantedAt = 0; bool seen[3] = {false, false, false}; bool away = false; } watch_;
  uint32_t timer_ = 0;
  bool queued_ = false;                           // waiting in the queue or being asked
  std::vector<std::function<void(bool)>> waiters_;
};

}  // namespace host
