#pragma once
#include <functional>
#include <string>
#include <v8.h>
namespace host {
// console.* on the global, to logcat (tag js) and, with a sink, to it too (the bridge's tail). A console with a sink
// is the page's: while DevTools is attached (consoleInspectorAttached) each call also goes to V8's own console,
// which reports Runtime.consoleAPICalled to the session. One console per thread (the page's, each worker's).
void installConsole(v8::Local<v8::Context> ctx, std::function<void(int level, const std::string&)> sink);
// js/inspector.cpp, when a DevTools session connects (true) or goes (false). Any thread.
void consoleInspectorAttached(bool on);
}
