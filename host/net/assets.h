#pragma once
// APK asset reads (Android's AAssetManager; the staged assets/ directory on the desktop hosts) + MIME by
// extension. Thread-safe.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
struct AAssetManager;
namespace host {
class Assets {
 public:
#ifdef __ANDROID__
  void init(AAssetManager* am) { am_ = am; }
#else
  void init(std::string root) { root_ = std::move(root); }  // desktop host: the staged assets/ directory
#endif
  // path relative to assets/ (e.g. "www/assets/index.js"); false if missing.
  bool read(const std::string& path, std::string& out) const;
  bool exists(const std::string& path) const;
  static std::string mime(const std::string& path);

  // An asset of at least kMapMin bytes stored uncompressed (Android: an APK entry in build.gradle's noCompress
  // list, the ones AAsset_openFileDescriptor64 opens; desktop: any file, but not on Windows) mapped
  // MAP_PRIVATE with PROT_READ | PROT_WRITE: copy-on-write, so a page that writes into its ArrayBuffer writes
  // its own copy of the touched pages and the file is never changed. unmap(cookie) with the cookie returned.
  struct Mapping { void* data = nullptr; size_t len = 0; void* cookie = nullptr; };
  static constexpr size_t kMapMin = 64 * 1024;
  bool map(const std::string& path, Mapping& out) const;
  static void unmap(void* cookie);
  // Anything else: the size first, then the bytes read once straight into what `alloc` returns (an ArrayBuffer's
  // backing store; nullptr = give up). Compressed APK entries are inflated into it as they are read.
  using Alloc = void* (*)(size_t len, void* ctx);
  bool readInto(const std::string& path, Alloc alloc, void* ctx) const;
 private:
  AAssetManager* am_ = nullptr;
  std::string root_;
};
}
