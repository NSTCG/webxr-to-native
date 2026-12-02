#pragma once
// The OS's cryptographically secure random source (crypto.getRandomValues / randomUUID, WP-28a):
// arc4random_buf on Android and Apple, getrandom on Linux, BCryptGenRandom on Windows. Never Math.random.
#include <cstddef>
namespace host {
// Fills p[0..n) with random bytes; false only if the OS source failed (then p's contents are unspecified).
bool secureRandom(void* p, size_t n);
}
