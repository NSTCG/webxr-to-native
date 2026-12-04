// The canvas pixel loops against the formulas in runtime/src/images/canvas2d.js. No V8, no device.
#undef NDEBUG  // the checks are assert()s: keep them in a Release build
#include "img/raster.h"
#include <cassert>
#include <cmath>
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

  // The same fade under source-over: the alpha is 255 * 128 / 255, exactly 128 and stored as that.
  std::fill(px.begin(), px.end(), 0);
  assert(blit(px.data(), px.size(), W, H, red.data(), red.size(), 2, 2, 0, 0, 2, 2, 0, 0, 2, 2, 1, 0, false, 0, 0, 0, 0,
              nullptr, 0, 0, 0, 0, 0, keep, 2, 0, 0));
  assert(at(px, W, 0, 0, 0) == 255 && at(px, W, 0, 0, 3) == 128 && at(px, W, 1, 1, 3) == 255);
  // A keep of 0 under copy leaves the source colour at alpha 0 (compositePixel's copy), scaled or not.
  uint8_t gone[2] = {0, 255};
  std::fill(px.begin(), px.end(), 9);
  assert(blit(px.data(), px.size(), W, H, red.data(), red.size(), 2, 2, 0, 0, 2, 2, 0, 0, 2, 2, 1, 1, false, 0, 0, 0, 0,
              nullptr, 0, 0, 0, 0, 0, gone, 2, 0, 0));
  assert(at(px, W, 0, 0, 0) == 255 && at(px, W, 0, 0, 1) == 0 && at(px, W, 0, 0, 3) == 0 && at(px, W, 0, 1, 3) == 255);
  std::fill(px.begin(), px.end(), 9);
  assert(blit(px.data(), px.size(), W, H, red.data(), red.size(), 2, 2, 0, 0, 2, 2, 0, 0, 4, 4, 1, 1, false, 0, 0, 0, 0,
              nullptr, 0, 0, 0, 0, 0, gone, 2, 0, 0));
  assert(at(px, W, 3, 0, 0) == 255 && at(px, W, 3, 0, 1) == 0 && at(px, W, 3, 0, 3) == 0 && at(px, W, 3, 1, 3) == 255);
  // A globalAlpha a hair under 1 over an opaque source is opaque, as compositePixel has it (254.9997 is not stored as 254).
  std::fill(px.begin(), px.end(), 0);
  assert(blit(px.data(), px.size(), W, H, red.data(), red.size(), 2, 2, 0, 0, 2, 2, 0, 0, 2, 2, 0.999999, 0, false, 0, 0, 0, 0));
  assert(at(px, W, 0, 0, 3) == 255);
  uint8_t full[1] = {255};
  std::fill(px.begin(), px.end(), 0);
  assert(compositeMask(px.data(), px.size(), W, full, 1, 1, 2, 2, 2, 2, 3, 3, 10, 20, 30, 254.9997, 0));
  assert(at(px, W, 2, 2, 0) == 10 && at(px, W, 2, 2, 3) == 255);
  // A rectangle wider than the coverage box, or below it, is refused, not read from the next row or past the end.
  assert(!compositeMask(px.data(), px.size(), W, cover, 4, 2, 1, 1, 1, 1, 4, 3, 0, 0, 255, 255, 0));
  assert(!compositeMask(px.data(), px.size(), W, cover, 4, 2, 1, 1, 1, 1, 3, 4, 0, 0, 255, 255, 0));

  // A canvas drawn onto itself two pixels along: the rows overlap and still land whole.
  std::fill(px.begin(), px.end(), 0);
  for (int x = 0; x < W; x++) { px[x * 4] = (uint8_t)(x + 1); px[x * 4 + 3] = 255; }
  assert(blit(px.data(), px.size(), W, H, px.data(), px.size(), W, H, 0, 0, W, H, 2, 0, W, H, 1, 0, false, 0, 0, 0, 0));
  for (int x = 2; x < W; x++) assert(at(px, W, x, 0, 0) == x - 1);

  // Subpaths that do not fit the points are refused before an edge is written (the second one here says -99 points,
  // which made the edge buffer one point long for the first one's hundred).
  {
    std::vector<double> many(200);
    for (int i = 0; i < 100; i++) { many[i * 2] = i % 7; many[i * 2 + 1] = i % 5; }
    const int bad[] = {0, 100, 0, -99};
    assert(!fillSolid(px.data(), px.size(), W, H, many.data(), 100, bad, 2, false, true, 1, 2, 3, 255, 0, 0, 0, W, H, nullptr, 0));
    const int past[] = {50, 60};
    assert(!fillSolid(px.data(), px.size(), W, H, many.data(), 100, past, 1, false, true, 1, 2, 3, 255, 0, 0, 0, W, H, nullptr, 0));
  }
  // A shape far larger than an int holds still covers the canvas (the cast of 1e12 is INT_MIN on x86).
  std::fill(px.begin(), px.end(), 0);
  const double huge[] = {-1e12, -1e12, 1e12, -1e12, 1e12, 1e12, -1e12, 1e12};
  for (int aa = 0; aa < 2; aa++) {
    std::fill(px.begin(), px.end(), 0);
    assert(fillSolid(px.data(), px.size(), W, H, huge, 4, subs, 1, false, aa == 1, 7, 8, 9, 255, aa ? 0 : 1, 0, 0, W, H, nullptr, 0));
    assert(at(px, W, 0, 0, 0) == 7 && at(px, W, W - 1, H - 1, 2) == 9 && at(px, W, W - 1, H - 1, 3) == 255);
  }
  // A NaN corner paints nothing, as the JavaScript does.
  std::fill(px.begin(), px.end(), 0);
  const double nan[] = {0, 0, 4, 0, 4, std::nan(""), 0, 2};
  assert(fillSolid(px.data(), px.size(), W, H, nan, 4, subs, 1, false, true, 7, 8, 9, 255, 0, 0, 0, W, H, nullptr, 0));
  for (size_t i = 0; i < px.size(); i++) assert(px[i] == 0);
  // Antialiased: half-covered edge pixels, and the coverage scratch is clean for the next shape (a triangle that
  // ends at the box's right edge, then a rect at whole pixels inside two clip rects).
  std::fill(px.begin(), px.end(), 0);
  const double tri[] = {0, 0, 8, 0, 8, 6};
  const int triSubs[] = {0, 3};
  assert(fillSolid(px.data(), px.size(), W, H, tri, 3, triSubs, 1, false, true, 0, 0, 0, 255, 0, 0, 0, W, H, nullptr, 0));
  assert(at(px, W, 7, 0, 3) == 255 && at(px, W, 0, 5, 3) == 0);
  std::fill(px.begin(), px.end(), 0);
  const double half[] = {1.5, 1, 5.5, 1, 5.5, 4, 1.5, 4};
  const int clips[] = {0, 0, 3, H, 4, 0, W, 3};
  assert(fillSolid(px.data(), px.size(), W, H, half, 4, subs, 1, false, true, 255, 0, 0, 255, 0, 0, 0, W, H, clips, 2));
  assert(at(px, W, 1, 1, 3) == 127 && at(px, W, 2, 3, 3) == 255 && at(px, W, 3, 1, 3) == 0);   // 127: 127.5 stored in a byte
  assert(at(px, W, 4, 2, 3) == 255 && at(px, W, 5, 2, 3) == 127 && at(px, W, 6, 2, 3) == 0 && at(px, W, 4, 3, 3) == 0);
  assert(at(px, W, 0, 1, 3) == 0 && at(px, W, 2, 0, 3) == 0 && at(px, W, 2, 4, 3) == 0);

  // A table alpha a hair under opaque is not rounded up: the per-pixel gradient fill stores it as 254.
  std::fill(px.begin(), px.end(), 0);
  const double near[] = {1, 2, 3, 254.9995};
  assert(fillRectLut(px.data(), px.size(), W, 0, 0, 1, 1, near, 1, true, 0));
  assert(at(px, W, 0, 0, 3) == 254);

  // Overlapping shift down by 1: row 0 of the 2x2 at (0,0) lands on row 1.
  std::fill(px.begin(), px.end(), 0);
  px[0] = 11; px[4] = 22; px[W * 4] = 33; px[W * 4 + 4] = 44;
  assert(shiftRect(px.data(), px.size(), W, H, 0, 0, 2, 2, 0, 1));
  assert(at(px, W, 0, 1, 0) == 11 && at(px, W, 1, 1, 0) == 22);
  // Left by 1 and up by 1 inside a 3x2 window; a rectangle past the picture is refused.
  std::fill(px.begin(), px.end(), 0);
  px[(1 * W + 2) * 4] = 55;
  assert(shiftRect(px.data(), px.size(), W, H, 1, 0, 3, 2, -1, -1));
  assert(at(px, W, 1, 0, 0) == 55);
  assert(!shiftRect(px.data(), px.size(), W, H, W - 1, 0, 2, 2, 0, 1));
  assert(!fillRect(px.data(), px.size(), W, 0, H - 1, W, H + 1, 1, 2, 3, 255, 0));
  return 0;
}
