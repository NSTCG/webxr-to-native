#pragma once
// Retry delays for reopening an audio device (WP-28g): 50 ms, doubling, at most 2 s, until reset() after a success.
#include <algorithm>
#include <cstdint>

namespace host {
namespace audio {

struct Backoff {
  static constexpr uint32_t kFirstMs = 50, kMaxMs = 2000;
  uint32_t attempts = 0;
  uint32_t nextMs() { uint32_t ms = std::min<uint32_t>(kMaxMs, kFirstMs << std::min<uint32_t>(attempts, 6)); attempts++; return ms; }
  void reset() { attempts = 0; }
};

}  // namespace audio
}  // namespace host
