#include "js/code_cache.h"
#include "core/fs.h"
#include "core/log.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

namespace host {
namespace {
constexpr char kMagic[8] = {'w', 'x', 'h', 'c', 'c', '0', '0', '2'};
constexpr size_t kHeader = sizeof kMagic + 3 * 8;  // magic, build, source hash, source length
}

uint64_t CodeCache::hash(const std::string& s) { uint64_t h = 1469598103934665603ull; for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; } return h; }
std::string CodeCache::sourceKey(const std::string& source) { char b[48]; snprintf(b, sizeof b, "source:%016llx:%zu", (unsigned long long)hash(source), source.size()); return b; }

CodeCache::~CodeCache() {
  { std::lock_guard<std::mutex> g(mu_); stop_ = true; }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void CodeCache::init(const std::string& dir, const std::string& build) {
  dir_ = dir; build_ = hash(build); if (dir_.empty()) return;
  std::error_code ec; std::filesystem::create_directories(fsPath(dir_), ec);
  if (ec) { HOST_LOGW("code cache: %s: %s (off)", dir_.c_str(), ec.message().c_str()); dir_.clear(); }
}

std::string CodeCache::path(const std::string& name) const { char b[32]; snprintf(b, sizeof b, "/%016llx.bin", (unsigned long long)hash(name)); return dir_ + b; }

v8::ScriptCompiler::CachedData* CodeCache::load(const std::string& name, const std::string& source) {
  if (dir_.empty()) return nullptr;
  std::ifstream f(fsPath(path(name)), std::ios::binary | std::ios::ate); if (!f) return nullptr;
  const std::streamoff size = f.tellg(); if (size <= (std::streamoff)kHeader) return nullptr;
  char head[kHeader]; f.seekg(0); if (!f.read(head, kHeader)) return nullptr;
  uint64_t build = 0, h = 0, len = 0;
  memcpy(&build, head + 8, 8); memcpy(&h, head + 16, 8); memcpy(&len, head + 24, 8);
  if (memcmp(head, kMagic, sizeof kMagic) != 0 || build != build_ || len != source.size() || h != hash(source)) return nullptr;  // another build, or the script changed
  const size_t n = (size_t)size - kHeader; auto* bytes = new uint8_t[n];
  if (!f.read((char*)bytes, (std::streamsize)n)) { delete[] bytes; return nullptr; }
  return new v8::ScriptCompiler::CachedData(bytes, (int)n, v8::ScriptCompiler::CachedData::BufferOwned);
}

void CodeCache::counted(const v8::ScriptCompiler::CachedData* had, bool rejected) {
  if (!had) misses_++; else if (rejected) rejected_++; else { hits_++; bytesIn_ += (size_t)had->length; }
}

bool CodeCache::store(const std::string& name, uint64_t sourceHash, size_t sourceLen, std::unique_ptr<v8::ScriptCompiler::CachedData> data) {
  if (dir_.empty() || !data || data->length <= 0) return false;
  std::lock_guard<std::mutex> g(mu_);
  if (!claimed_.insert(name).second) return false;
  bytesOut_ += (size_t)data->length; stored_++;
  jobs_.push_back({name, sourceHash, (uint64_t)sourceLen, std::move(data)});
  if (!thread_.joinable()) thread_ = std::thread([this] { writer(); });
  cv_.notify_one();
  return true;
}

bool CodeCache::drain(int timeoutMs) {
  std::unique_lock<std::mutex> g(mu_);
  return idle_.wait_for(g, std::chrono::milliseconds(timeoutMs), [&] { return jobs_.empty() && !writing_; });
}

bool CodeCache::has(const std::string& name) { std::lock_guard<std::mutex> g(mu_); return claimed_.count(name) != 0; }

void CodeCache::writer() {
  for (;;) {
    Job j;
    { std::unique_lock<std::mutex> g(mu_); writing_ = false; idle_.notify_all();
      cv_.wait(g, [&] { return stop_ || !jobs_.empty(); }); if (jobs_.empty()) return; j = std::move(jobs_.front()); jobs_.pop_front(); writing_ = true; }
    const std::string p = path(j.name), tmp = p + ".tmp";
    bool ok;
    { std::ofstream f(fsPath(tmp), std::ios::binary | std::ios::trunc);
      f.write(kMagic, sizeof kMagic); f.write((const char*)&build_, 8); f.write((const char*)&j.hash, 8); f.write((const char*)&j.len, 8);
      f.write((const char*)j.data->data, j.data->length); ok = (bool)f; }
    std::error_code ec;
    if (ok) std::filesystem::rename(fsPath(tmp), fsPath(p), ec); else std::filesystem::remove(fsPath(tmp), ec);
    if (!ok || ec) HOST_LOGW("code cache: %s not saved%s%s", j.name.c_str(), ec ? ": " : "", ec ? ec.message().c_str() : "");
  }
}

CodeCache::Stats CodeCache::stats() const { Stats s; s.hits = hits_; s.misses = misses_; s.rejected = rejected_; s.stored = stored_; s.bytesIn = bytesIn_; s.bytesOut = bytesOut_; return s; }
std::string CodeCache::statsJson() const {
  const Stats s = stats(); char b[160];
  snprintf(b, sizeof b, "{\"hits\":%d,\"misses\":%d,\"rejected\":%d,\"stored\":%d,\"inKB\":%zu,\"outKB\":%zu}", s.hits, s.misses, s.rejected, s.stored, s.bytesIn / 1024, s.bytesOut / 1024);
  return b;
}
std::string CodeCache::statsLine() const {
  const Stats s = stats(); char b[160];
  snprintf(b, sizeof b, "%d hit%s (%zu KB), %d miss%s, %d rejected", s.hits, s.hits == 1 ? "" : "s", s.bytesIn / 1024, s.misses, s.misses == 1 ? "" : "es", s.rejected);
  return b;
}

}  // namespace host
