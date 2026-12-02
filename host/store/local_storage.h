#pragma once
// localStorage: a JSON file in the app's files dir, debounced writes, 5 MB cap. Each save replaces the file durably
// (core/fs.h writeFileDurable: temp file synced, renamed, directory synced); the debounced saves do that disk work
// on a writer thread so a sync never stalls a frame, flush() does it on the caller's (pause, shutdown).
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <thread>
namespace host {
class LocalStorage {
 public:
  ~LocalStorage();
  void init(const std::string& filePath);
  bool get(const std::string& k, std::string& v) const;
  bool set(const std::string& k, const std::string& v);  // false when over the cap
  void remove(const std::string& k);
  void clear();
  size_t size() const { return map_.size(); }
  std::string key(size_t i) const;
  void flush();            // write now if dirty, on this thread, durably; returns once it is on disk
  void tick(double nowMs); // debounce: a change 200 ms old goes to the writer thread
 private:
  std::string snapshot() const;
  bool write(const std::string& text, uint64_t seq);  // under writeMu_; skips a snapshot older than the last written
  void writer();
  std::string path_; std::map<std::string, std::string> map_; bool dirty_ = false; double dirtyAt_ = 0; size_t bytes_ = 0;
  // The writer thread's hand-off: the newest snapshot not yet written (mu_), and the disk itself (writeMu_).
  std::thread thread_; std::mutex mu_, writeMu_; std::condition_variable cv_; bool stop_ = false;
  std::string pending_; uint64_t pendingSeq_ = 0, seq_ = 0, writtenSeq_ = 0; std::atomic<bool> failed_{false};
};
}
