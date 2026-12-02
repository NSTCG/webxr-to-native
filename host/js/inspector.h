#pragma once
// V8 inspector over a tiny WebSocket server (no TLS) so Chrome DevTools attaches, and the /host JSON-RPC bridge
// (WP-13) on the same listener. On the headset the listener is an abstract Unix socket,
// webxr_host_<package>_devtools_remote (WP-28a): chrome://inspect finds it over USB by itself, the tools reach it
// through `adb forward tcp:9229 localabstract:<name>` (tools/inspector-socket.mjs), and only adbd (shell), root and
// the app itself may connect (SO_PEERCRED); nothing listens on the network. The desktop hosts listen on TCP
// loopback. Socket I/O runs on its own thread; every inspector message is dispatched on the host thread through
// Loop::post.
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <v8-inspector.h>
#include "core/loop.h"

namespace host {

class Engine;

class Inspector : public v8_inspector::V8InspectorClient {
 public:
  Inspector(Engine& engine, Loop& loop);
  ~Inspector() override;
  // abstractSocket non-empty (Android): listen on that abstract Unix socket, peers checked by uid; `port` then only
  // names the adb-forwarded port in the /json URLs, and `package` goes in /json/version for chrome://inspect.
  // Otherwise TCP on `port`; loopbackOnly: this machine only (the desktop hosts).
  bool start(int port, const std::string& title, bool loopbackOnly = false, const std::string& abstractSocket = "", const std::string& package = "");
  void stop();
  bool connected() const { return connected_; }
  // Host bridge handler: receives a JSON request text, returns the JSON reply text. Runs on the host thread.
  std::function<void(const std::string& request, std::function<void(const std::string&)> reply)> bridge;

  // V8InspectorClient
  void runMessageLoopOnPause(int contextGroupId) override;
  void quitMessageLoopOnPause() override;
  void runIfWaitingForDebugger(int contextGroupId) override;
  v8::Local<v8::Context> ensureDefaultContextInGroup(int contextGroupId) override;
  double currentTimeMS() override;

 private:
  struct Channel;
  struct Conn { int fd; bool websocket = false; bool isBridge = false; std::string in; };
  void serverThread();
  void handleHttp(Conn& c, const std::string& req);
  void onWsMessage(Conn& c, std::string msg);
  void sendWs(int fd, const std::string& payload);
  void pollPaused();

  Engine& engine_; Loop& loop_;
  std::unique_ptr<v8_inspector::V8Inspector> inspector_;
  std::unique_ptr<v8_inspector::V8InspectorSession> session_;
  std::unique_ptr<Channel> channel_;
  std::thread thread_;
  std::atomic<bool> running_{false}, connected_{false}, paused_{false};
  int listenFd_ = -1; int port_ = 9229; std::string title_, socketName_, package_;
  std::mutex mu_; std::vector<std::string> pausedQueue_; int devtoolsFd_ = -1;
  friend struct Channel;
};

}  // namespace host
