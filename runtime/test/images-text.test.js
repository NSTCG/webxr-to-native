// Canvas 2D text and FontFace over a fake __native.img text engine: every glyph advances 0.5 em, inks a box
// 0.5 em wide from the baseline up 0.7 em, and the face's ascent / descent are 0.8 / 0.2 em.
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { install } from '../src/images/index.js'
import { fakeNative } from './fake-native.js'
import { fakeImg, px } from './images-support.test.js'

const SYSTEM = 0
function textGlobal({ fetch } = {}) {
  const img = fakeImg()
  const calls = img.calls; calls.fontLoad = []; calls.measure = []; calls.raster = []
  let next = 1
  img.fontSystem = () => SYSTEM
  img.fontLoad = (bytes) => { calls.fontLoad.push(bytes.byteLength); return next++ }
  img.textMeasure = (font, fallback, px, spacing, text, out) => {
    calls.measure.push({ font, fallback, px, spacing, text })
    const n = text.length, adv = 0.5 * px + spacing
    out[0] = n * adv; out[1] = 0; out[2] = n ? (n - 1) * adv + 0.5 * px : 0; out[3] = 0.7 * px; out[4] = 0; out[5] = 0.8 * px; out[6] = 0.2 * px
  }
  img.textRaster = (font, fallback, px, spacing, sx, sy, ox, oy, text, alpha, out) => {
    calls.raster.push({ font, px, spacing, sx, sy, ox, oy, text })
    const w = Math.round(text.length * (0.5 * px + spacing) * sx), h = Math.round(0.7 * px * sy)
    out[0] = w; out[1] = h; out[2] = Math.floor(ox); out[3] = Math.floor(oy) - h
    if (w * h === 0 || alpha.length < w * h) return false
    alpha.fill(255, 0, w * h)
    return true
  }
  const g = { __native: fakeNative({ img }), console: { warn: (...a) => g.warnings.push(a.join(' ')) }, warnings: [], document: {}, fetch }
  install(g)
  return { g, calls }
}
const fontFetch = (log) => async (url) => { log.push(url); return { ok: true, status: 200, arrayBuffer: async () => new ArrayBuffer(100) } }

test('FontFace from a url() loads through fetch and the face draws once added to document.fonts', async () => {
  const urls = []
  const { g, calls } = textGlobal({ fetch: fontFetch(urls) })
  const face = new g.FontFace('sui-generis', 'url(assets/fonts/sui-generis.ttf)')
  assert.equal(face.status, 'unloaded')
  g.document.fonts.add(await face.load())
  assert.deepEqual(urls, ['assets/fonts/sui-generis.ttf']); assert.equal(face.status, 'loaded'); assert.deepEqual(calls.fontLoad, [100])
  assert.equal(g.document.fonts.check('12px sui-generis'), true); assert.equal(g.document.fonts.check('12px other'), false)
  const ctx = new g.OffscreenCanvas(8, 8).getContext('2d')
  ctx.font = '12px sui-generis'; ctx.measureText('a')
  ctx.font = '12px "unknown face", sans-serif'; ctx.measureText('a')
  assert.deepEqual(calls.measure.map((c) => [c.font, c.fallback, c.px]), [[1, SYSTEM, 12], [SYSTEM, SYSTEM, 12]])
  g.document.fonts.delete(face)
  ctx.font = '12px sui-generis'; ctx.measureText('a')
  assert.equal(calls.measure.at(-1).font, SYSTEM, 'a face removed from document.fonts no longer draws')
})

test('FontFace from bytes loads at once; weight picks the closer face; pt and em sizes', async () => {
  const { g, calls } = textGlobal()
  const regular = new g.FontFace('Brand', new Uint8Array(40)), bold = new g.FontFace('Brand', new ArrayBuffer(50), { weight: 'bold' })
  await Promise.all([regular.loaded, bold.loaded])
  g.document.fonts.add(regular).add(bold)
  const ctx = new g.OffscreenCanvas(8, 8).getContext('2d')
  ctx.font = 'bold 9pt Brand'; ctx.measureText('a')
  ctx.font = '2em Brand'; ctx.measureText('a')
  assert.deepEqual(calls.measure.map((c) => [c.font, c.px]), [[bold.__id, 12], [regular.__id, 32]])
})

