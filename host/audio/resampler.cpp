// Kaiser-windowed sinc resampler (see resampler.h).
#include "audio/resampler.h"
#include <algorithm>
#include <cmath>

namespace host {
namespace audio {

namespace {
constexpr double PI = 3.14159265358979323846;
constexpr double kHalfTaps = 48;        // taps each side at the lower of the two rates
constexpr double kCutoff = 0.91;        // the passband's centre of transition, a fraction of the lower Nyquist
constexpr double kBeta = 12.2669;       // Kaiser beta for 120 dB: 0.1102 * (120 - 8.7)
constexpr uint32_t kMaxExactPhases = 4096, kMaxPhases = 1024;
constexpr size_t kMaxTable = 1u << 21;  // floats (8 MiB): fewer interpolated rows for very long kernels

double besselI0(double x) {  // the series sum (x/2)^2k / (k!)^2, to double precision
  double sum = 1, term = 1, q = x * x / 4;
  for (int k = 1; k < 200 && term > sum * 1e-17; k++) { term *= q / ((double)k * k); sum += term; }
  return sum;
}
uint64_t gcd(uint64_t a, uint64_t b) { while (b) { uint64_t t = a % b; a = b; b = t; } return a; }
}  // namespace

SincResampler::SincResampler(double fromRate, double toRate) : from_(fromRate), to_(toRate), step_(fromRate / toRate) {
  const double s = std::min(1.0, toRate / fromRate);  // < 1 when downsampling: the kernel widens by 1 / s
  const double width = kHalfTaps / s, a = s * kCutoff, i0b = besselI0(kBeta);
  const int half = (int)std::ceil(width - 1e-9);
  taps_ = 2 * half; first_ = -(half - 1);
  auto kernel = [&](double x) {
    double r = x / width; if (r <= -1 || r >= 1) return 0.0;
    double z = a * x, sinc = std::fabs(z) < 1e-12 ? 1.0 : std::sin(PI * z) / (PI * z);
    return a * sinc * besselI0(kBeta * std::sqrt(1 - r * r)) / i0b;
  };
  // Exact phases for two integer rates whose ratio reduces far enough (44.1k -> 48k: 160 rows).
  if (fromRate == std::floor(fromRate) && toRate == std::floor(toRate) && fromRate > 0 && toRate > 0) {
    uint64_t f = (uint64_t)fromRate, t = (uint64_t)toRate, g = gcd(f, t);
    if (t / g <= kMaxExactPhases && (size_t)(t / g) * taps_ <= kMaxTable) { exact_ = true; num_ = f / g; den_ = t / g; }
  }
  const uint32_t rows = exact_ ? (uint32_t)den_ : (uint32_t)std::max<size_t>(16, std::min<size_t>(kMaxPhases, kMaxTable / taps_ - 1)) + 1;
  phases_ = exact_ ? rows : rows - 1;
  table_.resize((size_t)rows * taps_);
  for (uint32_t r = 0; r < rows; r++) {
    const double frac = (double)r / phases_;
    float* row = &table_[(size_t)r * taps_];
    for (int k = 0; k < taps_; k++) row[k] = (float)kernel(frac - (first_ + k));
  }
}

uint32_t SincResampler::outLength(uint32_t inLen) const {
  if (!inLen) return 0;
  return (uint32_t)std::max(1.0, std::floor((double)inLen * to_ / from_ + 0.5));
}

void SincResampler::process(const float* in, uint32_t inLen, float* out, uint32_t outLen) const {
  const int T = taps_;
  for (uint32_t n = 0; n < outLen; n++) {
    int64_t i; const float* r0; const float* r1 = nullptr; float w = 0;
    if (exact_) {
      const uint64_t p = (uint64_t)n * num_;
      i = (int64_t)(p / den_); r0 = &table_[(size_t)(p % den_) * T];
    } else {
      const double t = (double)n * step_;
      i = (int64_t)std::floor(t);
      const double u = (t - (double)i) * phases_; uint32_t r = (uint32_t)u; if (r >= phases_) r = phases_ - 1;
      w = (float)(u - r); r0 = &table_[(size_t)r * T]; r1 = r0 + T;
    }
    const int64_t j0 = i + first_;
    double acc = 0;
    if (j0 >= 0 && j0 + T <= (int64_t)inLen) {  // eight float partial sums, which vectorise
      const float* x = in + j0;
      float s[8] = {};
      if (r1) for (int k = 0; k < T; k += 8) for (int l = 0; l < 8 && k + l < T; l++) s[l] += x[k + l] * (r0[k + l] + w * (r1[k + l] - r0[k + l]));
      else for (int k = 0; k < T; k += 8) for (int l = 0; l < 8 && k + l < T; l++) s[l] += x[k + l] * r0[k + l];
      acc = ((double)s[0] + s[1] + s[2] + s[3]) + ((double)s[4] + s[5] + s[6] + s[7]);
    } else {  // at the edges: silence outside the input
      const int k0 = (int)std::max<int64_t>(0, -j0), k1 = (int)std::min<int64_t>(T, (int64_t)inLen - j0);
      for (int k = k0; k < k1; k++) acc += (double)in[j0 + k] * (r1 ? r0[k] + w * (r1[k] - r0[k]) : r0[k]);
    }
    out[n] = (float)acc;
  }
}

}  // namespace audio
}  // namespace host
