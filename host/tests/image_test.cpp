// Round-trips a PNG written by stb_image_write through host/img/decode.cpp:
// top-down RGBA8 byte for byte, JPEG within tolerance, errors on junk, and
// the bilinear resize; GIF and BMP; EXIF orientation; createImageBitmap's formatting (decodeWith) and the size
// limits. No V8, no device.
#undef NDEBUG  // the checks are assert()s: keep them in a Release build
#include "img/decode.h"
#include <stb_image_write.h>  // the implementation is compiled in img/decode.cpp
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static void append(void* ctx, void* data, int size) {
  auto* v = static_cast<std::vector<uint8_t>*>(ctx);
  v->insert(v->end(), static_cast<uint8_t*>(data), static_cast<uint8_t*>(data) + size);
}

using host::img::Image;
static const uint8_t* at(const Image& im, int x, int y) { return &im.rgba[((size_t)y * im.width + x) * 4]; }
static bool near(const uint8_t* p, int r, int g, int b, int tol = 40) { return std::abs(p[0] - r) < tol && std::abs(p[1] - g) < tol && std::abs(p[2] - b) < tol; }

// GIF (its first frame) and BMP.
static void extraFormats() {
  // 1x1 GIF89a: a two-colour table (red, black), one pixel of index 0.
  const uint8_t gif[] = {'G', 'I', 'F', '8', '9', 'a', 1, 0, 1, 0, 0x80, 0, 0, 0xFF, 0, 0, 0, 0, 0, 0x2C, 0, 0, 0, 0, 1, 0, 1, 0, 0, 2, 2, 0x44, 1, 0, 0x3B};
  Image g = host::img::decode(gif, sizeof gif);
  assert(g.ok() && g.width == 1 && g.height == 1 && g.rgba[0] == 255 && g.rgba[1] == 0 && g.rgba[3] == 255);
  int w, h; assert(host::img::probe(gif, sizeof gif, &w, &h) && w == 1 && h == 1);
  std::vector<uint8_t> px(3 * 2 * 4); for (size_t i = 0; i < px.size(); i++) px[i] = (uint8_t)(i * 9 | 3);
  for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;  // BMP is written without alpha here
  std::vector<uint8_t> bmp; stbi_write_bmp_to_func(append, &bmp, 3, 2, 4, px.data());
  Image b = host::img::decode(bmp.data(), bmp.size());
  assert(b.ok() && b.width == 3 && b.height == 2);
  for (size_t i = 0; i < px.size(); i++) assert(b.rgba[i] == px[i]);
}

