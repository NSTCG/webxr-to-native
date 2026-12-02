#pragma once
// The boot timeline: when the process started and when each step towards the first XR frame was reached, in ms after
// the process start. Marks are set once (the first call wins) from the host thread; the page's own steps come through
// __native.bootMark (js/natives.cpp). Read by the bridge stats JSON and logged as one line at the first XR frame.
#include <string>

namespace host::boot {

enum Mark { kProcess, kNative, kV8, kPrelude, kEntry, kRaf, kRequestSession, kFirstXrFrame, kMarkCount };

void mark(Mark m);
bool mark(const std::string& name);  // a mark by its JSON name ("entry", "raf", "requestSession"); false: unknown
double at(Mark m);                   // ms after the process start, -1: not reached
const char* name(Mark m);
std::string json();                  // {"process":0,"native":412.3,...}, -1 for marks not reached
std::string line();                  // "native 412 ms, v8 530 ms, ..." for the log

}  // namespace host::boot
