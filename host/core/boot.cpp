#include "core/boot.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#ifdef __linux__
#include <time.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace host::boot {
namespace {
const char* const kNames[kMarkCount] = {"process", "native", "v8", "prelude", "entry", "raf", "requestSession", "firstXrFrame"};
double g_at[kMarkCount] = {-1, -1, -1, -1, -1, -1, -1, -1};  // steady-clock ms; host thread only

double steadyMs() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// How long ago the OS started this process, in ms; < 0 when it cannot say. Android forks the app from the zygote at
// launch, so this is the tap on the icon (as near as the kernel's 10 ms clock ticks), before the activity's Java
// side and the library load.
double processAgeMs() {
#ifdef __linux__
  FILE* f = fopen("/proc/self/stat", "r"); if (!f) return -1;
  char b[1024]; const size_t n = fread(b, 1, sizeof b - 1, f); fclose(f); b[n] = 0;
  const char* p = strrchr(b, ')'); if (!p) return -1;  // the command name may hold spaces: fields count from its ')'
  unsigned long long start = 0; int field = 2;
  for (const char* q = p + 1; *q; ++q) if (*q == ' ' && ++field == 22) { start = strtoull(q + 1, nullptr, 10); break; }
  if (!start) return -1;
  const long hz = sysconf(_SC_CLK_TCK); if (hz <= 0) return -1;
  // starttime counts from boot on the clock that includes suspend (CLOCK_BOOTTIME) on current kernels, on the one
  // that does not on older ones: take the boottime reading unless it puts the start in the future or over an hour back.
  for (clockid_t c : {CLOCK_BOOTTIME, CLOCK_MONOTONIC}) {
    timespec ts; if (clock_gettime(c, &ts) != 0) continue;
    const double age = ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6 - start * 1000.0 / hz;
    if (age >= 0 && age < 3600e3) return age;
  }
  return -1;
#elif defined(__APPLE__)
  kinfo_proc kp; size_t len = sizeof kp; int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
  if (sysctl(mib, 4, &kp, &len, nullptr, 0) != 0) return -1;
  timeval now; gettimeofday(&now, nullptr);
  const timeval s = kp.kp_proc.p_starttime;
  const double age = (now.tv_sec - s.tv_sec) * 1000.0 + (now.tv_usec - s.tv_usec) / 1000.0;
  return age >= 0 && age < 3600e3 ? age : -1;
#elif defined(_WIN32)
  FILETIME created, exited, kernel, user, now;
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return -1;
  GetSystemTimeAsFileTime(&now);
  auto u64 = [](FILETIME t) { return ((unsigned long long)t.dwHighDateTime << 32) | t.dwLowDateTime; };
  const double age = (double)(u64(now) - u64(created)) / 1e4;  // 100 ns units
  return age >= 0 && age < 3600e3 ? age : -1;
#else
  return -1;
#endif
}

// The process start on the steady clock, taken when the library's static initialisers run (the earliest native code)
// and pushed back by what the OS says about the process's age.
struct Origin { double t; Origin() { const double now = steadyMs(), age = processAgeMs(); t = age >= 0 ? now - age : now; g_at[kProcess] = t; } };
const Origin g_origin;
}  // namespace

void mark(Mark m) { if (m > kProcess && m < kMarkCount && g_at[m] < 0) g_at[m] = steadyMs(); }
bool mark(const std::string& n) { for (int i = kNative; i < kMarkCount; ++i) if (n == kNames[i]) { mark((Mark)i); return true; } return false; }
double at(Mark m) { return m < kMarkCount && g_at[m] >= 0 ? g_at[m] - g_origin.t : -1; }
const char* name(Mark m) { return m < kMarkCount ? kNames[m] : "?"; }

std::string json() {
  std::string s = "{";
  for (int i = 0; i < kMarkCount; ++i) { char b[64]; snprintf(b, sizeof b, "%s\"%s\":%.1f", i ? "," : "", kNames[i], at((Mark)i)); s += b; }
  return s + "}";
}

std::string line() {  // in the order they were reached (the entry's top-level await may outlast requestSession)
  int order[kMarkCount]; int n = 0;
  for (int i = kNative; i < kMarkCount; ++i) if (at((Mark)i) >= 0) order[n++] = i;
  std::sort(order, order + n, [](int a, int b) { return at((Mark)a) < at((Mark)b); });
  std::string s;
  for (int k = 0; k < n; ++k) { char b[64]; snprintf(b, sizeof b, "%s%s %.0f", k ? ", " : "", kNames[order[k]], at((Mark)order[k])); s += b; }
  return s + " ms after the process start";
}

}  // namespace host::boot
