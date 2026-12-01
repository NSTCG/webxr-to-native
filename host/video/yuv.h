#pragma once
// A decoded video frame's Y'CbCr to top-down RGBA8, alpha 255. Unlike a camera's image (camera/yuv.h: always
// full-range BT.601), a video stream says how it is encoded, and nearly all of them are studio range: luma 16-235
// and chroma 16-240, which must be stretched to 0-255 or black comes out grey and white dim. The matrix is BT.601 or
// BT.709.
//
// Two forms. 8-bit samples with chroma at half width (4:2:0, 4:2:2), planar or semi-planar (a chroma pixel stride of
// 1 or 2, as libvpx and Android's YUV_420_888 hand them over): yuv8ToRgba, with NEON. Anything else libvpx decodes
// to (4:4:4, more than 8 bits in 16-bit words, reduced to their top 8): the yuvToRgba template, scalar.
// Fixed point, the same arithmetic in every path (video_test compares them): a coefficient is a whole part and a
// Q15 fraction, and each fraction's product is rounded as vqrdmulhq_s16 rounds, (a * b + 0x4000) >> 15.
#include <cmath>
#include <cstddef>
#include <cstdint>
#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#define HOST_VIDEO_YUV_NEON 1
#endif

namespace host {
namespace video {

// R = Y' + vr V, G = Y' - ug U - vg V, B = Y' + ub U, with Y' = (Y - yOff) (1 + yF), U and V less 128. vr and ub are
// 1 or 2 and a fraction; ug, vg and yF are fractions.
struct YuvCoeffs { int yOff; int16_t yF; int vrN; int16_t vrF, ugF, vgF; int ubN; int16_t ubF; };

inline YuvCoeffs yuvCoeffs(bool bt709, bool fullRange) {
  const double kr = bt709 ? 0.2126 : 0.299, kb = bt709 ? 0.0722 : 0.114, kg = 1 - kr - kb;
  const double ys = fullRange ? 1.0 : 255.0 / 219.0, cs = fullRange ? 1.0 : 255.0 / 224.0;
  const auto frac = [](double v) { const long q = std::lround(v * 32768); return (int16_t)(q > 32767 ? 32767 : q); };
  const double vr = 2 * (1 - kr) * cs, ub = 2 * (1 - kb) * cs;
  YuvCoeffs c{};
  c.yOff = fullRange ? 0 : 16; c.yF = frac(ys - 1);
  c.vrN = (int)vr; c.vrF = frac(vr - c.vrN);
  c.ugF = frac(2 * kb * (1 - kb) / kg * cs); c.vgF = frac(2 * kr * (1 - kr) / kg * cs);
  c.ubN = (int)ub; c.ubF = frac(ub - c.ubN);
  return c;
}

inline int yuvQ15(int a, int b) { return (a * b + 0x4000) >> 15; }
inline uint8_t yuvClamp(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
inline void yuvPixel(const YuvCoeffs& c, int y, int u, int v, uint8_t* o) {
  y -= c.yOff; y += yuvQ15(y, c.yF); u -= 128; v -= 128;
  o[0] = yuvClamp(y + c.vrN * v + yuvQ15(v, c.vrF));
  o[1] = yuvClamp(y - yuvQ15(u, c.ugF) - yuvQ15(v, c.vgF));
  o[2] = yuvClamp(y + c.ubN * u + yuvQ15(u, c.ubF));
  o[3] = 255;
}

// One row of `w` 8-bit pixels from x0 on: the chroma sample of pixel x is at (x / 2) * uvStep in its row.
inline void yuvRow8Scalar(const YuvCoeffs& c, const uint8_t* y, const uint8_t* u, const uint8_t* v, int uvStep, int x0, int w, uint8_t* out) {
  for (int x = x0; x < w; x++) yuvPixel(c, y[x], u[(x >> 1) * uvStep], v[(x >> 1) * uvStep], out + (size_t)x * 4);
}

inline void yuvRow8(const YuvCoeffs& c, const uint8_t* y, const uint8_t* u, const uint8_t* v, int uvStep, int w, uint8_t* out) {
  int x = 0;
#ifdef HOST_VIDEO_YUV_NEON
  if (uvStep == 1 || uvStep == 2) {
    const int16x8_t c128 = vdupq_n_s16(128), yOff = vdupq_n_s16((int16_t)c.yOff);
    const uint8x16_t opaque = vdupq_n_u8(255);
    // x + 16 < w, not <=: a load of semi-planar chroma reads the byte after its last sample, which for the last
    // block of the last row may be past the end of the plane. The scalar loop below takes those pixels.
    for (; x + 16 < w; x += 16) {
      const uint8x16_t yy = vld1q_u8(y + x);
      uint8x8_t u8, v8;
      if (uvStep == 2) { u8 = vld2_u8(u + x).val[0]; v8 = vld2_u8(v + x).val[0]; }
      else { u8 = vld1_u8(u + (x >> 1)); v8 = vld1_u8(v + (x >> 1)); }
      const int16x8_t us = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), c128), vs = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), c128);
      const int16x8_t r = vaddq_s16(vmulq_n_s16(vs, (int16_t)c.vrN), vqrdmulhq_n_s16(vs, c.vrF));
      const int16x8_t g = vnegq_s16(vaddq_s16(vqrdmulhq_n_s16(us, c.ugF), vqrdmulhq_n_s16(vs, c.vgF)));
      const int16x8_t b = vaddq_s16(vmulq_n_s16(us, (int16_t)c.ubN), vqrdmulhq_n_s16(us, c.ubF));
      // a chroma sample covers two pixels
      const int16x8x2_t r2 = vzipq_s16(r, r), g2 = vzipq_s16(g, g), b2 = vzipq_s16(b, b);
      int16x8_t ylo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(yy))), yOff), yhi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(yy))), yOff);
      ylo = vaddq_s16(ylo, vqrdmulhq_n_s16(ylo, c.yF)); yhi = vaddq_s16(yhi, vqrdmulhq_n_s16(yhi, c.yF));
      uint8x16x4_t px;
      px.val[0] = vcombine_u8(vqmovun_s16(vaddq_s16(ylo, r2.val[0])), vqmovun_s16(vaddq_s16(yhi, r2.val[1])));
      px.val[1] = vcombine_u8(vqmovun_s16(vaddq_s16(ylo, g2.val[0])), vqmovun_s16(vaddq_s16(yhi, g2.val[1])));
      px.val[2] = vcombine_u8(vqmovun_s16(vaddq_s16(ylo, b2.val[0])), vqmovun_s16(vaddq_s16(yhi, b2.val[1])));
      px.val[3] = opaque;
      vst4q_u8(out + (size_t)x * 4, px);
    }
  }
