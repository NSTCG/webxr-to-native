#pragma once
#include <functional>
#include <string>
#include <vector>
#include "core/json.h"
#include "core/loop.h"
namespace host {
class Engine;
struct Bridge {
  Engine* engine = nullptr;
  Loop* loop = nullptr;                                         // the host loop: eval's promise replies and timeouts (null: no awaiting)
  std::function<std::string()> stats;                           // JSON
  std::function<void(int eye, std::function<void(const std::string&)> reply)> shot;  // capture the next frame, reply JSON
};
// Handles one request ({"id"?, "method", "params"}); `reply` may be called later (shot, eval of a promise) or
// synchronously, with the request's id echoed. Host thread.
void bridgeHandle(Bridge& b, const std::string& requestJson, std::function<void(const std::string&)> reply);
// Encode RGBA (GL bottom-up) to the {width,height,png} reply.
std::string bridgeEncodeShot(int w, int h, const std::vector<unsigned char>& rgba);
void bridgeLog(const std::string& line);
}
