#include "net/assets.h"
#include <algorithm>
#include <fstream>
#ifdef __ANDROID__
#include <android/asset_manager.h>
#else
#include "core/fs.h"
#endif
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
namespace host {
#if !defined(_WIN32)
namespace {
struct MapCookie { void* base; size_t len; };
// [offset, offset + len) of fd, mapped copy-on-write; the mapping starts on the page boundary below offset.
bool mapRange(int fd, int64_t offset, size_t len, Assets::Mapping& out) {
  const int64_t page = sysconf(_SC_PAGESIZE) > 0 ? sysconf(_SC_PAGESIZE) : 4096;
  const int64_t base = offset - offset % page; const size_t lead = (size_t)(offset - base);
  void* p = mmap(nullptr, len + lead, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, (off_t)base);
  if (p == MAP_FAILED) return false;
  out.data = (uint8_t*)p + lead; out.len = len; out.cookie = new MapCookie{p, len + lead};
  return true;
}
}  // namespace
void Assets::unmap(void* cookie) { auto* c = (MapCookie*)cookie; if (!c) return; munmap(c->base, c->len); delete c; }
#else
void Assets::unmap(void*) {}
#endif
#ifdef __ANDROID__
bool Assets::read(const std::string& path, std::string& out) const {
  if (!am_) return false;
  AAsset* a = AAssetManager_open(am_, path.c_str(), AASSET_MODE_BUFFER);
  if (!a) return false;
  out.assign((const char*)AAsset_getBuffer(a), AAsset_getLength(a)); AAsset_close(a); return true;
}
bool Assets::exists(const std::string& path) const {
  if (!am_) return false; AAsset* a = AAssetManager_open(am_, path.c_str(), AASSET_MODE_UNKNOWN); if (!a) return false; AAsset_close(a); return true;
}
bool Assets::map(const std::string& path, Mapping& out) const {
  if (!am_) return false;
  AAsset* a = AAssetManager_open(am_, path.c_str(), AASSET_MODE_RANDOM);
  if (!a) return false;
  bool ok = false;
  if ((size_t)AAsset_getLength64(a) >= kMapMin) {
    off64_t start = 0, len = 0;
    const int fd = AAsset_openFileDescriptor64(a, &start, &len);  // only a stored (uncompressed) entry has one
    if (fd >= 0) { ok = len > 0 && mapRange(fd, start, (size_t)len, out); close(fd); }
  }
  AAsset_close(a);
  return ok;
}
bool Assets::readInto(const std::string& path, Alloc alloc, void* ctx) const {
  if (!am_) return false;
  AAsset* a = AAssetManager_open(am_, path.c_str(), AASSET_MODE_STREAMING);
  if (!a) return false;
  const size_t len = (size_t)AAsset_getLength64(a);
  uint8_t* dst = (uint8_t*)alloc(len, ctx);
  bool ok = dst || len == 0;
  for (size_t at = 0; ok && at < len;) { int n = AAsset_read(a, dst + at, len - at); if (n <= 0) ok = false; else at += (size_t)n; }
  AAsset_close(a);
  return ok;
}
#else
bool Assets::read(const std::string& path, std::string& out) const {
  if (root_.empty() || path.find("..") != std::string::npos) return false;
  std::ifstream f(fsPath(root_ + "/" + path), std::ios::binary); if (!f) return false;
  f.seekg(0, std::ios::end); out.resize((size_t)f.tellg()); f.seekg(0); f.read(out.data(), (std::streamsize)out.size()); return (bool)f;
}
bool Assets::exists(const std::string& path) const {
  std::error_code ec; return !root_.empty() && path.find("..") == std::string::npos && std::filesystem::is_regular_file(fsPath(root_ + "/" + path), ec);
}
bool Assets::map(const std::string& path, Mapping& out) const {
#if defined(_WIN32)
  (void)path; (void)out; return false;
#else
  if (root_.empty() || path.find("..") != std::string::npos) return false;
  const int fd = open((root_ + "/" + path).c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st; bool ok = false;
  if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size >= kMapMin) ok = mapRange(fd, 0, (size_t)st.st_size, out);
  close(fd);
  return ok;
#endif
}
bool Assets::readInto(const std::string& path, Alloc alloc, void* ctx) const {
  if (root_.empty() || path.find("..") != std::string::npos) return false;
  std::ifstream f(fsPath(root_ + "/" + path), std::ios::binary); if (!f) return false;
  f.seekg(0, std::ios::end); const std::streamoff end = f.tellg(); if (end < 0) return false; f.seekg(0);
  const size_t len = (size_t)end;
  char* dst = (char*)alloc(len, ctx);
  if (!dst && len) return false;
  f.read(dst, (std::streamsize)len); return (bool)f || len == 0;
}
#endif
std::string Assets::mime(const std::string& p) {
  size_t d = p.rfind('.'); std::string e = d == std::string::npos ? "" : p.substr(d + 1); std::transform(e.begin(), e.end(), e.begin(), ::tolower);
  if (e == "js" || e == "mjs") return "text/javascript"; if (e == "wasm") return "application/wasm"; if (e == "json") return "application/json";
  if (e == "html") return "text/html"; if (e == "css") return "text/css"; if (e == "txt") return "text/plain"; if (e == "glb") return "model/gltf-binary";
  if (e == "gltf") return "model/gltf+json"; if (e == "ktx2") return "image/ktx2"; if (e == "png") return "image/png"; if (e == "jpg" || e == "jpeg") return "image/jpeg";
  if (e == "webp") return "image/webp"; if (e == "gif") return "image/gif"; if (e == "bmp") return "image/bmp"; if (e == "svg") return "image/svg+xml"; if (e == "ogg") return "audio/ogg"; if (e == "mp3") return "audio/mpeg"; if (e == "wav") return "audio/wav";
  if (e == "webm") return "video/webm"; if (e == "weba") return "audio/webm"; if (e == "opus") return "audio/ogg";
  if (e == "ttf") return "font/ttf"; if (e == "woff2") return "font/woff2"; if (e == "bin") return "application/octet-stream";
  return "application/octet-stream";
}
}