test('measureText: width, ink box and baselines follow textAlign and textBaseline', () => {
  const { g } = textGlobal()
  const ctx = new g.OffscreenCanvas(8, 8).getContext('2d')
  ctx.font = '10px sans-serif'
  let m = ctx.measureText('abcd')
  assert.equal(m.width, 20); assert.equal(m.actualBoundingBoxLeft, 0); assert.equal(m.actualBoundingBoxRight, 20)
  assert.equal(m.actualBoundingBoxAscent, 7); assert.equal(m.fontBoundingBoxAscent, 8); assert.equal(m.fontBoundingBoxDescent, 2); assert.equal(m.alphabeticBaseline, 0)
  ctx.textAlign = 'center'; ctx.textBaseline = 'top'
  m = ctx.measureText('abcd')
  assert.equal(m.actualBoundingBoxLeft, 10); assert.equal(m.actualBoundingBoxRight, 10)
  assert.equal(m.fontBoundingBoxAscent, 0); assert.equal(m.alphabeticBaseline, -8)
  ctx.letterSpacing = '1px'; assert.equal(ctx.measureText('abcd').width, 24)
  assert.equal(g.warnings.length, 0)
})

test('fillText paints the coverage in the fill colour at the aligned, transformed origin', () => {
  const { g, calls } = textGlobal()
  const c = new g.OffscreenCanvas(40, 20), ctx = c.getContext('2d')
  ctx.font = '10px sans-serif'; ctx.fillStyle = '#ff0000'
  ctx.translate(2, 0); ctx.scale(2, 2)
  ctx.textAlign = 'right'
  ctx.fillText('ab', 10, 8)   // width 10 user px: the pen starts at user x 0, device x 2; baseline device y 16
  const r = calls.raster.at(-1)
  // Rasterised at the pen's sub-pixel phase (whole pixels here), placed at its pixel (2, 16): see the cache test.
  assert.equal(r.ox, 0); assert.equal(r.oy, 0); assert.equal(r.sx, 2); assert.equal(r.sy, 2)
  assert.deepEqual(px(c.__rgba, 40, 2, 15), [255, 0, 0, 255])
  assert.deepEqual(px(c.__rgba, 40, 21, 2), [255, 0, 0, 255])
  assert.deepEqual(px(c.__rgba, 40, 22, 15), [0, 0, 0, 0])
  assert.deepEqual(px(c.__rgba, 40, 2, 16), [0, 0, 0, 0])
  ctx.resetTransform(); ctx.textAlign = 'left'; ctx.globalAlpha = 0.5; ctx.fillStyle = '#0000ff'
  ctx.fillText('a', 30, 19, 2)   // maxWidth 2 of 5: condensed horizontally
  assert.equal(calls.raster.at(-1).sx, 0.4)
  assert.equal(px(c.__rgba, 40, 30, 18)[2], 255); assert.equal(px(c.__rgba, 40, 30, 18)[3], 127)
})

test('fillText with the native coverage loop still draws colour emoji, and paints the coverage itself where the native call refuses', () => {
  for (const refuse of [false, true]) {
    const { g } = textGlobal()
    const img = g.__native.img, masks = []
    // A 4 x 2 run: the left half inked coverage, the right half a colour emoji (green, no coverage).
    img.textRaster = (font, fallback, px, spacing, sx, sy, ox, oy, text, alpha, out, rgba) => {
      out[0] = 4; out[1] = 2; out[2] = 0; out[3] = -2; out[4] = 1
      if (alpha.length < 8 || rgba.length < 32) return false
      alpha.fill(0, 0, 8); rgba.fill(0, 0, 32)
      for (let y = 0; y < 2; y++) { alpha[y * 4] = alpha[y * 4 + 1] = 255; for (let x = 2; x < 4; x++) rgba.set([0, 255, 0, 255], (y * 4 + x) * 4) }
      return true
    }
    // host/img/raster.cpp compositeMask for an opaque colour, source-over.
    img.compositeMask = (dst, dstW, cover, coverW, bx, by, x0, y0, x1, y1, r, gg, b) => {
      masks.push([x0, y0, x1, y1])
      if (refuse) return false
      for (let y = y0; y < y1; y++) for (let x = x0; x < x1; x++) if (cover[(y - by) * coverW + x - bx]) dst.set([r, gg, b, 255], (y * dstW + x) * 4)
      return true
    }
    const c = new g.OffscreenCanvas(8, 4), ctx = c.getContext('2d')
    ctx.font = '10px sans-serif'; ctx.fillStyle = '#ff0000'
    ctx.beginPath(); ctx.rect(0, 0, 1, 4); ctx.rect(1, 0, 7, 4); ctx.clip()   // two clip rects: the run is painted a rect at a time
    ctx.fillText('a', 1, 3)   // the run's box is (1, 1)-(5, 3)
    assert.deepEqual(masks, [[1, 1, 5, 3]], 'only the clip rect the run lies in')
    assert.deepEqual(px(c.__rgba, 8, 1, 1), [255, 0, 0, 255]); assert.deepEqual(px(c.__rgba, 8, 2, 2), [255, 0, 0, 255])
    assert.deepEqual(px(c.__rgba, 8, 3, 1), [0, 255, 0, 255], 'the emoji in its own colour'); assert.deepEqual(px(c.__rgba, 8, 4, 2), [0, 255, 0, 255])
    assert.deepEqual(px(c.__rgba, 8, 0, 1), [0, 0, 0, 0]); assert.deepEqual(px(c.__rgba, 8, 5, 1), [0, 0, 0, 0])
  }
})

