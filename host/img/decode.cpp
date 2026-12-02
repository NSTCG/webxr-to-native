// The ONE translation unit that compiles stb_image, stb_image_write and (HOST_HAS_SVG, host.json web.svg) nanosvg.
#include "img/decode.h"
#ifdef HOST_HAS_WEBP
#include <webp/decode.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF  // its first frame, as an <img> of an animated GIF shows before it plays (no animation here)
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include <stb_image.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include <stb_image_write.h>

#ifdef HOST_HAS_SVG
#include <cstdio>
#include <cstring>
#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION
#include <nanosvg.h>
#include <nanosvgrast.h>
#endif

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace host {
namespace img {

namespace {

bool isPng(const uint8_t* b, size_t n) { return n >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G' && b[4] == 0x0D && b[5] == 0x0A && b[6] == 0x1A && b[7] == 0x0A; }
bool isJpeg(const uint8_t* b, size_t n) { return n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF; }
bool isWebp(const uint8_t* b, size_t n) { return n >= 12 && b[0] == 'R' && b[1] == 'I' && b[2] == 'F' && b[3] == 'F' && b[8] == 'W' && b[9] == 'E' && b[10] == 'B' && b[11] == 'P'; }
bool isGif(const uint8_t* b, size_t n) { return n >= 6 && b[0] == 'G' && b[1] == 'I' && b[2] == 'F' && b[3] == '8' && (b[4] == '7' || b[4] == '9') && b[5] == 'a'; }
bool isBmp(const uint8_t* b, size_t n) { return n >= 26 && b[0] == 'B' && b[1] == 'M'; }

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint32_t le32(const uint8_t* p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }

// The Orientation tag (0x0112) of IFD0 in a TIFF structure (EXIF's), 1 when absent or unreadable.
int tiffOrientation(const uint8_t* t, size_t n) {
  if (n >= 6 && !memcmp(t, "Exif\0\0", 6)) { t += 6; n -= 6; }  // WebP writers sometimes keep the JPEG prefix
  if (n < 8) return 1;
  const bool le = t[0] == 'I' && t[1] == 'I';
  if (!le && !(t[0] == 'M' && t[1] == 'M')) return 1;
  auto u16 = [&](size_t o) { return le ? (uint32_t)(t[o] | t[o + 1] << 8) : (uint32_t)(t[o] << 8 | t[o + 1]); };
  auto u32 = [&](size_t o) { return le ? le32(t + o) : be32(t + o); };
  if (u16(2) != 42) return 1;
  const size_t ifd = u32(4);
  if (ifd > n - 2 || ifd < 8) return 1;
  const uint32_t count = u16(ifd);
  for (uint32_t i = 0; i < count; i++) {
    const size_t e = ifd + 2 + (size_t)i * 12;
    if (e + 12 > n) break;
    if (u16(e) == 0x0112 && u16(e + 2) == 3) { const uint32_t v = u16(e + 8); return v >= 1 && v <= 8 ? (int)v : 1; }
  }
  return 1;
}

}  // namespace

int exifOrientation(const uint8_t* b, size_t n) {
  if (!b) return 1;
  if (isJpeg(b, n)) {  // markers up to the first scan: APP1 "Exif\0\0" + TIFF
    for (size_t p = 2; p + 4 <= n;) {
      if (b[p] != 0xFF) return 1;
      const uint8_t m = b[p + 1];
      if (m == 0xFF) { p++; continue; }  // fill byte
      if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) { p += 2; continue; }
      if (m == 0xDA || m == 0xD9) return 1;
      const size_t len = (size_t)b[p + 2] << 8 | b[p + 3];
      if (len < 2 || p + 2 + len > n) return 1;
      if (m == 0xE1 && len >= 8 && !memcmp(b + p + 4, "Exif\0\0", 6)) return tiffOrientation(b + p + 10, len - 8);
      p += 2 + len;
    }
    return 1;
  }
  if (isPng(b, n)) {  // an eXIf chunk before the image data
    for (size_t p = 8; p + 12 <= n;) {
      const uint32_t len = be32(b + p);
      if (len > n - p - 12) return 1;
      if (!memcmp(b + p + 4, "eXIf", 4)) return tiffOrientation(b + p + 8, len);
      if (!memcmp(b + p + 4, "IDAT", 4) || !memcmp(b + p + 4, "IEND", 4)) return 1;
      p += 12 + len;
    }
    return 1;
  }
  if (isWebp(b, n)) {  // an EXIF chunk of the extended format
    for (size_t p = 12; p + 8 <= n;) {
      const uint32_t len = le32(b + p + 4);
      if (len > n - p - 8) return 1;
      if (!memcmp(b + p, "EXIF", 4)) return tiffOrientation(b + p + 8, len);
      p += 8 + len + (len & 1);
    }
  }
  return 1;
}

bool probe(const uint8_t* b, size_t n, int* w, int* h) {
  *w = *h = 0;
  if (!b || n == 0 || n > (size_t)INT32_MAX) return false;
  if (isWebp(b, n)) {
#ifdef HOST_HAS_WEBP
    return WebPGetInfo(b, n, w, h) && *w > 0 && *h > 0;
#else
    return false;
#endif
  }
  if (!isPng(b, n) && !isJpeg(b, n) && !isGif(b, n) && !isBmp(b, n)) return false;
  int c = 0;
  return stbi_info_from_memory(b, (int)n, w, h, &c) && *w > 0 && *h > 0;
}

void orient(Image& im, int o) {
  if (o < 2 || o > 8 || !im.ok()) return;
  const int W = im.width, H = im.height;
  const bool swap = o >= 5;
  const int ow = swap ? H : W, oh = swap ? W : H;
  std::vector<uint8_t> out((size_t)ow * oh * 4);
  const uint32_t* src = reinterpret_cast<const uint32_t*>(im.rgba.data());
  uint32_t* dst = reinterpret_cast<uint32_t*>(out.data());
  for (int y = 0; y < oh; y++) for (int x = 0; x < ow; x++) {
    int sx, sy;  // the stored pixel shown at (x, y) (EXIF 2.32, the Orientation tag)
    switch (o) {
      case 2: sx = W - 1 - x; sy = y; break;          // mirrored horizontally
      case 3: sx = W - 1 - x; sy = H - 1 - y; break;  // rotated 180°
      case 4: sx = x; sy = H - 1 - y; break;          // mirrored vertically
      case 5: sx = y; sy = x; break;                  // transposed
      case 6: sx = y; sy = H - 1 - x; break;          // shown rotated 90° clockwise
      case 7: sx = W - 1 - y; sy = H - 1 - x; break;  // transversed
      default: sx = W - 1 - y; sy = x; break;         // 8: shown rotated 90° counter-clockwise
    }
    dst[(size_t)y * ow + x] = src[(size_t)sy * W + sx];
  }
  im.rgba.swap(out); im.width = ow; im.height = oh;
}

namespace {

}  // namespace

// An SVG document: optional BOM and whitespace, then markup with an <svg element near the start.
// runtime/src/images/svg.js has the same test in JS: the two must agree on what is an SVG.
bool isSvg(const uint8_t* b, size_t n) {
  size_t i = 0;
  if (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) i = 3;
  while (i < n && (b[i] == ' ' || b[i] == '\t' || b[i] == '\r' || b[i] == '\n')) i++;
  if (i >= n || b[i] != '<') return false;
  const size_t end = std::min(n, i + 4096);
  for (size_t k = i; k + 4 <= end; k++) if (b[k] == '<' && b[k + 1] == 's' && b[k + 2] == 'v' && b[k + 3] == 'g') return true;
  return false;
}

#ifdef HOST_HAS_SVG
// Rasterised at its intrinsic size (width/height in CSS px, 96 dpi; the viewBox when they are absent) times `scale`,
// as a browser sizes an <img> of it. Paths, fills, strokes, gradients, transforms and opacity are drawn; clip
// paths, masks, filters, text and embedded images are not. The runtime hands in a document it rewrote into what
// nanosvg reads (runtime/src/images/svg.js: CSS rules, <use>, CSS colours).
Image rasterSvg(const uint8_t* bytes, size_t len, float scale) {
  Image out;
  if (!bytes || len == 0 || !(scale > 0.0f)) { out.error = "decode failed: bad SVG"; return out; }
  std::vector<char> text(bytes, bytes + len); text.push_back('\0');  // nsvgParse edits its input in place
  NSVGimage* svg = nsvgParse(text.data(), "px", 96.0f);
  if (!svg) { out.error = "decode failed: bad SVG"; return out; }
  const int w = (int)std::ceil(svg->width * scale - 1e-3f), h = (int)std::ceil(svg->height * scale - 1e-3f);
  if (w <= 0 || h <= 0 || w > 8192 || h > 8192) { nsvgDelete(svg); out.error = "decode failed: SVG has no usable size"; return out; }
  NSVGrasterizer* rast = nsvgCreateRasterizer();
  if (!rast) { nsvgDelete(svg); out.error = "decode failed: out of memory"; return out; }
  out.rgba.assign((size_t)w * h * 4, 0);
  nsvgRasterize(rast, svg, 0, 0, scale, out.rgba.data(), w, h, w * 4);
  nsvgDeleteRasterizer(rast); nsvgDelete(svg);
  out.width = w; out.height = h;
  return out;
}
#else
Image rasterSvg(const uint8_t*, size_t, float) { Image out; out.error = "unsupported image format (SVG: build without nanosvg, host.json web.svg)"; return out; }
#endif

namespace {

void appendBytes(void* ctx, void* data, int size) {
  auto* out = static_cast<std::vector<uint8_t>*>(ctx);
  const uint8_t* p = static_cast<const uint8_t*>(data);
  out->insert(out->end(), p, p + size);
}

}  // namespace

namespace {
bool tooLarge(int64_t w, int64_t h) { return w > kMaxSide || h > kMaxSide || w * h > kMaxPixels; }
}  // namespace

Image decode(const uint8_t* bytes, size_t len) {
  Image out = decodeRaw(bytes, len);
  if (out.ok()) orient(out, exifOrientation(bytes, len));
  return out;
}

Image decodeRaw(const uint8_t* bytes, size_t len) {
  Image out;
  if (!bytes || len == 0) { out.error = "empty image data"; return out; }
  if (len > static_cast<size_t>(INT32_MAX)) { out.error = "image data too large"; return out; }
  // The size from the header first: nothing is allocated for a picture past the limits.
  if (int pw, ph; probe(bytes, len, &pw, &ph) && tooLarge(pw, ph)) {
    out.error = "decode failed: " + std::to_string(pw) + "x" + std::to_string(ph) + " is larger than the host decodes (" + std::to_string(kMaxSide) + " a side, " + std::to_string(kMaxPixels >> 20) + " Mpx)";
    return out;
  }
  if (isWebp(bytes, len)) {
#ifdef HOST_HAS_WEBP
    int w = 0, h = 0;
    uint8_t* px = WebPDecodeRGBA(bytes, len, &w, &h);
    if (!px || w <= 0 || h <= 0) { if (px) WebPFree(px); out.error = "decode failed: bad WebP"; return out; }
    out.width = w; out.height = h; out.rgba.assign(px, px + static_cast<size_t>(w) * static_cast<size_t>(h) * 4); WebPFree(px);
    return out;
#else
    out.error = "unsupported image format (WebP: build without libwebp)"; return out;
#endif
  }
  if (isSvg(bytes, len)) return rasterSvg(bytes, len, 1.0f);  // an error in a build without nanosvg

  if (!isPng(bytes, len) && !isJpeg(bytes, len) && !isGif(bytes, len) && !isBmp(bytes, len)) { out.error = "unsupported image format (PNG, JPEG, WebP, GIF, BMP and SVG only)"; return out; }
  int w = 0, h = 0, channels = 0;
  // Always ask for 4 channels: palette, grey and RGB PNGs all come out RGBA8, top-down.
  stbi_uc* px = stbi_load_from_memory(bytes, static_cast<int>(len), &w, &h, &channels, 4);
  if (!px) {
    // stbi_failure_reason reads a process-wide static; good enough for a message.
    const char* why = stbi_failure_reason();
    out.error = std::string("decode failed: ") + (why ? why : "unknown error");
    return out;
  }
  if (w <= 0 || h <= 0) { stbi_image_free(px); out.error = "decode failed: empty image"; return out; }
  out.width = w; out.height = h;
  out.rgba.assign(px, px + static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
  stbi_image_free(px);
  return out;
}

std::vector<uint8_t> encodePng(int width, int height, const uint8_t* rgba) {
  std::vector<uint8_t> out;
  if (width <= 0 || height <= 0 || !rgba) return out;
  out.reserve(static_cast<size_t>(width) * static_cast<size_t>(height) + 64);
  if (!stbi_write_png_to_func(appendBytes, &out, width, height, 4, rgba, width * 4)) out.clear();
  return out;
}

std::vector<uint8_t> resize(const uint8_t* src, int w, int h, int nw, int nh) {
  std::vector<uint8_t> out;
  if (!src || w <= 0 || h <= 0 || nw <= 0 || nh <= 0) return out;
  out.resize(static_cast<size_t>(nw) * static_cast<size_t>(nh) * 4);
  if (nw == w && nh == h) { std::copy(src, src + out.size(), out.begin()); return out; }
  const float sx = static_cast<float>(w) / static_cast<float>(nw);
  const float sy = static_cast<float>(h) / static_cast<float>(nh);
  const size_t srcRow = static_cast<size_t>(w) * 4;
  uint8_t* dst = out.data();
  for (int y = 0; y < nh; y++) {
    // Pixel-centre mapping, clamped at the edges (no wrap, no out-of-range taps).
    float fy = (static_cast<float>(y) + 0.5f) * sy - 0.5f;
    if (fy < 0) fy = 0;
    int y0 = static_cast<int>(fy); if (y0 > h - 1) y0 = h - 1;
    int y1 = std::min(y0 + 1, h - 1);
    const float ty = fy - static_cast<float>(y0);
    const uint8_t* row0 = src + static_cast<size_t>(y0) * srcRow;
    const uint8_t* row1 = src + static_cast<size_t>(y1) * srcRow;
    for (int x = 0; x < nw; x++) {
      float fx = (static_cast<float>(x) + 0.5f) * sx - 0.5f;
      if (fx < 0) fx = 0;
      int x0 = static_cast<int>(fx); if (x0 > w - 1) x0 = w - 1;
      int x1 = std::min(x0 + 1, w - 1);
      const float tx = fx - static_cast<float>(x0);
      const uint8_t* p00 = row0 + static_cast<size_t>(x0) * 4;
      const uint8_t* p10 = row0 + static_cast<size_t>(x1) * 4;
      const uint8_t* p01 = row1 + static_cast<size_t>(x0) * 4;
      const uint8_t* p11 = row1 + static_cast<size_t>(x1) * 4;
      for (int c = 0; c < 4; c++) {
        const float top = p00[c] + (p10[c] - p00[c]) * tx;
        const float bottom = p01[c] + (p11[c] - p01[c]) * tx;
        const float v = top + (bottom - top) * ty;
        *dst++ = static_cast<uint8_t>(std::min(255.0f, std::max(0.0f, v + 0.5f)));
      }
    }
  }
  return out;
}

namespace {

// Nearest neighbour ('pixelated').
std::vector<uint8_t> resizeNearest(const uint8_t* src, int w, int h, int nw, int nh) {
  std::vector<uint8_t> out((size_t)nw * nh * 4);
  const uint32_t* s = reinterpret_cast<const uint32_t*>(src); uint32_t* d = reinterpret_cast<uint32_t*>(out.data());
  for (int y = 0; y < nh; y++) {
    const int sy = std::min(h - 1, (int)(((int64_t)y * h + h / 2 / std::max(1, nh)) / nh));
    for (int x = 0; x < nw; x++) d[(size_t)y * nw + x] = s[(size_t)sy * w + std::min(w - 1, (int)((int64_t)x * w / nw))];
  }
  return out;
}

// An area average for a downscale ('medium' / 'high'): each output pixel the mean of the source area it covers,
// weighted by alpha so transparent pixels lend no colour, every axis independently.
std::vector<uint8_t> resizeArea(const uint8_t* src, int w, int h, int nw, int nh) {
  std::vector<float> acc((size_t)nw * 4), row((size_t)w * 4);
  std::vector<uint8_t> out((size_t)nw * nh * 4);
  const double fy = (double)h / nh, fx = (double)w / nw;
  for (int y = 0; y < nh; y++) {
    std::fill(acc.begin(), acc.end(), 0.0f);
    const double y0 = y * fy, y1 = y0 + fy;
    for (int sy = (int)y0; sy < h && sy < y1; sy++) {
      const float wy = (float)(std::min<double>(sy + 1, y1) - std::max<double>(sy, y0));
      const uint8_t* r = src + (size_t)sy * w * 4;
      for (int x = 0; x < nw; x++) {
        const double x0 = x * fx, x1 = x0 + fx;
        float* a = &acc[(size_t)x * 4];
        for (int sx = (int)x0; sx < w && sx < x1; sx++) {
          const float wt = wy * (float)(std::min<double>(sx + 1, x1) - std::max<double>(sx, x0));
          const uint8_t* p = r + (size_t)sx * 4; const float al = p[3] * wt;
          a[0] += p[0] * al; a[1] += p[1] * al; a[2] += p[2] * al; a[3] += al;
        }
      }
    }
    const float area = (float)(fx * fy);
    for (int x = 0; x < nw; x++) {
      const float* a = &acc[(size_t)x * 4]; uint8_t* o = &out[((size_t)y * nw + x) * 4];
      if (a[3] <= 0) { o[0] = o[1] = o[2] = o[3] = 0; continue; }
      for (int c = 0; c < 3; c++) o[c] = (uint8_t)std::min(255.0f, a[c] / a[3] + 0.5f);
      o[3] = (uint8_t)std::min(255.0f, a[3] / area + 0.5f);
    }
  }
  return out;
}

}  // namespace

Image decodeWith(const uint8_t* bytes, size_t len, const DecodeOptions& opt) {
  Image im = opt.orientation == DecodeOptions::None ? decodeRaw(bytes, len) : decode(bytes, len);
  if (!im.ok()) return im;
  auto fail = [&](const std::string& why) { Image e; e.error = why; return e; };
  // The source rectangle, transparent black where it leaves the picture.
  if (opt.crop) {
    int sx = opt.sx, sy = opt.sy, sw = opt.sw, sh = opt.sh;
    if (sw < 0) { sx += sw; sw = -sw; }
    if (sh < 0) { sy += sh; sh = -sh; }
    if (sw == 0 || sh == 0) return fail("decode failed: empty source rectangle");
    if (tooLarge(sw, sh)) return fail("decode failed: the source rectangle is larger than the host makes");
    if (sx != 0 || sy != 0 || sw != im.width || sh != im.height) {
      std::vector<uint8_t> out((size_t)sw * sh * 4, 0);
      const int x0 = std::max(0, sx), x1 = std::min(im.width, sx + sw);
      for (int y = std::max(0, sy); y < std::min(im.height, sy + sh) && x1 > x0; y++)
        memcpy(&out[((size_t)(y - sy) * sw + (x0 - sx)) * 4], &im.rgba[((size_t)y * im.width + x0) * 4], (size_t)(x1 - x0) * 4);
      im.rgba.swap(out); im.width = sw; im.height = sh;
    }
  }
  // The output size: both given, or one with the aspect ratio kept (rounded up, as the spec computes it).
  int nw = opt.resizeWidth, nh = opt.resizeHeight;
  if (nw > 0 && nh <= 0) nh = (int)std::max<int64_t>(1, ((int64_t)im.height * nw + im.width - 1) / im.width);
  if (nh > 0 && nw <= 0) nw = (int)std::max<int64_t>(1, ((int64_t)im.width * nh + im.height - 1) / im.height);
  if (nw > 0 && nh > 0 && (nw != im.width || nh != im.height)) {
    if (tooLarge(nw, nh)) return fail("decode failed: the resize is larger than the host makes");
    std::vector<uint8_t> out;
    if (opt.quality == DecodeOptions::Pixelated) out = resizeNearest(im.rgba.data(), im.width, im.height, nw, nh);
    else if (opt.quality != DecodeOptions::Low && nw <= im.width && nh <= im.height) out = resizeArea(im.rgba.data(), im.width, im.height, nw, nh);
    else out = resize(im.rgba.data(), im.width, im.height, nw, nh);
    im.rgba.swap(out); im.width = nw; im.height = nh;
  }
  if (opt.orientation == DecodeOptions::FlipY) {
    const size_t stride = (size_t)im.width * 4; std::vector<uint8_t> tmp(stride);
    for (int y = 0; y < im.height / 2; y++) {
      uint8_t* a = &im.rgba[(size_t)y * stride]; uint8_t* b = &im.rgba[(size_t)(im.height - 1 - y) * stride];
      memcpy(tmp.data(), a, stride); memcpy(a, b, stride); memcpy(b, tmp.data(), stride);
    }
  }
  if (opt.premultiply) {
    for (size_t i = 0; i < im.rgba.size(); i += 4) {
      const unsigned a = im.rgba[i + 3];
      if (a == 255) continue;
      for (int c = 0; c < 3; c++) im.rgba[i + c] = (uint8_t)((im.rgba[i + c] * a + 127) / 255);
    }
    im.premultiplied = true;
  }
  return im;
}

}  // namespace img
}  // namespace host
