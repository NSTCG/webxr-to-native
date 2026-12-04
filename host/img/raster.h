#pragma once
// The pixel loops of the Canvas 2D software rasterizer (runtime/src/images/canvas2d.js).
// The JavaScript keeps the context, the styles and the paths; these write the persistent
// RGBA8 bitmap directly. The arithmetic matches that file to the byte, including Math.round of
// positive values and truncation of a Uint8Array store (raster.cpp is compiled without fused
// multiply-add for it). Modes: 0 source-over, 1 copy, 2 destination-out. Every function answers
// false, having written nothing, for a picture of 2 GiB or more, for a colour with a channel outside 0..255 or a
// NaN in it, and for an image rect that is NaN or a billion pixels out: the JavaScript paints those.
#include <cstddef>
#include <cstdint>

namespace host::img {

// False when the rectangle does not fit the buffer or the mode is not 0, 1 or 2.
bool fillRect(uint8_t* dst, size_t dstBytes, int dstW, int x0, int y0, int x1, int y1,
              double r, double g, double b, double a, int mode);

// Zero the rectangle. False when it does not fit.
bool clearRect(uint8_t* dst, size_t dstBytes, int dstW, int x0, int y0, int x1, int y1);

// Nearest-neighbour blit, modes 0 and 1. clip is applied when useClip is true (device box, x1/y1 exclusive).
// mask (one byte per pixel, nonzero = inside) covers maskW x maskH device pixels at (maskX, maskY); null for none.
// fadeKeep (one byte per device pixel along X if fadeAlongX, else Y, origin fadeOrigin) scales source alpha; 255
// keeps it, 0 draws nothing under source-over and a transparent pixel of the source's colour under copy. A carousel
// edge fade is this table, not a second pass. Mirrors when dw or dh is negative. src may be dst (a canvas drawn onto
// itself). False when the mode is not 0 or 1 or a buffer is short.
bool blit(uint8_t* dst, size_t dstBytes, int dstW, int dstH,
          const uint8_t* src, size_t srcBytes, int srcW, int srcH,
          double sx, double sy, double sw, double sh, double dx, double dy, double dw, double dh,
          double alpha, int mode, bool useClip, int clipX0, int clipY0, int clipX1, int clipY1,
          const uint8_t* mask = nullptr, size_t maskBytes = 0, int maskX = 0, int maskY = 0, int maskW = 0, int maskH = 0,
          const uint8_t* fadeKeep = nullptr, size_t fadeBytes = 0, int fadeAlongX = 0, int fadeOrigin = 0);

// A rect filled from a colour table: lut is r, g, b, a (a in 0..255, globalAlpha applied) per column when
// perColumn, else per row. Modes 0, 1, 2. False when the rect does not fit, the table is short or the mode is wrong.
bool fillRectLut(uint8_t* dst, size_t dstBytes, int dstW, int x0, int y0, int x1, int y1,
                 const double* lut, size_t lutEntries, bool perColumn, int mode);

// Composite a glyph coverage mask (0..255) with a constant colour. scale is fill alpha (0..255) times globalAlpha.
// The rectangle is the device box already clipped to the canvas and the clip. False when a buffer is short or the mode is not 0 or 1.
bool compositeMask(uint8_t* dst, size_t dstBytes, int dstW,
                   const uint8_t* cover, size_t coverBytes, int coverW,
                   int bx, int by, int x0, int y0, int x1, int y1,
                   double r, double g, double b, double scale, int mode);

// Move the pixels of the rectangle (x, y, w, h) by (dx, dy) inside that rectangle (memmove, overlap-safe).
// A carousel scroll of the already-painted window: the uncovered sliver is painted afterwards. False when the
// rectangle does not fit the buffer.
bool shiftRect(uint8_t* dst, size_t dstBytes, int dstW, int dstH, int x, int y, int w, int h, int dx, int dy);

// Solid fill of a polygon path, the scanline filler in canvas2d.js. xy is x,y pairs; subs is (startPoint, count) per subpath.
// clips is x0,y0,x1,y1 per rectangle (nclips 0: no extra clip). box is the device box scanFill is limited to.
// aa is false for the copy operator. False when a buffer is short or the mode is not 0, 1 or 2.
bool fillSolid(uint8_t* dst, size_t dstBytes, int dstW, int dstH,
               const double* xy, int nPoints, const int* subs, int nSubs,
               bool evenodd, bool aa, double r, double g, double b, double a, int mode,
               int boxX0, int boxY0, int boxX1, int boxY1, const int* clips, int nClips);

}  // namespace host::img
