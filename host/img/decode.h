#pragma once
// Image codecs shared by the __native.img binding and the host tests: pure
// C++ over stb_image / stb_image_write, no V8. Pixels are RGBA8 with the rows
// TOP-DOWN (the first row is the top of the picture) and straight alpha.
// decode() flips nothing: WebGL's UNPACK_FLIP_Y_WEBGL decides that in the JS
// wrapper; createImageBitmap's imageOrientation is decodeWith's.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace host {
namespace img {

struct Image {
  int width = 0;
  int height = 0;
  std::vector<uint8_t> rgba;  // width * height * 4
  std::string error;          // non-empty on failure
  bool premultiplied = false; // decodeWith(premultiply)
  bool ok() const { return error.empty() && width > 0 && height > 0; }
};

// The largest picture decoded (WP-28g), checked from the header before any pixel is allocated, and for a crop or
// resize before it is made: 16384 on a side (GLES 3.2's largest texture on the Quest), 2^27 pixels (512 MiB RGBA).
constexpr int kMaxSide = 16384;
constexpr int64_t kMaxPixels = int64_t(1) << 27;

// PNG, JPEG, WebP, GIF (its first frame), BMP or SVG bytes → RGBA8, with the EXIF orientation applied (JPEG,
// PNG eXIf, WebP EXIF), as a browser shows an <img>. Any other container fails with an error (KTX2 goes through
// its own transcoder). Thread-safe: run it on any thread.
// SVG only in a build with HOST_HAS_SVG (nanosvg; CMake HOST_SVG, host.json web.svg).
Image decode(const uint8_t* bytes, size_t len);
// The same without the EXIF orientation: the rows as encoded (not what HTML's 'none' means any more: it was renamed
// 'from-image').
Image decodeRaw(const uint8_t* bytes, size_t len);

// createImageBitmap's formatting, done where the decode is (HTML "cropped to the source rectangle with
// formatting"): the orientation, then the crop, the resize, flipY and premultiply.
struct DecodeOptions {
  enum Orientation { FromImage, FlipY, None } orientation = FromImage;  // None: the encoded rows, EXIF ignored (the runtime never asks)
  bool crop = false; int sx = 0, sy = 0, sw = 0, sh = 0;  // in the oriented picture; outside it is transparent black
  int resizeWidth = 0, resizeHeight = 0;                  // 0: from the other (aspect kept) or the crop's
  enum Quality { Low, Medium, High, Pixelated } quality = Low;
  bool premultiply = false;
};
Image decodeWith(const uint8_t* bytes, size_t len, const DecodeOptions& opt);

// The picture's size from its header, nothing decoded (PNG, JPEG, WebP, GIF, BMP); false for anything else.
bool probe(const uint8_t* bytes, size_t len, int* width, int* height);
// The EXIF orientation tag (1..8), 1 when there is none.
int exifOrientation(const uint8_t* bytes, size_t len);
// Applies EXIF orientation 2..8 to the image in place (5..8 swap width and height).
void orient(Image& im, int orientation);

// An SVG document drawn at `scale` times its natural size (ceil(width * scale) x ceil(height * scale)); what
// decode() gives for scale 1. Fails in a build without HOST_HAS_SVG.
Image rasterSvg(const uint8_t* bytes, size_t len, float scale);

// True when the bytes look like an SVG document (a BOM, whitespace, then markup with <svg near the start).
bool isSvg(const uint8_t* bytes, size_t len);

// RGBA8 → PNG file bytes. Empty on bad arguments.
std::vector<uint8_t> encodePng(int width, int height, const uint8_t* rgba);

// Bilinear resample of a straight-alpha RGBA8 image. Empty on bad arguments. (decodeWith also has nearest for
// 'pixelated' and an area average for 'medium'/'high' downscales.)
std::vector<uint8_t> resize(const uint8_t* rgba, int width, int height, int newWidth, int newHeight);

}  // namespace img
}  // namespace host
