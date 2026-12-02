#include "store/local_storage.h"
#include "core/fs.h"
#include "core/json.h"
#include "core/log.h"
#include <fstream>
#include <sstream>
namespace host {
static const size_t CAP = 5 * 1024 * 1024;
LocalStorage::~LocalStorage() {
  if (!thread_.joinable()) return;
  { std::lock_guard<std::mutex> g(mu_); stop_ = true; } cv_.notify_all(); thread_.join();  // the writer finishes what it holds
}
void LocalStorage::init(const std::string& p) {
  path_ = p;
  if (!p.empty() && !thread_.joinable()) thread_ = std::thread([this] { writer(); });
  std::ifstream f(fsPath(p), std::ios::binary); if (!f) return;
  std::stringstream ss; ss << f.rdbuf(); std::string err; Json j = Json::parse(ss.str(), &err);
  if (!err.empty()) { HOST_LOGW("localStorage file unreadable: %s", err.c_str()); return; }
  for (auto& kv : j.obj) if (kv.second.type == Json::String) { map_[kv.first] = kv.second.str; bytes_ += kv.first.size() + kv.second.str.size(); }
  HOST_LOGI("localStorage: %zu keys, %zu bytes", map_.size(), bytes_);
}
bool LocalStorage::get(const std::string& k, std::string& v) const { auto it = map_.find(k); if (it == map_.end()) return false; v = it->second; return true; }
bool LocalStorage::set(const std::string& k, const std::string& v) {
  size_t old = 0; auto it = map_.find(k); if (it != map_.end()) old = k.size() + it->second.size();
  if (bytes_ - old + k.size() + v.size() > CAP) return false;
  bytes_ = bytes_ - old + k.size() + v.size(); map_[k] = v; if (!dirty_) dirtyAt_ = 0; dirty_ = true; return true;
}
void LocalStorage::remove(const std::string& k) { auto it = map_.find(k); if (it == map_.end()) return; bytes_ -= k.size() + it->second.size(); map_.erase(it); dirty_ = true; }
void LocalStorage::clear() { map_.clear(); bytes_ = 0; dirty_ = true; }
std::string LocalStorage::key(size_t i) const { size_t n = 0; for (auto& kv : map_) if (n++ == i) return kv.first; return {}; }
std::string LocalStorage::snapshot() const {
  Json j; j.type = Json::Object; for (auto& kv : map_) { Json s; s.type = Json::String; s.str = kv.second; j.obj[kv.first] = s; }
  return j.dump();
}
bool LocalStorage::write(const std::string& text, uint64_t seq) {
  std::lock_guard<std::mutex> g(writeMu_);
  if (seq <= writtenSeq_) return true;  // a newer snapshot is already on disk (flush overtook the writer)
  std::string err;
  if (!writeFileDurable(path_, text, &err)) { HOST_LOGW("localStorage: save failed: %s (kept dirty: the next tick, and the shutdown flush, try again)", err.c_str()); return false; }
  writtenSeq_ = seq; return true;
}
void LocalStorage::writer() {
  for (;;) {
    std::string text; uint64_t seq;
    { std::unique_lock<std::mutex> lk(mu_); cv_.wait(lk, [&] { return stop_ || pendingSeq_; }); if (!pendingSeq_) return; text.swap(pending_); seq = pendingSeq_; pendingSeq_ = 0; }
    if (!write(text, seq)) failed_ = true;
  }
}
void LocalStorage::flush() {
  if (failed_.exchange(false)) dirty_ = true;
  if (!dirty_ || path_.empty()) return;
  uint64_t seq = ++seq_;
  { std::lock_guard<std::mutex> g(mu_); pending_.clear(); pendingSeq_ = 0; }  // superseded by this snapshot
  if (write(snapshot(), seq)) dirty_ = false;
  else dirtyAt_ = 0;
}
void LocalStorage::tick(double now) {
  if (failed_.exchange(false)) { dirty_ = true; dirtyAt_ = 0; }
  if (!dirty_) return; if (dirtyAt_ == 0) dirtyAt_ = now; if (now - dirtyAt_ <= 200) return;
  dirtyAt_ = 0;
  if (!thread_.joinable()) { flush(); return; }
  dirty_ = false;
  std::string text = snapshot(); uint64_t seq = ++seq_;
  { std::lock_guard<std::mutex> g(mu_); pending_.swap(text); pendingSeq_ = seq; } cv_.notify_one();
}
}
