#include "core/random.h"
#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__) || defined(__ANDROID__)
#include <stdlib.h>
#else
#include <cerrno>
#include <sys/random.h>
#endif

namespace host {

bool secureRandom(void* p, size_t n) {
#if defined(_WIN32)
  // The system-preferred RNG needs no algorithm handle (Windows 7+). ULONG at a time: the JS caller asks for at most 64 KiB.
  auto* b = static_cast<unsigned char*>(p);
  while (n) {
    ULONG chunk = n > 0x40000000u ? 0x40000000u : (ULONG)n;
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, b, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return false;
    b += chunk; n -= chunk;
  }
  return true;
#elif defined(__APPLE__) || defined(__ANDROID__)
  arc4random_buf(p, n);  // cannot fail; seeded from the kernel (bionic: getrandom; Apple: the kernel CSPRNG)
  return true;
#else
  // getrandom(2) without flags blocks only until the pool is initialised at boot, then never; reads above 256 bytes
  // may come back short or be interrupted by a signal, so loop.
  auto* b = static_cast<unsigned char*>(p);
  while (n) {
    ssize_t got = getrandom(b, n, 0);
    if (got < 0) { if (errno == EINTR) continue; return false; }
    b += got; n -= (size_t)got;
  }
  return true;
#endif
}

}  // namespace host
