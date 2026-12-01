#pragma once
// A decoded video frame's planar Y'CbCr to top-down RGBA8, alpha 255. Unlike a camera's image (camera/yuv.h: always
// full-range BT.601), a video stream says how it is encoded, and nearly all of them are studio range: luma 16-235
// and chroma 16-240, which must be stretched to 0-255 or black comes out grey and white dim. The matrix is BT.601 or
// BT.709. Samples are 8 bits, or 9 to 16 bits in 16-bit words (reduced to their top 8); chroma is at full, half
// (4:2:2, 4:4:0) or quarter (4:2:0) resolution. Fixed point, Q13.
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace host {
namespace video {

struct YuvCoeffs { int yOff, yMul, vr, ug, vg, ub; };

inline YuvCoeffs yuvCoeffs(bool bt709, bool fullRange) {
  const double kr = bt709 ? 0.2126 : 0.299, kb = bt709 ? 0.0722 : 0.114, kg = 1 - kr - kb;
  const double ys = fullRange ? 1.0 : 255.0 / 219.0, cs = fullRange ? 1.0 : 255.0 / 224.0;
  const auto q = [](double v) { return (int)std::lround(v * 8192); };
  return {fullRange ? 0 : 16, q(ys), q(2 * (1 - kr) * cs), q(2 * kb * (1 - kb) / kg * cs), q(2 * kr * (1 - kr) / kg * cs), q(2 * (1 - kb) * cs)};
}

inline uint8_t yuvClamp(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

// The three chroma terms of one chroma sample: they are the same for every pixel it covers.
struct YuvChroma { int r, g, b; };
inline YuvChroma yuvChroma(const YuvCoeffs& c, int u, int v) { u -= 128; v -= 128; return {c.vr * v, -c.ug * u - c.vg * v, c.ub * u}; }
inline void yuvPixel(const YuvCoeffs& c, int y, const YuvChroma& k, uint8_t* o) {
  const int yy = (y - c.yOff) * c.yMul + 4096;  // + 0.5 in Q13: rounds
  o[0] = yuvClamp((yy + k.r) >> 13); o[1] = yuvClamp((yy + k.g) >> 13); o[2] = yuvClamp((yy + k.b) >> 13); o[3] = 255;
}
inline void yuvPixel(const YuvCoeffs& c, int y, int u, int v, uint8_t* o) { yuvPixel(c, y, yuvChroma(c, u, v), o); }

// The whole image. S is the sample type: uint8_t, or uint16_t with `drop` = bit depth - 8. Strides are in bytes;
// xs and ys are the chroma planes' shifts (1, 1 for 4:2:0). `out` is w * h * 4 bytes.
template <class S>
void yuvToRgba(const uint8_t* yp, int yStride, const uint8_t* up, int uStride, const uint8_t* vp, int vStride,
               int w, int h, int xs, int ys, int drop, const YuvCoeffs& c, uint8_t* out) {
  for (int r = 0; r < h; r++) {
    const S* y = (const S*)(yp + (ptrdiff_t)r * yStride);
    const S* u = (const S*)(up + (ptrdiff_t)(r >> ys) * uStride);
    const S* v = (const S*)(vp + (ptrdiff_t)(r >> ys) * vStride);
    uint8_t* o = out + (size_t)r * w * 4;
    if (xs) {
      int x = 0;
      for (; x + 1 < w; x += 2, o += 8) {
        const YuvChroma k = yuvChroma(c, u[x >> 1] >> drop, v[x >> 1] >> drop);
        yuvPixel(c, y[x] >> drop, k, o); yuvPixel(c, y[x + 1] >> drop, k, o + 4);
      }
      if (x < w) yuvPixel(c, y[x] >> drop, u[x >> 1] >> drop, v[x >> 1] >> drop, o);  // an odd width's last column
    } else {
      for (int x = 0; x < w; x++, o += 4) yuvPixel(c, y[x] >> drop, u[x] >> drop, v[x] >> drop, o);
    }
  }
}

}  // namespace video
}  // namespace host
