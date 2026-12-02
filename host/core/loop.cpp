#include "core/loop.h"
#include <algorithm>
#include <chrono>
#include <utility>

namespace host {

static double monoMs() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

Loop::Loop() : start_(monoMs()) {}
double Loop::now() const { return monoMs() - start_; }

void Loop::post(Task t) { std::lock_guard<std::mutex> g(mu_); posted_.push_back(std::move(t)); }

bool Loop::hasPendingTasks() { std::lock_guard<std::mutex> g(mu_); return !posted_.empty(); }

void Loop::siftUp(size_t i) {
  while (i > 0) { const size_t p = (i - 1) / 2; if (!before(heap_[i], heap_[p])) break; std::swap(heap_[i], heap_[p]); i = p; }
}
void Loop::siftDown(size_t i) {
  const size_t n = heap_.size();
  for (;;) {
    const size_t l = 2 * i + 1, r = l + 1; size_t m = i;
    if (l < n && before(heap_[l], heap_[m])) m = l;
    if (r < n && before(heap_[r], heap_[m])) m = r;
    if (m == i) return;
    std::swap(heap_[i], heap_[m]); i = m;
  }
}
void Loop::removeAt(size_t i) {
  if (i + 1 != heap_.size()) heap_[i] = std::move(heap_.back());
  heap_.pop_back();
  if (i < heap_.size()) { siftDown(i); siftUp(i); }
}

uint32_t Loop::setTimer(double delayMs, bool repeat, Task t) {
  if (!(delayMs >= 0)) delayMs = 0;  // negative and NaN
  const uint32_t level = nesting_;  // the timer task this is set from, if any (HTML: 0 outside one)
  const double d = level > 5 && delayMs < 4 ? 4 : delayMs;
  const uint32_t id = nextId_++; if (nextId_ == 0) nextId_ = 1;  // 0 is "no timer" to the page
  heap_.push_back({now() + d, seq_++, id, level + 1, delayMs, repeat, std::move(t)});
  siftUp(heap_.size() - 1);
  return id;
}

void Loop::clear() {
  std::vector<Task> posted;
  { std::lock_guard<std::mutex> lock(mu_); posted.swap(posted_); }
  std::vector<Timer> timers; timers.swap(heap_);
}  // both go here, outside the lock: a task's destructor may post

void Loop::clearTimer(uint32_t id) {
  for (size_t i = 0; i < heap_.size(); ++i) if (heap_[i].id == id) { removeAt(i); return; }
}

double Loop::nextDeadline() const { return heap_.empty() ? -1 : std::max(0.0, heap_[0].due - now()); }

double Loop::runOnce(const std::atomic<bool>* stop) {
  // Run this pass's tasks off a LOCAL vector: a task that pumps the loop again re-enters runOnce, and
  // iterating a member that the nested call swaps re-ran the same task recursively (459 workers spawned by
  // one bridge eval, then a stack overflow, when eval awaited promises that way; it waits on them from the
  // loop now, js/bridge.cpp, and nothing nests, but a nested pass stays safe).
  std::vector<Task> run; { std::lock_guard<std::mutex> g(mu_); run.swap(posted_); }
  for (auto& t : run) { if (stop && *stop) return nextDeadline(); t(); }
  // Timers due now, earliest first. Only those set before this pass: a callback that sets a 0 ms timer does not
  // run it in the same pass (seq is handed out in order, so the first newer one at the top ends the pass).
  const double n = now();
  const uint64_t limit = seq_;
  while (!heap_.empty() && heap_[0].due <= n && heap_[0].seq < limit && !(stop && *stop)) {
    Timer& t = heap_[0];
    const uint32_t level = t.nesting;
    Task fn;
    if (t.repeat) {
      // An interval is set again from inside its own task: it goes one level deeper each time (HTML).
      fn = t.fn;  // copy: the callback may clear the interval or set timers (heap_ moves)
      const double d = std::max(1.0, t.nesting > 5 && t.period < 4 ? 4.0 : t.period);
      t.due = std::max(n, t.due) + d; t.seq = seq_++; t.nesting = level + 1;
      siftDown(0);
    } else {
      fn = std::move(t.fn);
      removeAt(0);
    }
    const uint32_t outer = nesting_; nesting_ = level;
    fn();
    nesting_ = outer;
  }
  return nextDeadline();
}

}  // namespace host