#endif
  yuvRow8Scalar(c, y, u, v, uvStep, x, w, out);
}

// The whole 8-bit image, chroma at half width: `ys` is the chroma planes' row shift (1 for 4:2:0, 0 for 4:2:2),
// strides are in bytes, `out` is w * h * 4 bytes.
inline void yuv8ToRgba(const YuvCoeffs& c, const uint8_t* y, int yStride, const uint8_t* u, int uStride, const uint8_t* v, int vStride,
                       int uvStep, int w, int h, int ys, uint8_t* out) {
  for (int r = 0; r < h; r++)
    yuvRow8(c, y + (ptrdiff_t)r * yStride, u + (ptrdiff_t)(r >> ys) * uStride, v + (ptrdiff_t)(r >> ys) * vStride, uvStep, w, out + (size_t)r * w * 4);
}

// Every other planar layout. S is the sample type: uint8_t, or uint16_t with `drop` = bit depth - 8. xs and ys are
// the chroma planes' shifts.
template <class S>
void yuvToRgba(const uint8_t* yp, int yStride, const uint8_t* up, int uStride, const uint8_t* vp, int vStride,
               int w, int h, int xs, int ys, int drop, const YuvCoeffs& c, uint8_t* out) {
  for (int r = 0; r < h; r++) {
    const S* y = (const S*)(yp + (ptrdiff_t)r * yStride);
    const S* u = (const S*)(up + (ptrdiff_t)(r >> ys) * uStride);
    const S* v = (const S*)(vp + (ptrdiff_t)(r >> ys) * vStride);
    uint8_t* o = out + (size_t)r * w * 4;
    for (int x = 0; x < w; x++, o += 4) yuvPixel(c, y[x] >> drop, u[x >> xs] >> drop, v[x >> xs] >> drop, o);
  }
}

}  // namespace video
}  // namespace host
