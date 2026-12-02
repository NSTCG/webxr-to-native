#pragma once
// Band-limited sample rate conversion for decoded audio (decodeAudioData's resampling to the context rate, WP-28g):
// a Kaiser-windowed sinc, evaluated from a polyphase table. Written from the textbook design (Kaiser's window
// formulas for a 120 dB stopband; Smith, "Digital Audio Resampling"), not from another implementation.
//
//   Cutoff 0.91 of the lower rate's Nyquist, the stopband from about its Nyquist: 48 taps each side at the lower
//   rate (so 96 for 44.1k <-> 48k, more when downsampling by more). A sweep up to 0.8 of that Nyquist comes through
//   with an SNR above 100 dB (host/tests/audio_test.cpp measures it).
//   Two integer rates whose reduced ratio L/M has L <= 4096 (44.1k -> 48k: 160/147) use one exact table row per
//   output phase; anything else up to 1024 rows interpolated linearly between neighbours.
//   Time alignment as before: output sample n sits at input position n * from / to; outside the input is silence.
// Not for the render thread: the constructor allocates (the table), process() does not.
#include <cstdint>
#include <vector>

namespace host {
namespace audio {

class SincResampler {
 public:
  SincResampler(double fromRate, double toRate);
  // The output length for `inLen` input frames: round(inLen * to / from), at least 1 for a non-empty input.
  uint32_t outLength(uint32_t inLen) const;
  // One channel: `in` (inLen frames) into `out` (outLen frames).
  void process(const float* in, uint32_t inLen, float* out, uint32_t outLen) const;
  int taps() const { return taps_; }
  bool exact() const { return exact_; }

 private:
  double from_, to_, step_;    // step_: input frames per output frame
  int taps_ = 0, first_ = 0;   // taps per row; the first tap's offset from floor(position)
  uint32_t phases_ = 0;        // table rows (exact: L; else rows - 1 intervals)
  bool exact_ = false;
  uint64_t num_ = 0, den_ = 1;  // exact: step = num_ / den_ (= M / L)
  std::vector<float> table_;    // rows x taps
};

}  // namespace audio
}  // namespace host
