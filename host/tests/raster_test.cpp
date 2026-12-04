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

  // A colour that is not 0..255, or a NaN, is the JavaScript's to paint: nothing written.
  std::fill(px.begin(), px.end(), 0);
  const double nanv = std::nan("");
  assert(!fillRect(px.data(), px.size(), W, 0, 0, 2, 2, 300, 2, 3, 128, 0));
  assert(!fillRect(px.data(), px.size(), W, 0, 0, 2, 2, 1, -1, 3, 128, 0));
  assert(!fillRect(px.data(), px.size(), W, 0, 0, 2, 2, 1, 2, 3, nanv, 0));
  assert(!fillSolid(px.data(), px.size(), W, H, xy, 4, subs, 1, false, true, 1, 2, nanv, 255, 0, 0, 0, W, H, nullptr, 0));
  { const uint8_t cover[] = {255}; assert(!compositeMask(px.data(), px.size(), W, cover, 1, 1, 0, 0, 0, 0, 1, 1, 1, 256, 3, 255, 0)); }
  { const double bad[] = {1, 2, 3, 255, 1, 2, 3, nanv}; assert(!fillRectLut(px.data(), px.size(), W, 0, 0, 2, 1, bad, 2, true, 0)); }
  // A source or destination rect that is NaN or a billion pixels out, and a NaN alpha, likewise.
  assert(!blit(px.data(), px.size(), W, H, src.data(), src.size(), 2, 2, 0, 0, 2, 2, nanv, 1, 2, 2, 1, 0, false, 0, 0, 0, 0));
  assert(!blit(px.data(), px.size(), W, H, src.data(), src.size(), 2, 2, 0, 0, 2e9, 2, 0, 0, 4, 4, 1, 0, false, 0, 0, 0, 0));
  assert(!blit(px.data(), px.size(), W, H, src.data(), src.size(), 2, 2, 0, 0, 2, 2, 0, 0, 4, 4, nanv, 1, false, 0, 0, 0, 0));
  for (uint8_t v : px) assert(v == 0);

  // Wide shapes, whose rows are read four clear columns at a time.
  {
    const int BW = 240, BH = 12;
    std::vector<uint8_t> big(BW * BH * 4, 0);
    const auto A = [&](int x, int y) { return big[(y * BW + x) * 4 + 3]; };
    // A panel with its edges inside pixels: 0.5 of column 3 and of column 230, whole rows 1..9, a quarter of row 10.
    const double panel[] = {3.5, 1, 230.5, 1, 230.5, 10.25, 3.5, 10.25};
    assert(fillSolid(big.data(), big.size(), BW, BH, panel, 4, subs, 1, false, true, 9, 8, 7, 255, 0, 0, 0, BW, BH, nullptr, 0));
    for (int y = 0; y < BH; y++) for (int x = 0; x < BW; x++) {
      const int rowA = y >= 1 && y < 10 ? 255 : y == 10 ? 63 : 0;   // 63: 63.75 stored in a byte
      const int want = x < 3 || x > 230 ? 0 : x == 3 || x == 230 ? (y >= 1 && y < 10 ? 127 : y == 10 ? 31 : 0) : rowA;
      assert(A(x, y) == want);
    }
    // An outline (even-odd): the gap between its sides stays untouched, the sides are whole.
    std::fill(big.begin(), big.end(), 0);
    const double ring[] = {2, 1, 236, 1, 236, 11, 2, 11, 9, 3, 229, 3, 229, 9, 9, 9};
    const int ringSubs[] = {0, 4, 4, 4};
    assert(fillSolid(big.data(), big.size(), BW, BH, ring, 8, ringSubs, 2, true, true, 9, 8, 7, 255, 0, 0, 0, BW, BH, nullptr, 0));
    for (int y = 0; y < BH; y++) for (int x = 0; x < BW; x++) {
      const bool outer = x >= 2 && x < 236 && y >= 1 && y < 11, inner = x >= 9 && x < 229 && y >= 3 && y < 9;
      assert(A(x, y) == (outer && !inner ? 255 : 0));
    }
    // A band over the top half of row 5 and one pixel's lower half at column 20: that pixel is whole, and the run it
    // starts ends there (the columns after it hold only the band's half, though nothing was written into them).
    std::fill(big.begin(), big.end(), 0);
    const double band[] = {0, 5, 200, 5, 200, 5.5, 0, 5.5, 20, 5.5, 21, 5.5, 21, 6, 20, 6};
    assert(fillSolid(big.data(), big.size(), BW, BH, band, 8, ringSubs, 2, false, true, 9, 8, 7, 255, 0, 0, 0, BW, BH, nullptr, 0));
    for (int x = 0; x < BW; x++) assert(A(x, 5) == (x == 20 ? 255 : x < 200 ? 127 : 0));
    for (int x = 0; x < BW; x++) assert(A(x, 4) == 0 && A(x, 6) == 0);
    // The scratch rows are clear again: a small shape afterwards is alone.
    std::fill(big.begin(), big.end(), 0);
    const double dot[] = {100, 2, 104, 2, 104, 4, 100, 4};
    assert(fillSolid(big.data(), big.size(), BW, BH, dot, 4, subs, 1, false, true, 9, 8, 7, 255, 0, 0, 0, BW, BH, nullptr, 0));
    int lit = 0; for (int i = 3; i < BW * BH * 4; i += 4) lit += big[i] == 255;
    assert(lit == 8 && A(100, 2) == 255 && A(103, 3) == 255);
  }
  return 0;
}