test('fillText keeps rasterised text: the same label again, or moved by whole pixels, is drawn without a raster', () => {
  const { g, calls } = textGlobal()
  const c = new g.OffscreenCanvas(60, 20), ctx = c.getContext('2d')
  ctx.font = '10px sans-serif'; ctx.fillStyle = '#ff0000'
  ctx.fillText('ab', 2, 10)
  const n = calls.raster.length
  ctx.clearRect(0, 0, 60, 20); ctx.fillText('ab', 2, 10)
  ctx.fillText('ab', 30, 12)                               // moved by whole pixels
  assert.equal(calls.raster.length, n)
  assert.deepEqual(px(c.__rgba, 60, 2, 9), [255, 0, 0, 255]); assert.deepEqual(px(c.__rgba, 60, 30, 11), [255, 0, 0, 255])
  ctx.fillText('ab', 30.5, 12); ctx.fillText('ba', 2, 10)  // another phase, another string
  assert.equal(calls.raster.length, n + 2)
})

test('fillText grows its coverage scratch for large text and draws nothing for blank text', () => {
  const { g, calls } = textGlobal()
  const c = new g.OffscreenCanvas(4, 4), ctx = c.getContext('2d')
  ctx.font = '400px sans-serif'; ctx.fillStyle = '#00ff00'
  ctx.fillText('wide', 0, 270)   // 800 x 280 > the 64 KB scratch, rows -10 to 269
  assert.equal(calls.raster.length, 2)
  assert.deepEqual(px(c.__rgba, 4, 0, 3), [0, 255, 0, 255])
  calls.raster.length = 0
  ctx.fillText('', 0, 0); assert.equal(calls.raster.length, 0)
})

test('a variable face (weight "100 900") draws normal text as it is and bold emboldened, and matches weights inside its range', async () => {
  const { g, calls } = textGlobal()
  const variable = new g.FontFace('Var', new Uint8Array(40), { weight: '100 900' })
  const regular = new g.FontFace('Reg', new Uint8Array(41))
  await Promise.all([variable.loaded, regular.loaded]); g.document.fonts.add(variable).add(regular)
  const inked = (font) => {
    const c = new g.OffscreenCanvas(64, 32), ctx = c.getContext('2d')
    ctx.font = font; ctx.fillStyle = '#000'; ctx.fillText('ab', 8, 24)
    let n = 0; for (let i = 3; i < c.__rgba.length; i += 4) if (c.__rgba[i]) n++
    return n
  }
  const plain = inked('20px Reg')
  assert.equal(inked('20px Var'), plain, 'normal-weight text in a variable face gets no synthetic bold')
  assert.equal(inked('400 20px Var'), plain)
  assert.ok(inked('bold 20px Var') > plain, 'bold is drawn bolder (the host draws the default instance)')
  assert.equal(inked('bold 20px Var'), inked('bold 20px Reg'))
  // Matching: 500 is inside "100 600", so that face beats a static bold one (it read as weight 100 before).
  const fam = [new g.FontFace('Fam', new Uint8Array(42), { weight: '100 600' }), new g.FontFace('Fam', new Uint8Array(43), { weight: 'bold' })]
  await Promise.all(fam.map((f) => f.loaded)); for (const f of fam) g.document.fonts.add(f)
  const ctx = new g.OffscreenCanvas(8, 8).getContext('2d')
  ctx.font = '500 12px Fam'; ctx.measureText('a'); assert.equal(calls.measure.at(-1).font, fam[0].__id)
  ctx.font = '800 12px Fam'; ctx.measureText('a'); assert.equal(calls.measure.at(-1).font, fam[1].__id)
})
