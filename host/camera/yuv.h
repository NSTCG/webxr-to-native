#pragma once
// A camera's YUV 4:2:0 image (Android's YUV_420_888: three planes, any row stride, a chroma pixel stride of 1 for
// planar and 2 for semi-planar buffers) to top-down RGBA8, alpha 255. Full-range BT.601 (JFIF), the encoding
// Android's camera streams carry. Fixed point, the same arithmetic with and without NEON (camera_test compares
// the two): each chroma term is rounded as vqrdmulhq_s16 rounds, (a * b + 0x4000) >> 15.
#include <cstddef>
#include <cstdint>
#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#define HOST_YUV_NEON 1
#endif

namespace host {
namespace camera {

// Q15: R = Y + V' + 0.402 V', G = Y - 0.344136 U' - 0.714136 V', B = Y + U' + 0.772 U' (U' = U - 128, V' = V - 128).
constexpr int16_t kVR = 13173, kUG = 11277, kVG = 23401, kUB = 25297;

inline int yuvQ15(int a, int b) { return (a * b + 0x4000) >> 15; }
inline uint8_t yuvClamp(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
inline void yuvPixel(int y, int u, int v, uint8_t* o) {
  u -= 128; v -= 128;
  o[0] = yuvClamp(y + v + yuvQ15(v, kVR));
  o[1] = yuvClamp(y - yuvQ15(u, kUG) - yuvQ15(v, kVG));
  o[2] = yuvClamp(y + u + yuvQ15(u, kUB));
  o[3] = 255;
}

// One row of `w` pixels from x0 on: the chroma sample of pixel x is at (x / 2) * uvStep in its row.
inline void yuvRowScalar(const uint8_t* y, const uint8_t* u, const uint8_t* v, int uvStep, int x0, int w, uint8_t* out) {
  for (int x = x0; x < w; x++) yuvPixel(y[x], u[(x >> 1) * uvStep], v[(x >> 1) * uvStep], out + (size_t)x * 4);
}

inline void yuvRow(const uint8_t* y, const uint8_t* u, const uint8_t* v, int uvStep, int w, uint8_t* out) {
  int x = 0;
#ifdef HOST_YUV_NEON
  if (uvStep == 1 || uvStep == 2) {
    const int16x8_t c128 = vdupq_n_s16(128);
    const uint8x16_t opaque = vdupq_n_u8(255);
    // x + 16 < w, not <=: a load of semi-planar chroma reads the byte after its last sample, which for the last
    // block of the last row may be past the end of the plane. The scalar loop below takes those pixels.
    for (; x + 16 < w; x += 16) {
      const uint8x16_t yy = vld1q_u8(y + x);
      uint8x8_t u8, v8;
      if (uvStep == 2) { u8 = vld2_u8(u + x).val[0]; v8 = vld2_u8(v + x).val[0]; }
      else { u8 = vld1_u8(u + (x >> 1)); v8 = vld1_u8(v + (x >> 1)); }
      const int16x8_t us = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), c128), vs = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), c128);
      const int16x8_t r = vaddq_s16(vs, vqrdmulhq_n_s16(vs, kVR));
      const int16x8_t g = vnegq_s16(vaddq_s16(vqrdmulhq_n_s16(us, kUG), vqrdmulhq_n_s16(vs, kVG)));
      const int16x8_t b = vaddq_s16(us, vqrdmulhq_n_s16(us, kUB));
      // a chroma sample covers two pixels
      const int16x8x2_t r2 = vzipq_s16(r, r), g2 = vzipq_s16(g, g), b2 = vzipq_s16(b, b);
      const int16x8_t ylo = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(yy))), yhi = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(yy)));
      uint8x16x4_t px;
      px.val[0] = vcombine_u8(vqmovun_s16(vaddq_s16(ylo, r2.val[0])), vqmovun_s16(vaddq_s16(yhi, r2.val[1])));
      px.val[1] = vcombine_u8(vqmovun_s16(vaddq_s16(ylo, g2.val[0])), vqmovun_s16(vaddq_s16(yhi, g2.val[1])));
      px.val[2] = vcombine_u8(vqmovun_s16(vaddq_s16(ylo, b2.val[0])), vqmovun_s16(vaddq_s16(yhi, b2.val[1])));
      px.val[3] = opaque;
      vst4q_u8(out + (size_t)x * 4, px);
    }
  }
#endif
  yuvRowScalar(y, u, v, uvStep, x, w, out);
}

// The whole image: `out` is w * h * 4 bytes, rows top-down.
inline void yuv420ToRgba(const uint8_t* y, int yStride, const uint8_t* u, const uint8_t* v, int uvStride, int uvStep, int w, int h, uint8_t* out) {
  for (int r = 0; r < h; r++)
    yuvRow(y + (size_t)r * yStride, u + (size_t)(r >> 1) * uvStride, v + (size_t)(r >> 1) * uvStride, uvStep, w, out + (size_t)r * w * 4);
}

}  // namespace camera
}  // namespace host