// A 32x16 JPEG, quadrants red | green over blue | white, with an APP1 Exif segment carrying `o` (0: none).
static std::vector<uint8_t> quadJpeg(int o, bool bigEndian) {
  std::vector<uint8_t> px(32 * 16 * 4);
  for (int y = 0; y < 16; y++) for (int x = 0; x < 32; x++) {
    uint8_t* p = &px[(y * 32 + x) * 4]; const bool r = x >= 16, b = y >= 8;
    p[0] = (!r && !b) || (r && b) ? 255 : 0; p[1] = (r && !b) || (r && b) ? 255 : 0; p[2] = b ? 255 : 0; p[3] = 255;
  }
  std::vector<uint8_t> jpg; stbi_write_jpg_to_func(append, &jpg, 32, 16, 4, px.data(), 95);
  if (!o) return jpg;
  std::vector<uint8_t> tiff = bigEndian ? std::vector<uint8_t>{'M', 'M', 0, 42, 0, 0, 0, 8, 0, 1, 0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, (uint8_t)o, 0, 0, 0, 0, 0, 0}
                                        : std::vector<uint8_t>{'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, (uint8_t)o, 0, 0, 0, 0, 0, 0, 0};
  std::vector<uint8_t> app = {0xFF, 0xE1, 0, 0, 'E', 'x', 'i', 'f', 0, 0};
  app.insert(app.end(), tiff.begin(), tiff.end());
  app[2] = (uint8_t)((app.size() - 2) >> 8); app[3] = (uint8_t)(app.size() - 2);
  jpg.insert(jpg.begin() + 2, app.begin(), app.end());
  return jpg;
}

// EXIF orientation: every value shows the quadrants where a browser shows them; decodeRaw keeps the encoded rows.
static void exif() {
  enum { R, G, B, W };
  const int col[4][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255}};
  // The colour at the shown top-left and top-right for orientations 1..8.
  const int tl[9] = {0, R, G, W, B, R, B, W, G}, tr[9] = {0, G, R, B, W, B, R, G, W};
  for (int o = 1; o <= 8; o++) for (int be = 0; be < 2; be++) {
    std::vector<uint8_t> jpg = quadJpeg(o, be);
    assert(host::img::exifOrientation(jpg.data(), jpg.size()) == o);
    Image im = host::img::decode(jpg.data(), jpg.size());
    const bool swap = o >= 5;
    assert(im.ok() && im.width == (swap ? 16 : 32) && im.height == (swap ? 32 : 16));
    const uint8_t* a = at(im, 1, 1); const uint8_t* b = at(im, im.width - 2, 1);
    assert(near(a, col[tl[o]][0], col[tl[o]][1], col[tl[o]][2]) && near(b, col[tr[o]][0], col[tr[o]][1], col[tr[o]][2]));
    Image raw = host::img::decodeRaw(jpg.data(), jpg.size());
    assert(raw.ok() && raw.width == 32 && near(at(raw, 1, 1), 255, 0, 0));
  }
  std::vector<uint8_t> plain = quadJpeg(0, false); assert(host::img::exifOrientation(plain.data(), plain.size()) == 1);
  // PNG eXIf (orientation 3) before the image data.
  std::vector<uint8_t> px(4 * 2 * 4, 0); px[3] = 255; px[0] = 255;  // (0,0) opaque red, the rest transparent
  std::vector<uint8_t> png; stbi_write_png_to_func(append, &png, 4, 2, 4, px.data(), 16);
  const uint8_t chunk[] = {0, 0, 0, 26, 'e', 'X', 'I', 'f', 'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};  // CRC 0: not checked
  png.insert(png.begin() + 33, chunk, chunk + sizeof chunk);  // after the signature and IHDR
  assert(host::img::exifOrientation(png.data(), png.size()) == 3);
  Image pi = host::img::decode(png.data(), png.size());
  assert(pi.ok() && at(pi, 3, 1)[0] == 255 && at(pi, 3, 1)[3] == 255 && at(pi, 0, 0)[3] == 0);
  // Damaged Exif: no orientation, no crash.
  std::vector<uint8_t> bad = quadJpeg(6, false); bad[2 + 4 + 6 + 4] = 0xFF; bad[2 + 4 + 6 + 5] = 0xFF;  // IFD offset past the end
  assert(host::img::exifOrientation(bad.data(), bad.size()) == 1);
}

// decodeWith: orientation, crop (transparent outside), resize (sizes rounded up from one side), flipY, premultiply.
static void formatting() {
  using host::img::DecodeOptions;
  std::vector<uint8_t> px(4 * 4 * 4);
  for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) { uint8_t* p = &px[(y * 4 + x) * 4]; p[0] = (uint8_t)(x * 60); p[1] = (uint8_t)(y * 60); p[2] = 10; p[3] = x == 3 ? 128 : 255; }
  std::vector<uint8_t> png; stbi_write_png_to_func(append, &png, 4, 4, 4, px.data(), 16);
  DecodeOptions o; o.crop = true; o.sx = 2; o.sy = -1; o.sw = 4; o.sh = 3;
  Image c = host::img::decodeWith(png.data(), png.size(), o);
  assert(c.ok() && c.width == 4 && c.height == 3);
  assert(at(c, 0, 0)[3] == 0 && at(c, 0, 1)[0] == 120 && at(c, 0, 1)[1] == 0 && at(c, 2, 1)[3] == 0);  // row -1 and columns past 3 empty
  DecodeOptions f; f.orientation = DecodeOptions::FlipY; f.premultiply = true;
  Image fl = host::img::decodeWith(png.data(), png.size(), f);
  assert(fl.ok() && fl.premultiplied && at(fl, 0, 0)[1] == 180 && at(fl, 3, 3)[0] == (180 * 128 + 127) / 255 && at(fl, 3, 3)[3] == 128);
  DecodeOptions r; r.resizeWidth = 2;  // 2 x ceil(4 * 2 / 4) = 2 x 2
  Image rs = host::img::decodeWith(png.data(), png.size(), r);
  assert(rs.ok() && rs.width == 2 && rs.height == 2);
  r.quality = DecodeOptions::Pixelated; r.resizeWidth = 8; r.resizeHeight = 4;
  Image nn = host::img::decodeWith(png.data(), png.size(), r);
  assert(nn.ok() && nn.width == 8 && nn.height == 4 && at(nn, 1, 0)[0] == 0 && at(nn, 2, 0)[0] == 60 && at(nn, 7, 3)[3] == 128);
  r.quality = DecodeOptions::High; r.resizeWidth = 1; r.resizeHeight = 1;  // an area average of all 16
  Image av = host::img::decodeWith(png.data(), png.size(), r);
  assert(av.ok() && av.width == 1 && std::abs(at(av, 0, 0)[3] - (255 * 12 + 128 * 4) / 16) <= 1);
  // 'none' keeps the encoded rows of an EXIF-rotated JPEG.
  std::vector<uint8_t> jpg = quadJpeg(6, false); DecodeOptions n; n.orientation = DecodeOptions::None;
  Image raw = host::img::decodeWith(jpg.data(), jpg.size(), n); assert(raw.ok() && raw.width == 32);
  DecodeOptions d; Image rot = host::img::decodeWith(jpg.data(), jpg.size(), d); assert(rot.ok() && rot.width == 16);
}

