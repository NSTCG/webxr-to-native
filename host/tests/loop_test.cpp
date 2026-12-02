#undef NDEBUG  // the checks are asserts: they must run in the Release build CI makes too
#include "core/loop.h"
#include <cassert>
#include <atomic>
#include <chrono>
#include <memory>
#include <cstdio>
#include <functional>
#include <thread>
#include <vector>

static void drain(host::Loop& loop, int maxSpins = 100000) {
  int spins = 0;
  while ((loop.timerCount() > 0 || loop.hasPendingTasks()) && spins++ < maxSpins) {
    const double d = loop.runOnce();
    if (d > 0) std::this_thread::sleep_for(std::chrono::microseconds((int)(d * 1000)));
  }
}

int main() {
  {  // tasks first, posts from another thread, due order, a repeating timer cleared before it fires
    host::Loop loop; std::vector<int> order;
    loop.post([&] { order.push_back(1); });
    uint32_t rep = loop.setTimer(5, true, [&] { order.push_back(3); });
    loop.setTimer(1, false, [&] { order.push_back(2); loop.clearTimer(rep); });
    std::thread t([&] { loop.post([&] { order.push_back(10); }); }); t.join();
    drain(loop);
    assert(order.size() >= 3); assert(order[0] == 1 && order[1] == 10); assert(order[2] == 2);
    for (int v : order) assert(v != 3);
  }
  {  // equal due times run in the order they were set (FIFO), earlier deadlines first
    host::Loop loop; std::vector<int> order;
    loop.setTimer(3, false, [&] { order.push_back(9); });
    for (int i = 0; i < 50; ++i) loop.setTimer(0, false, [&order, i] { order.push_back(i); });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    loop.runOnce();
    assert(order.size() == 50); for (int i = 0; i < 50; ++i) assert(order[i] == i);
    drain(loop); assert(order.back() == 9);
  }
  {  // a 0 ms timer set from a timer callback runs in a later pass, not this one
    host::Loop loop; int a = 0, b = 0;
    loop.setTimer(0, false, [&] { a++; loop.setTimer(0, false, [&] { b++; }); });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    loop.runOnce(); assert(a == 1 && b == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    loop.runOnce(); assert(b == 1);
  }
  {  // clearing from the middle of the heap keeps the rest in order
    host::Loop loop; std::vector<int> order; std::vector<uint32_t> ids;
    for (int i = 0; i < 20; ++i) ids.push_back(loop.setTimer(20 - i, false, [&order, i] { order.push_back(i); }));
    for (int i = 0; i < 20; i += 3) loop.clearTimer(ids[i]);
    loop.clearTimer(0); loop.clearTimer(123456);  // unknown ids: nothing
    drain(loop);
    std::vector<int> want; for (int i = 19; i >= 0; --i) if (i % 3) want.push_back(i);
    assert(order == want);
  }
  {  // HTML's clamp: a chain of 0 ms timers, each set from the last, waits 4 ms once the nesting level passes 5
    // (read off the deadline the loop reports right after each setTimer, so a loaded machine cannot fail it)
    host::Loop loop; std::vector<double> wait; std::function<void()> step;
    step = [&] { if (wait.size() < 12) { loop.setTimer(0, false, step); wait.push_back(loop.nextDeadline()); } };
    loop.setTimer(0, false, step); wait.push_back(loop.nextDeadline());
    drain(loop);
    assert(wait.size() == 12);
    // set at levels 0..5: no clamp; from the 7th setTimer (set by the callback at level 6) on: 4 ms
    for (size_t i = 0; i < wait.size(); ++i) { if (i < 6) assert(wait[i] < 1); else assert(wait[i] > 3.5 && wait[i] <= 4); }
  }
  {  // an interval clamps after five repeats; outside a timer the clamp never applies
    host::Loop loop; std::vector<double> wait; uint32_t id = 0;
    id = loop.setTimer(0, true, [&] { wait.push_back(loop.nextDeadline()); if (wait.size() == 10) loop.clearTimer(id); });
    drain(loop);
    assert(wait.size() == 10);
    for (size_t i = 0; i < wait.size() - 1; ++i) { if (i < 5) assert(wait[i] <= 1); else assert(wait[i] > 3.5 && wait[i] <= 4); }
    loop.setTimer(0, false, [] {}); assert(loop.nextDeadline() < 1);
  }
  {  // many timers: the heap stays ordered
    host::Loop loop; double last = -1; int n = 0; bool ordered = true;
    for (int i = 0; i < 5000; ++i) { const double due = loop.now() + (i * 7919) % 30; loop.setTimer(due - loop.now(), false, [&, due] { if (due < last - 0.05) ordered = false; last = due; n++; }); }
    drain(loop); assert(n == 5000 && ordered);
  }
  // clear() drops every pending task and timer unrun, releasing what they hold (a shutting-down host's JS handles).
  { host::Loop l; auto held = std::make_shared<int>(7); std::weak_ptr<int> w = held; bool ran = false;
    l.post([held, &ran] { ran = true; }); l.setTimer(1000, false, [held, &ran] { ran = true; }); l.setTimer(1, true, [held, &ran] { ran = true; });
    held.reset(); assert(!w.expired());
    l.clear();
    assert(w.expired() && l.timerCount() == 0 && !l.hasPendingTasks());
    l.runOnce(); assert(!ran); }
  {  // runOnce(stop): once the flag is set, the rest of the pass is dropped unrun (a worker ending mid-turn)
    host::Loop loop; std::atomic<bool> stop{false}; int ran = 0;
    loop.post([&] { ++ran; stop = true; }); loop.post([&] { ++ran; }); loop.setTimer(0, false, [&] { ++ran; });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    loop.runOnce(&stop); assert(ran == 1);
  }
  puts("loop_test ok"); return 0;
}
