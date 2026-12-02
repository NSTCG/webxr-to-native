// WP-28g: asset reads on the desktop hosts' path (host/net/assets.cpp): a large file mapped copy-on-write (a write
// into the mapping never reaches the file), a small one read once into the caller's buffer, misses and ".." refused.
// The Android path (AAsset_openFileDescriptor64 on stored APK entries) needs a device.
#undef NDEBUG
#include "net/assets.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#include <unistd.h>

static std::vector<uint8_t> fileBytes(const std::string& p) { std::ifstream f(p, std::ios::binary); return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()); }

int main() {
  char tmpl[] = "/tmp/assets_test.XXXXXX";
  const char* dir = mkdtemp(tmpl); assert(dir);
  const std::string root = dir;
  std::vector<uint8_t> big(200 * 1024 + 123), small(1000);
  for (size_t i = 0; i < big.size(); i++) big[i] = (uint8_t)(i * 7 + 3);
  for (size_t i = 0; i < small.size(); i++) small[i] = (uint8_t)(i * 13 + 1);
  { std::ofstream f(root + "/big.glb", std::ios::binary); f.write((const char*)big.data(), (std::streamsize)big.size()); }
  { std::ofstream f(root + "/small.json", std::ios::binary); f.write((const char*)small.data(), (std::streamsize)small.size()); }
  host::Assets a; a.init(root);

  host::Assets::Mapping m;
  assert(a.map("big.glb", m) && m.len == big.size() && !memcmp(m.data, big.data(), big.size()));
  ((uint8_t*)m.data)[5] ^= 0xFF;  // copy-on-write: the page's own copy of that page
  assert(fileBytes(root + "/big.glb") == big);
  host::Assets::unmap(m.cookie);
  assert(!a.map("small.json", m));       // under kMapMin: read instead
  assert(!a.map("missing.bin", m) && !a.map("../etc/passwd", m));

  std::vector<uint8_t> got;
  auto alloc = [](size_t len, void* ctx) -> void* { auto* v = (std::vector<uint8_t>*)ctx; v->resize(len); return v->data(); };
  assert(a.readInto("small.json", alloc, &got) && got == small);
  assert(a.readInto("big.glb", alloc, &got) && got == big);
  assert(!a.readInto("missing.bin", alloc, &got));
  assert(!a.readInto("big.glb", [](size_t, void*) -> void* { return nullptr; }, nullptr));  // the allocation refused

  unlink((root + "/big.glb").c_str()); unlink((root + "/small.json").c_str()); rmdir(dir);
  puts("assets_test ok");
  return 0;
}