// The size limits, from the header before any pixel: a PNG claiming 20000 x 10 and one of 12000 x 12000.
static void limits() {
  std::vector<uint8_t> px(4, 255); std::vector<uint8_t> png; stbi_write_png_to_func(append, &png, 1, 1, 4, px.data(), 4);
  auto patched = [&](uint32_t w, uint32_t h) { std::vector<uint8_t> p = png; for (int i = 0; i < 4; i++) { p[16 + i] = (uint8_t)(w >> (24 - 8 * i)); p[20 + i] = (uint8_t)(h >> (24 - 8 * i)); } return p; };
  std::vector<uint8_t> wide = patched(20000, 10), square = patched(12000, 12000);
  Image a = host::img::decode(wide.data(), wide.size()); assert(!a.ok() && a.error.find("larger") != std::string::npos);
  Image b = host::img::decode(square.data(), square.size()); assert(!b.ok() && b.error.find("larger") != std::string::npos);
  host::img::DecodeOptions big; big.resizeWidth = 20000; big.resizeHeight = 20000;
  Image c = host::img::decodeWith(png.data(), png.size(), big); assert(!c.ok() && c.error.find("larger") != std::string::npos);
}

int main() {
  using host::img::decode; using host::img::encodePng; using host::img::resize;

  // A 5x3 picture where every pixel is distinct and the alpha varies.
  const int W = 5, H = 3;
  std::vector<uint8_t> px(W * H * 4);
  for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
    uint8_t* p = &px[(y * W + x) * 4];
    p[0] = (uint8_t)(x * 40); p[1] = (uint8_t)(y * 90); p[2] = (uint8_t)(255 - x * 40); p[3] = (x + y) % 2 ? 255 : 128;
  }

  // stb_image_write → decode: byte-exact, rows top-down (pixel (0,0) is the first four bytes).
  std::vector<uint8_t> png; stbi_write_png_to_func(append, &png, W, H, 4, px.data(), W * 4);
  assert(png.size() > 8 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G');
  host::img::Image a = decode(png.data(), png.size());
  assert(a.ok()); assert(a.error.empty()); assert(a.width == W && a.height == H);
  assert(a.rgba.size() == px.size()); assert(a.rgba == px);
  assert(a.rgba[0] == 0 && a.rgba[1] == 0 && a.rgba[2] == 255 && a.rgba[3] == 128);        // top-left
  assert(a.rgba[(2 * W + 4) * 4 + 0] == 160 && a.rgba[(2 * W + 4) * 4 + 1] == 180);          // bottom-right

  // Our own encoder → decode: the same bytes again.
  std::vector<uint8_t> png2 = encodePng(W, H, px.data());
  assert(!png2.empty());
  host::img::Image b = decode(png2.data(), png2.size());
  assert(b.ok() && b.width == W && b.height == H && b.rgba == px);
  assert(encodePng(0, H, px.data()).empty()); assert(encodePng(W, H, nullptr).empty());

  // JPEG: a flat colour survives within the codec's tolerance; alpha comes back opaque.
  std::vector<uint8_t> flat(8 * 8 * 4);
  for (size_t i = 0; i < flat.size(); i += 4) { flat[i] = 200; flat[i + 1] = 30; flat[i + 2] = 60; flat[i + 3] = 255; }
  std::vector<uint8_t> jpg; stbi_write_jpg_to_func(append, &jpg, 8, 8, 4, flat.data(), 95);
  assert(jpg.size() > 3 && jpg[0] == 0xFF && jpg[1] == 0xD8);
  host::img::Image c = decode(jpg.data(), jpg.size());
  assert(c.ok() && c.width == 8 && c.height == 8);
  for (size_t i = 0; i < c.rgba.size(); i += 4) {
    assert(std::abs(int(c.rgba[i]) - 200) < 10); assert(std::abs(int(c.rgba[i + 1]) - 30) < 10);
    assert(std::abs(int(c.rgba[i + 2]) - 60) < 10); assert(c.rgba[i + 3] == 255);
  }

  // Errors: junk, a truncated PNG, nothing, a format we do not carry (GIF header).
  const uint8_t junk[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  host::img::Image bad = decode(junk, sizeof junk); assert(!bad.ok() && !bad.error.empty());
  host::img::Image cut = decode(png.data(), png.size() / 2); assert(!cut.ok() && !cut.error.empty());
  host::img::Image none = decode(nullptr, 0); assert(!none.ok());
  const uint8_t gif[8] = {'G', 'I', 'F', '8', '9', 'a', 1, 0};
  host::img::Image g = decode(gif, sizeof gif); assert(!g.ok() && !g.error.empty());  // a GIF cut after its header
  const uint8_t tga[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 32, 0};
  host::img::Image t = decode(tga, sizeof tga); assert(!t.ok() && t.error.find("unsupported") != std::string::npos);
  extraFormats(); exif(); formatting(); limits();

  // SVG: sized by width/height (mm at 96 dpi), else the viewBox; a red square on the left half, nothing on the right.
  const char svgText[] = "\xEF\xBB\xBF<?xml version=\"1.0\"?>\n<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"20\" height=\"10\" viewBox=\"0 0 2 1\"><rect width=\"1\" height=\"1\" fill=\"#ff0000\"/></svg>";
  assert(host::img::isSvg(reinterpret_cast<const uint8_t*>(svgText), sizeof svgText - 1));
  host::img::Image s = decode(reinterpret_cast<const uint8_t*>(svgText), sizeof svgText - 1);
#ifndef HOST_HAS_SVG
  // A build without nanosvg (CMake HOST_SVG off) refuses SVG with an error, as an APK whose game did not ask for it.
  assert(!s.ok() && s.error.find("SVG") != std::string::npos);
#else
  assert(s.ok() && s.width == 20 && s.height == 10);
  const uint8_t* left = &s.rgba[(5 * 20 + 4) * 4]; const uint8_t* right = &s.rgba[(5 * 20 + 15) * 4];
  assert(left[0] == 255 && left[1] == 0 && left[3] == 255 && right[3] == 0);
  const char vbOnly[] = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 72 68.63\"><path d=\"M0 0h72v68z\"/></svg>";
  host::img::Image v = decode(reinterpret_cast<const uint8_t*>(vbOnly), sizeof vbOnly - 1);
  assert(v.ok() && v.width == 72 && v.height == 69);
  const char mm[] = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"10mm\" height=\"5mm\"/>";
  host::img::Image m = decode(reinterpret_cast<const uint8_t*>(mm), sizeof mm - 1);
  assert(m.ok() && m.width == 38 && m.height == 19);
  // rasterSvg: the same document at another size (what drawImage asks for when the picture lands scaled).
  host::img::Image twice = host::img::rasterSvg(reinterpret_cast<const uint8_t*>(svgText), sizeof svgText - 1, 2.0f);
  assert(twice.ok() && twice.width == 40 && twice.height == 20);
  assert(twice.rgba[(10 * 40 + 8) * 4] == 255 && twice.rgba[(10 * 40 + 8) * 4 + 3] == 255 && twice.rgba[(10 * 40 + 30) * 4 + 3] == 0);
  host::img::Image half = host::img::rasterSvg(reinterpret_cast<const uint8_t*>(svgText), sizeof svgText - 1, 0.5f);
  assert(half.ok() && half.width == 10 && half.height == 5);
  assert(!host::img::rasterSvg(reinterpret_cast<const uint8_t*>(svgText), sizeof svgText - 1, 0.0f).ok());
#endif
  const char notSvg[] = "<html><body>404</body></html>";
  assert(!host::img::isSvg(reinterpret_cast<const uint8_t*>(notSvg), sizeof notSvg - 1));
  assert(!decode(reinterpret_cast<const uint8_t*>(notSvg), sizeof notSvg - 1).ok());


  // Resize: a 2x2 red/blue checker to 4x4 keeps its corners and blends in the middle.
  const uint8_t checker[16] = {255, 0, 0, 255,  0, 0, 255, 255,  0, 0, 255, 255,  255, 0, 0, 255};
  std::vector<uint8_t> big = resize(checker, 2, 2, 4, 4);
  assert(big.size() == 64);
  assert(big[0] == 255 && big[2] == 0 && big[3] == 255);                 // (0,0) red
  assert(big[3 * 4 + 0] == 0 && big[3 * 4 + 2] == 255);                  // (3,0) blue
  assert(big[(3 * 4 + 3) * 4 + 0] == 255 && big[(3 * 4 + 3) * 4 + 2] == 0); // (3,3) red
  const uint8_t* mid = &big[(2 * 4 + 2) * 4];
  assert(mid[0] > 0 && mid[0] < 255 && mid[2] > 0 && mid[2] < 255 && mid[3] == 255);
  std::vector<uint8_t> same = resize(checker, 2, 2, 2, 2);
  assert(same.size() == 16 && std::equal(same.begin(), same.end(), checker));
  std::vector<uint8_t> small = resize(big.data(), 4, 4, 1, 1);
  assert(small.size() == 4 && small[3] == 255);
  assert(resize(nullptr, 2, 2, 4, 4).empty()); assert(resize(checker, 2, 2, 0, 4).empty());

  puts("image_test ok");
  return 0;
}
