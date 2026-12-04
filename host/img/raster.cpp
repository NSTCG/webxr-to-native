#include "img/raster.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <vector>

// The blends are the JavaScript's a * b + c * d, rounded: fused into one multiply-add (clang's default on arm64) the
// last bit differs, and with it a rounded channel here and there. Each product is rounded on its own, as V8 does.
// GCC has no pragma for it: host/CMakeLists.txt compiles this file with -ffp-contract=off there.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif

namespace host::img {
namespace {

// A double as an int, clamped: a coordinate far outside the canvas must not be an undefined cast (which answers
// INT_MIN on x86 and loses a shape that covers the canvas). NaN is 0.
int toInt(double v) { return v >= 2147483647.0 ? INT_MAX : v <= -2147483648.0 ? INT_MIN : v == v ? (int)v : 0; }
int floorInt(double v) { return toInt(std::floor(v)); }
int ceilInt(double v) { return toInt(std::ceil(v)); }
// Math.round: half goes toward +infinity.
int jsRound(double x) { return floorInt(x + 0.5); }
// A whole number small enough to index with.
bool whole(double v) { return v == std::floor(v) && v > -1e9 && v < 1e9; }

// A Uint8Array store truncates toward zero.
uint8_t u8(double v) { return (uint8_t)v; }
// Math.round of a blended channel or alpha, which lies in 0..255 when the colour does (colourOk): no floor and no
// clamp, which cost the blend loops more than half their speed on the Quest.
inline uint8_t round8(double x) { return (uint8_t)(int)(x + 0.5); }
// A colour the loops may blend and round unclamped. Any other (a NaN, a channel outside 0..255) is the JavaScript's.
bool colourOk(double r, double g, double b, double a) { return r >= 0 && r <= 255 && g >= 0 && g <= 255 && b >= 0 && b <= 255 && a == a; }
// One pixel value over a span. Four byte stores a pixel: clang makes vector stores of these, and not of a 4-byte memcpy.
inline void fillPixels(uint8_t* buf, int i, int end, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  for (; i < end; i += 4) { buf[i] = r; buf[i + 1] = g; buf[i + 2] = b; buf[i + 3] = a; }
}
// Whether cov and dif are both all zero bits over the four columns from x (fillSolid's rows are mostly that).
inline bool fourClear(const float* cov, const float* dif, int x) {
  uint64_t a, b, c, d;
  memcpy(&a, cov + x, 8); memcpy(&b, cov + x + 2, 8); memcpy(&c, dif + x, 8); memcpy(&d, dif + x + 2, 8);
  return (a | b | c | d) == 0;
}

// blendPixel in canvas2d.js, inlined the same way blendSpan does.
void blendPixel(uint8_t* dst, int di, double r, double g, double b, double a) {
  if (a <= 0) return;
  if (a >= 255) { dst[di] = u8(r); dst[di + 1] = u8(g); dst[di + 2] = u8(b); dst[di + 3] = 255; return; }
  const int da = dst[di + 3];
  if (da == 0) { dst[di] = u8(r); dst[di + 1] = u8(g); dst[di + 2] = u8(b); dst[di + 3] = u8(a); return; }
  const double sa = a / 255.0, ia = 1.0 - sa, k = (da / 255.0) * ia, oa = sa + k;
  dst[di] = round8((r * sa + dst[di] * k) / oa);
  dst[di + 1] = round8((g * sa + dst[di + 1] * k) / oa);
  dst[di + 2] = round8((b * sa + dst[di + 2] * k) / oa);
  dst[di + 3] = round8(oa * 255.0);
}

void paintSpan(uint8_t* buf, int i, int end, double r, double g, double b, double a, int mode) {
  if (mode == 0) {
    if (a <= 0) return;
    if (a >= 255) { fillPixels(buf, i, end, u8(r), u8(g), u8(b), 255); return; }
    const double sa = a / 255.0, ia = 1.0 - sa, rs = r * sa, gs = g * sa, bs = b * sa;
    for (; i < end; i += 4) {
      const int da = buf[i + 3];
      if (da == 0) { buf[i] = u8(r); buf[i + 1] = u8(g); buf[i + 2] = u8(b); buf[i + 3] = u8(a); continue; }
      const double k = (da / 255.0) * ia, oa = sa + k;
      buf[i] = round8((rs + buf[i] * k) / oa);
      buf[i + 1] = round8((gs + buf[i + 1] * k) / oa);
      buf[i + 2] = round8((bs + buf[i + 2] * k) / oa);
      buf[i + 3] = round8(oa * 255.0);
    }
    return;
  }
  if (mode == 1) {
    fillPixels(buf, i, end, u8(r), u8(g), u8(b), a >= 255 ? 255 : a <= 0 ? 0 : round8(a));
    return;
  }
  if (a <= 0) return;
  if (a >= 255) { for (; i < end; i += 4) buf[i + 3] = 0; return; }
  const double k = 1.0 - a / 255.0;
  for (; i < end; i += 4) buf[i + 3] = round8(buf[i + 3] * k);
}

// The loops index bytes with an int, so a buffer they may touch ends below 2 GiB (the JavaScript paints a larger one).
bool rectFits(size_t dstBytes, int dstW, int x0, int y0, int x1, int y1) {
  if (dstW <= 0 || x0 < 0 || y0 < 0 || x1 <= x0 || y1 <= y0 || x1 > dstW) return false;
  const size_t end = ((size_t)(y1 - 1) * (size_t)dstW + (size_t)x1) * 4;
  return end <= dstBytes && end <= (size_t)INT_MAX;
}
// A whole w x h RGBA8 picture inside `bytes`.
bool pictureFits(size_t bytes, int w, int h) {
  if (w <= 0 || h < 0) return false;
  const size_t need = (size_t)w * (size_t)h * 4;
  return need <= bytes && need <= (size_t)INT_MAX;
}

void clipSpan(int y, int x0, int x1, const int* clips, int nClips, double r, double g, double b, double a, int mode, uint8_t* dst, int dstW) {
  if (nClips <= 0) { paintSpan(dst, (y * dstW + x0) * 4, (y * dstW + x1) * 4, r, g, b, a, mode); return; }
  for (int i = 0; i < nClips; i++) {
    const int* c = clips + i * 4;
    if (y < c[1] || y >= c[3]) continue;
    const int a0 = std::max(x0, c[0]), b0 = std::min(x1, c[2]);
    if (b0 > a0) paintSpan(dst, (y * dstW + a0) * 4, (y * dstW + b0) * 4, r, g, b, a, mode);
  }
}

// Scratch for fillSolid, grown to the largest path seen on this thread. A worker isolate paints on its own thread.
struct FillScratch {
  std::vector<double> edges, xs, ws;
  std::vector<int> order, active;
  std::vector<float> cov, dif;
};
FillScratch& scratch() { thread_local FillScratch s; return s; }

void sift(int* order, const double* edges, int i, int end) {
  for (;;) {
    int c = 2 * i + 1;
    if (c >= end) return;
    if (c + 1 < end && edges[order[c + 1] + 1] > edges[order[c] + 1]) c++;
    if (edges[order[c] + 1] <= edges[order[i] + 1]) return;
    std::swap(order[i], order[c]);
    i = c;
  }
}

int fadeKeepAt(const uint8_t* fade, size_t n, int alongX, int origin, int px, int py) {
  if (!fade || n == 0) return 255;
  const int i = alongX ? px - origin : py - origin;
  if (i < 0 || (size_t)i >= n) return 255;
  return fade[i];
}

// memmove: a canvas drawn onto itself a few pixels along overlaps within a row.
void blitOpaqueRun(uint8_t* d, const uint8_t* s, int spanW, int mode) {
  if (mode == 1) { memmove(d, s, (size_t)spanW * 4); return; }
  int x = 0;
  while (x < spanW) {
    const int a = s[x * 4 + 3];
    if (a == 255) {
      int x2 = x + 1;
      while (x2 < spanW && s[x2 * 4 + 3] == 255) x2++;
      memmove(d + x * 4, s + x * 4, (size_t)(x2 - x) * 4);
      x = x2;
    } else if (a == 0) {
      x++;
    } else {
      blendPixel(d, x * 4, s[x * 4], s[x * 4 + 1], s[x * 4 + 2], a);
      x++;
    }
  }
}

// One source pixel at alpha sa (0..255): compositePixel in pixels.js for source-over and copy.
inline void blitPixel(uint8_t* d, const uint8_t* s, double sa, int mode) {
  if (sa > 254.999) sa = 255;  // a scaled alpha a hair under opaque is opaque
  if (mode == 0) { blendPixel(d, 0, s[0], s[1], s[2], sa); return; }
  d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = sa >= 255 ? 255 : sa <= 0 ? 0 : round8(sa);
}

}  // namespace

bool fillRect(uint8_t* dst, size_t dstBytes, int dstW, int x0, int y0, int x1, int y1,
              double r, double g, double b, double a, int mode) {
  if (!dst || (mode != 0 && mode != 1 && mode != 2) || !colourOk(r, g, b, a) || !rectFits(dstBytes, dstW, x0, y0, x1, y1)) return false;
  if (mode == 0 && a <= 0) return true;
  if (mode == 0 && a >= 255) {
    paintSpan(dst, (y0 * dstW + x0) * 4, (y0 * dstW + x1) * 4, r, g, b, 255, 0);
    const int rowBytes = (x1 - x0) * 4;
    const uint8_t* first = dst + (y0 * dstW + x0) * 4;
    for (int y = y0 + 1; y < y1; y++) memcpy(dst + (y * dstW + x0) * 4, first, (size_t)rowBytes);
    return true;
  }
  for (int y = y0; y < y1; y++) paintSpan(dst, (y * dstW + x0) * 4, (y * dstW + x1) * 4, r, g, b, a, mode);
  return true;
}

bool clearRect(uint8_t* dst, size_t dstBytes, int dstW, int x0, int y0, int x1, int y1) {
  if (!dst || !rectFits(dstBytes, dstW, x0, y0, x1, y1)) return false;
  if (x0 == 0 && x1 == dstW) { memset(dst + (size_t)y0 * dstW * 4, 0, (size_t)(y1 - y0) * dstW * 4); return true; }
  const int n = (x1 - x0) * 4;
  for (int y = y0; y < y1; y++) memset(dst + ((size_t)y * dstW + x0) * 4, 0, (size_t)n);
  return true;
}

bool blit(uint8_t* dst, size_t dstBytes, int dstW, int dstH,
          const uint8_t* src, size_t srcBytes, int srcW, int srcH,
          double sx, double sy, double sw, double sh, double dx, double dy, double dw, double dh,
          double alpha, int mode, bool useClip, int clipX0, int clipY0, int clipX1, int clipY1,
          const uint8_t* mask, size_t maskBytes, int maskX, int maskY, int maskW, int maskH,
          const uint8_t* fadeKeep, size_t fadeBytes, int fadeAlongX, int fadeOrigin) {
  if (!dst || !src || (mode != 0 && mode != 1) || alpha != alpha) return false;
  if (mask && (maskW <= 0 || maskH <= 0 || (size_t)maskW * (size_t)maskH > maskBytes)) return false;
  if (fadeKeep && fadeBytes == 0) fadeKeep = nullptr;
  if (!(sw > 0) || !(sh > 0) || dw == 0 || dh == 0 || (!(alpha > 0) && mode != 1)) return true;
  if (!pictureFits(dstBytes, dstW, dstH) || !pictureFits(srcBytes, srcW, srcH)) return false;
  // Rects the per-pixel source lookup can floor straight to an int. A NaN or a rect a billion pixels out is the JavaScript's.
  for (const double v : {sx, sy, sw, sh, dx, dy, dw, dh}) if (!(std::fabs(v) < 1e9)) return false;
  bool mirrorX = false, mirrorY = false;
  if (dw < 0) { dx += dw; dw = -dw; mirrorX = true; }
  if (dh < 0) { dy += dh; dh = -dh; mirrorY = true; }
  int x0 = std::max(0, floorInt(dx)), x1 = std::min(dstW, ceilInt(dx + dw));
  int y0 = std::max(0, floorInt(dy)), y1 = std::min(dstH, ceilInt(dy + dh));
  if (useClip) { x0 = std::max(x0, clipX0); y0 = std::max(y0, clipY0); x1 = std::min(x1, clipX1); y1 = std::min(y1, clipY1); }
  if (mask) { x0 = std::max(x0, maskX); y0 = std::max(y0, maskY); x1 = std::min(x1, maskX + maskW); y1 = std::min(y1, maskY + maskH); }
  if (x1 <= x0 || y1 <= y0) return true;
  // Unscaled at whole pixels: rows, with runs of opaque source pixels copied. The nearest-neighbour loop below
  // gives each pixel the same source pixel.
  if (!mask && !mirrorX && !mirrorY && alpha >= 1 && dw == sw && dh == sh && whole(sx) && whole(sy) && whole(dx) && whole(dy)) {
    const int spanW = x1 - x0, sox = (int)sx + (x0 - (int)dx), soy = (int)sy + (y0 - (int)dy), rows = y1 - y0;
    if (sox >= 0 && soy >= 0 && sox + spanW <= srcW && soy + rows <= srcH) {
      for (int row = 0; row < rows; row++) {
        const uint8_t* s = src + ((size_t)(soy + row) * srcW + sox) * 4;
        uint8_t* d = dst + ((size_t)(y0 + row) * dstW + x0) * 4;
        const int py = y0 + row;
        if (!fadeKeep || !fadeAlongX) {
          const int keep = fadeKeepAt(fadeKeep, fadeBytes, fadeAlongX, fadeOrigin, x0, py);
          if (keep == 255) { blitOpaqueRun(d, s, spanW, mode); continue; }
          if (keep == 0 && mode == 0) continue;
          for (int x = 0; x < spanW; x++) blitPixel(d + x * 4, s + x * 4, s[x * 4 + 3] * keep / 255.0, mode);
          continue;
        }
        for (int x = 0; x < spanW; ) {
          const int keep = fadeKeepAt(fadeKeep, fadeBytes, 1, fadeOrigin, x0 + x, py);
          if (keep == 255) {
            int x2 = x + 1;
            while (x2 < spanW && fadeKeepAt(fadeKeep, fadeBytes, 1, fadeOrigin, x0 + x2, py) == 255) x2++;
            blitOpaqueRun(d + x * 4, s + x * 4, x2 - x, mode);
            x = x2;
            continue;
          }
          if (keep != 0 || mode != 0) blitPixel(d + x * 4, s + x * 4, s[x * 4 + 3] * keep / 255.0, mode);
          x++;
        }
      }
      return true;
    }
  }
  for (int py = y0; py < y1; py++) {
    double v = (py + 0.5 - dy) / dh;
    if (v < 0 || v >= 1) continue;
    if (mirrorY) v = 1 - v;
    const int syy = (int)std::floor(sy + v * sh);
    if (syy < 0 || syy >= srcH) continue;
    const uint8_t* mrow = mask ? mask + (size_t)(py - maskY) * maskW : nullptr;
    const int rowKeep = fadeKeep && !fadeAlongX ? fadeKeepAt(fadeKeep, fadeBytes, 0, fadeOrigin, x0, py) : 255;
    if (!fadeAlongX && rowKeep == 0 && mode == 0) continue;
    for (int px = x0; px < x1; px++) {
      if (mrow && !mrow[px - maskX]) continue;
      double u = (px + 0.5 - dx) / dw;
      if (u < 0 || u >= 1) continue;
      if (mirrorX) u = 1 - u;
      const int sxx = (int)std::floor(sx + u * sw);
      if (sxx < 0 || sxx >= srcW) continue;
      const int keep = fadeAlongX ? fadeKeepAt(fadeKeep, fadeBytes, 1, fadeOrigin, px, py) : rowKeep;
      if (keep == 0 && mode == 0) continue;
      const uint8_t* sp = src + (syy * srcW + sxx) * 4;
      double sa = alpha >= 1 ? sp[3] : sp[3] * alpha;
      if (keep != 255) sa = sa * keep / 255.0;
      blitPixel(dst + (py * dstW + px) * 4, sp, sa, mode);
    }
  }
  return true;
}

bool fillRectLut(uint8_t* dst, size_t dstBytes, int dstW, int x0, int y0, int x1, int y1,
                 const double* lut, size_t lutEntries, bool perColumn, int mode) {
  if (!dst || !lut || (mode != 0 && mode != 1 && mode != 2) || !rectFits(dstBytes, dstW, x0, y0, x1, y1)) return false;
  const size_t stops = (size_t)(perColumn ? x1 - x0 : y1 - y0);
  if (lutEntries < stops) return false;
  for (size_t i = 0; i < stops; i++) if (!colourOk(lut[i * 4], lut[i * 4 + 1], lut[i * 4 + 2], lut[i * 4 + 3])) return false;
  for (int y = y0; y < y1; y++) {
    if (!perColumn) {
      const double* c = lut + (size_t)(y - y0) * 4;
      const double a = c[3];
      if (a > 0 || mode == 1) paintSpan(dst, (y * dstW + x0) * 4, (y * dstW + x1) * 4, c[0], c[1], c[2], a, mode);
      continue;
    }
    for (int x = x0; x < x1; x++) {
      const double* c = lut + (size_t)(x - x0) * 4;
      const double a = c[3];
      if (a <= 0 && mode != 1) continue;
      const int i = (y * dstW + x) * 4;
      if (mode == 0) blendPixel(dst, i, c[0], c[1], c[2], a);
      else paintSpan(dst, i, i + 4, c[0], c[1], c[2], a, mode);
    }
  }
  return true;
}

bool compositeMask(uint8_t* dst, size_t dstBytes, int dstW,
                   const uint8_t* cover, size_t coverBytes, int coverW,
                   int bx, int by, int x0, int y0, int x1, int y1,
                   double r, double g, double b, double scale, int mode) {
  if (!dst || !cover || (mode != 0 && mode != 1) || coverW <= 0 || !colourOk(r, g, b, scale)) return false;
  if (x1 <= x0 || y1 <= y0) return true;
  if (!rectFits(dstBytes, dstW, x0, y0, x1, y1)) return false;
  // The rectangle inside the coverage box, whose rows are coverW wide.
  if (x0 < bx || y0 < by || (int64_t)x1 - bx > coverW) return false;
  if (((int64_t)y1 - by) * coverW > (int64_t)std::min(coverBytes, (size_t)INT_MAX)) return false;
  for (int py = y0; py < y1; py++) {
    const uint8_t* c = cover + (size_t)(py - by) * coverW + (x0 - bx);
    for (int px = x0; px < x1; px++, c++) {
      const int cov = *c;
      if (cov == 0) continue;
      double a = scale * cov / 255.0;
      if (a > 254.999) a = 255;  // compositePixel: a scaled alpha a hair under opaque is opaque
      if (mode == 0) blendPixel(dst, (py * dstW + px) * 4, r, g, b, a);
      else {
        uint8_t* d = dst + (py * dstW + px) * 4;
        d[0] = u8(r); d[1] = u8(g); d[2] = u8(b); d[3] = a >= 255 ? 255 : a <= 0 ? 0 : round8(a);
      }
    }
  }
  return true;
}

bool fillSolid(uint8_t* dst, size_t dstBytes, int dstW, int dstH,
               const double* xy, int nPoints, const int* subs, int nSubs,
               bool evenodd, bool aa, double r, double g, double b, double a, int mode,
               int boxX0, int boxY0, int boxX1, int boxY1, const int* clips, int nClips) {
  if (!dst || (mode != 0 && mode != 1 && mode != 2) || dstH <= 0 || !colourOk(r, g, b, a) || !pictureFits(dstBytes, dstW, dstH)) return false;
  if (nPoints < 0 || nSubs < 0 || (nPoints > 0 && !xy) || (nSubs > 0 && !subs)) return false;
  // Every subpath inside the points before any edge is written: the edge buffer is sized from their counts.
  int64_t total = 0;
  for (int s = 0; s < nSubs; s++) {
    const int64_t start = subs[s * 2], n = subs[s * 2 + 1];
    if (n < 2 || start < 0 || start + n > nPoints) return false;
    total += n;
  }
  if (!total) return true;
  if (total > INT_MAX / 5) return false;
  FillScratch& sc = scratch();
  if (sc.edges.size() < (size_t)total * 5) sc.edges.resize(std::max((size_t)total * 5, sc.edges.size() * 2));
  double* edges = sc.edges.data();
  int ne = 0;
  double minY = 1e300, maxY = -1e300, minX = 1e300, maxX = -1e300;
  for (int s = 0; s < nSubs; s++) {
    const int start = subs[s * 2], n = subs[s * 2 + 1];
    for (int i = 0; i < n; i++) {
      const double ax = xy[(size_t)(start + i) * 2], ay = xy[(size_t)(start + i) * 2 + 1];
      const int j = i + 1 < n ? i + 1 : 0;
      const double bx = xy[(size_t)(start + j) * 2], by = xy[(size_t)(start + j) * 2 + 1];
      if (ay == by) continue;
      if (ax != ax || ay != ay || bx != bx || by != by) return true;  // a NaN corner: the JavaScript's bounds are NaN and it paints nothing
      const int o = ne * 5;
      if (ay < by) { edges[o] = ax; edges[o + 1] = ay; edges[o + 2] = bx; edges[o + 3] = by; edges[o + 4] = 1; }
      else { edges[o] = bx; edges[o + 1] = by; edges[o + 2] = ax; edges[o + 3] = ay; edges[o + 4] = -1; }
      ne++;
      minY = std::min(minY, std::min(ay, by)); maxY = std::max(maxY, std::max(ay, by));
      minX = std::min(minX, std::min(ax, bx)); maxX = std::max(maxX, std::max(ax, bx));
    }
  }
  if (!ne) return true;
  int y0 = std::max(0, floorInt(minY)), y1 = std::min(dstH, ceilInt(maxY));
  int bx0 = std::max(0, floorInt(minX)), bx1 = std::min(dstW, ceilInt(maxX));
  y0 = std::max(y0, boxY0); y1 = std::min(y1, boxY1); bx0 = std::max(bx0, boxX0); bx1 = std::min(bx1, boxX1);
  if (!(y1 > y0) || !(bx1 > bx0)) return true;
  if ((int)sc.xs.size() < ne) { const int n = std::max(ne, (int)sc.xs.size() * 2); sc.xs.resize(n); sc.ws.resize(n); }
  if ((int)sc.order.size() < ne) { const int n = std::max(ne, (int)sc.order.size() * 2); sc.order.resize(n); sc.active.resize(n); }
  double* xs = sc.xs.data(); double* ws = sc.ws.data();
  int* order = sc.order.data(); int* active = sc.active.data();
  for (int i = 0; i < ne; i++) order[i] = i * 5;
  for (int i = (ne >> 1) - 1; i >= 0; i--) sift(order, edges, i, ne);
  for (int end = ne - 1; end > 0; end--) { std::swap(order[0], order[end]); sift(order, edges, 0, end); }
  int next = 0, na = 0;
  const int bw = bx1 - bx0;
  const int lines = aa ? 4 : 1;
  const double weight = 1.0 / lines;
  if (aa) {
    if ((int)sc.cov.size() < bw + 2) { const int n = std::max(bw + 2, (int)sc.cov.size() * 2); sc.cov.assign(n, 0); sc.dif.assign(n, 0); }
  }
  // cov and dif are all zero between rows and between calls: a row clears what it read, and column bw after it.
  float* cov = sc.cov.data(); float* dif = sc.dif.data();
  for (int py = y0; py < y1; py++) {
    int lo = bw, hi = 0;
    for (int line = 0; line < lines; line++) {
      const double sy = py + (line + 0.5) * weight;
      while (next < ne && edges[order[next] + 1] <= sy) active[na++] = order[next++];
      int nx = 0, live = 0;
      for (int k = 0; k < na; k++) {
        const int o = active[k];
        const double ey1 = edges[o + 3];
        if (sy >= ey1) continue;
        active[live++] = o;
        const double ex0 = edges[o], ey0 = edges[o + 1];
        const double x = ex0 + (sy - ey0) * (edges[o + 2] - ex0) / (ey1 - ey0), w = edges[o + 4];
        int j = nx - 1;
        while (j >= 0 && xs[j] > x) { xs[j + 1] = xs[j]; ws[j + 1] = ws[j]; j--; }
        xs[j + 1] = x; ws[j + 1] = w; nx++;
      }
      na = live;
      int wind = 0;
      for (int i = 0; i < nx - 1; i++) {
        wind += evenodd ? 1 : (int)ws[i];
        if (!(evenodd ? (wind & 1) == 1 : wind != 0)) continue;
        if (!aa) {
          const int xa = std::max(bx0, jsRound(xs[i])), xb = std::min(bx1, jsRound(xs[i + 1]));
          if (xb > xa) clipSpan(py, xa, xb, clips, nClips, r, g, b, a, mode, dst, dstW);
          continue;
        }
        const double xa = std::max((double)bx0, xs[i]) - bx0, xb = std::min((double)bx1, xs[i + 1]) - bx0;
        if (!(xb > xa)) continue;
        const int ia = (int)xa, ib = (int)xb;  // 0 <= xa < xb <= bw
        if (ia < lo) lo = ia;
        if (ib >= hi) hi = ib < bw ? ib + 1 : bw;
        // Float32Array reads promote to float64, so the add is double and the store rounds back.
        if (ia == ib) cov[ia] = (float)((double)cov[ia] + (xb - xa) * weight);
        else {
          cov[ia] = (float)((double)cov[ia] + (ia + 1 - xa) * weight);
          dif[ia + 1] = (float)((double)dif[ia + 1] + weight);
          dif[ib] = (float)((double)dif[ib] - weight);
          cov[ib] = (float)((double)cov[ib] + (xb - ib) * weight);
        }
      }
    }
    if (!aa || hi <= lo) continue;
    double acc = 0;
    for (int x = lo; x < hi;) {
      acc += (double)dif[x];
      const double c = (double)cov[x] + acc;
      cov[x] = 0; dif[x] = 0;
      if (c < 0.004) {
        // Columns nothing wrote leave acc, and so c, as they are: the gap inside an outline, four at a time.
        for (x++; x + 4 <= hi && fourClear(cov, dif, x); x += 4) {}
        continue;
      }
      if (c <= 0.996) { clipSpan(py, bx0 + x, bx0 + x + 1, clips, nClips, r, g, b, a * c, mode, dst, dstW); x++; continue; }
      int e = x + 1;
      for (; e < hi; e++) {
        // The inside of a shape: clear columns keep the run going while the running sum alone covers them, four at a time.
        if (acc > 0.996) { while (e + 4 <= hi && fourClear(cov, dif, e)) e += 4; if (e >= hi) break; }
        const double nxt = acc + (double)dif[e];
        if ((double)cov[e] + nxt <= 0.996) break;
        acc = nxt; cov[e] = 0; dif[e] = 0;
      }
      clipSpan(py, bx0 + x, bx0 + e, clips, nClips, r, g, b, a, mode, dst, dstW);
      x = e;
    }
    cov[bw] = 0; dif[bw] = 0;
  }
  return true;
}

bool shiftRect(uint8_t* dst, size_t dstBytes, int dstW, int dstH, int x, int y, int w, int h, int dx, int dy) {
  if (!dst || dstH <= 0 || w <= 0 || h <= 0 || !pictureFits(dstBytes, dstW, dstH)) return false;
  if (x < 0 || y < 0 || w > dstW - x || h > dstH - y) return false;
  if (dx == 0 && dy == 0) return true;
  const int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
  if (adx >= w || ady >= h) return true;
  const int srcX = x + (dx > 0 ? 0 : adx);
  const int srcY = y + (dy > 0 ? 0 : ady);
  const int dstX = x + (dx > 0 ? adx : 0);
  const int dstY = y + (dy > 0 ? ady : 0);
  const int cw = w - adx, ch = h - ady;
  const size_t rowBytes = (size_t)cw * 4;
  const size_t stride = (size_t)dstW * 4;
  if (dy > 0) {
    for (int row = ch - 1; row >= 0; --row) {
      std::memmove(dst + (size_t)(dstY + row) * stride + (size_t)dstX * 4,
                   dst + (size_t)(srcY + row) * stride + (size_t)srcX * 4, rowBytes);
    }
  } else {
    for (int row = 0; row < ch; ++row) {
      std::memmove(dst + (size_t)(dstY + row) * stride + (size_t)dstX * 4,
                   dst + (size_t)(srcY + row) * stride + (size_t)srcX * 4, rowBytes);
    }
  }
  return true;
}

}  // namespace host::img
