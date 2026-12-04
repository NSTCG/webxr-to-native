// The canvas pixel loops against the formulas in runtime/src/images/canvas2d.js. No V8, no device.
#include "img/raster.h"
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

static uint8_t at(const std::vector<uint8_t>& p, int w, int x, int y, int c) { return p[((y * w + x) * 4) + c]; }

int main() {
  using namespace host::img;
  const int W = 8, H = 6;
  std::vector<uint8_t> px(W * H * 4, 0);

  assert(fillRect(px.data(), px.size(), W, 1, 1, 4, 3, 10, 20, 30, 255, 0));
  assert(at(px, W, 1, 1, 0) == 10 && at(px, W, 3, 2, 2) == 30 && at(px, W, 3, 2, 3) == 255);
  assert(at(px, W, 0, 1, 0) == 0 && at(px, W, 4, 1, 0) == 0);

  // 128 black over opaque white: source-over leaves 127 grey, alpha 255.
  for (int i = 0; i < 4; i++) px[i] = 255;
  assert(fillRect(px.data(), px.size(), W, 0, 0, 1, 1, 0, 0, 0, 128, 0));
  assert(at(px, W, 0, 0, 0) == 127 && at(px, W, 0, 0, 3) == 255);

  assert(clearRect(px.data(), px.size(), W, 0, 0, W, H));
  assert(at(px, W, 3, 3, 0) == 0);

  std::vector<uint8_t> src(2 * 2 * 4);
  src = {255, 0, 0, 255, 0, 255, 0, 128, 0, 0, 255, 255, 255, 255, 255, 64};
  std::fill(px.begin(), px.end(), 0);
  assert(blit(px.data(), px.size(), W, H, src.data(), src.size(), 2, 2, 0, 0, 2, 2, 3, 1, 2, 2, 1, 1, false, 0, 0, 0, 0));
  assert(at(px, W, 3, 1, 0) == 255 && at(px, W, 4, 1, 3) == 128 && at(px, W, 3, 2, 2) == 255 && at(px, W, 2, 1, 0) == 0);

  // A unit rectangle (0,0)-(4,0)-(4,2)-(0,2), copy, no antialiasing: pixels [0,4) x [0,2).
  std::fill(px.begin(), px.end(), 0);
  const double xy[] = {0, 0, 4, 0, 4, 2, 0, 2};
  const int subs[] = {0, 4};
  assert(fillSolid(px.data(), px.size(), W, H, xy, 4, subs, 1, false, false, 0, 0, 255, 255, 1, 0, 0, W, H, nullptr, 0));
  assert(at(px, W, 0, 0, 2) == 255 && at(px, W, 3, 1, 2) == 255 && at(px, W, 3, 1, 0) == 0);
  assert(at(px, W, 4, 0, 2) == 0 && at(px, W, 0, 2, 2) == 0);

  // A masked blit only writes where the mask is set.
  std::fill(px.begin(), px.end(), 0);
  std::vector<uint8_t> solid(2 * 2 * 4, 255);
  uint8_t mbits[4] = {1, 0, 0, 1};
  assert(blit(px.data(), px.size(), W, H, solid.data(), solid.size(), 2, 2, 0, 0, 2, 2, 0, 0, 2, 2, 1, 0, false, 0, 0, 0, 0, mbits, 4, 0, 0, 2, 2));
  assert(at(px, W, 0, 0, 3) == 255 && at(px, W, 1, 0, 3) == 0 && at(px, W, 0, 1, 3) == 0 && at(px, W, 1, 1, 3) == 255);

  // destination-out from a per-column table: column 0 punched out, column 1 untouched.
  std::fill(px.begin(), px.end(), 200);
  const double lut[] = {255, 255, 255, 255, 255, 255, 255, 0};
  assert(fillRectLut(px.data(), px.size(), W, 0, 0, 2, 2, lut, 2, true, 2));
  assert(at(px, W, 0, 0, 3) == 0 && at(px, W, 0, 1, 3) == 0 && at(px, W, 1, 0, 3) == 200);

  uint8_t cover[4] = {0, 255, 128, 0};
  std::fill(px.begin(), px.end(), 0);
  assert(compositeMask(px.data(), px.size(), W, cover, 4, 2, 1, 1, 1, 1, 3, 3, 0, 0, 255, 255, 0));
  assert(at(px, W, 1, 1, 3) == 0);
  assert(at(px, W, 2, 1, 2) == 255 && at(px, W, 2, 1, 3) == 255);
  assert(at(px, W, 1, 2, 2) == 255 && at(px, W, 1, 2, 3) == 128);

  // Viewport fade: a keep of 128 on row 0 scales opaque red to alpha 128.
  std::fill(px.begin(), px.end(), 0);
  std::vector<uint8_t> red(2 * 2 * 4, 0);
  for (int i = 0; i < 4; i++) { red[i * 4] = 255; red[i * 4 + 3] = 255; }
  uint8_t keep[2] = {128, 255};
  assert(blit(px.data(), px.size(), W, H, red.data(), red.size(), 2, 2, 0, 0, 2, 2, 0, 0, 2, 2, 1, 1, false, 0, 0, 0, 0,
              nullptr, 0, 0, 0, 0, 0, keep, 2, 0, 0));
  assert(at(px, W, 0, 0, 0) == 255 && at(px, W, 0, 0, 3) == 128);
  assert(at(px, W, 0, 1, 3) == 255);

  // Overlapping shift down by 1: row 0 of the 2x2 at (0,0) lands on row 1.
  std::fill(px.begin(), px.end(), 0);
  px[0] = 11; px[4] = 22; px[W * 4] = 33; px[W * 4 + 4] = 44;
  assert(shiftRect(px.data(), px.size(), W, H, 0, 0, 2, 2, 0, 1));
  assert(at(px, W, 0, 1, 0) == 11 && at(px, W, 1, 1, 0) == 22);
  return 0;
}
