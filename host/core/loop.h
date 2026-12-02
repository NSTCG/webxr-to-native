#pragma once
// The host thread's run loop: cross-thread task posting, timers, a monotonic
// clock. The browser's "main thread" scheduler without the DOM. One instance,
// owned by Host; everything JS-visible runs through it.
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace host {

using Task = std::function<void()>;

class Loop {
 public:
  Loop();
  // Monotonic milliseconds since loop creation, with sub-ms fraction (performance.now source).
  double now() const;
  // Thread-safe. Runs on the loop thread during the next drain.
  void post(Task t);
  // Loop-thread only. HTML's timer clamp: a timer set from inside a timer callback nested more than 5 deep (and
  // every repeat of an interval past its 5th) waits at least 4 ms.
  uint32_t setTimer(double delayMs, bool repeat, Task t);
  void clearTimer(uint32_t id);
  // Runs every due task and timer once. Returns ms until the next timer (or -1 if none). With `stop`: once it is set,
  // the rest of this pass is dropped unrun (a worker that terminate() or close() ends finishes no more of its turn).
  double runOnce(const std::atomic<bool>* stop = nullptr);
  // ms until the nearest timer fires, -1 if none.
  double nextDeadline() const;
  bool hasPendingTasks();
  size_t timerCount() const { return heap_.size(); }
  // Loop-thread only. Drops every posted task and timer unrun. A host shutting down calls it before the JS engine
  // goes: a page's pending callbacks hold handles into the engine, and releasing them after it is gone crashes.
  void clear();

 private:
  // A binary min-heap on (due, seq): the earliest first, timers due at the same time in the order they were set.
  // nesting: the timer nesting level its callback runs at (HTML 8.6.1).
  struct Timer { double due; uint64_t seq; uint32_t id; uint32_t nesting; double period; bool repeat; Task fn; };
  static bool before(const Timer& a, const Timer& b) { return a.due < b.due || (a.due == b.due && a.seq < b.seq); }
  void siftUp(size_t i);
  void siftDown(size_t i);
  void removeAt(size_t i);
  double start_;
  std::mutex mu_;
  std::vector<Task> posted_;
  std::vector<Timer> heap_;
  uint64_t seq_ = 0;
  uint32_t nextId_ = 1;
  uint32_t nesting_ = 0;  // the running timer callback's nesting level; 0 outside one
};

}  // namespace host
