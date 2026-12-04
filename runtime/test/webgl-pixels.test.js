import { test } from 'node:test'
import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { fakeGL, last } from './webgl-fake-gl.js'
import { install } from '../src/webgl/index.js'
import { GL } from '../src/webgl/constants.gen.js'
import { rewriteDrawId } from '../src/webgl/shader-rewrite.js'
import { bytesPerPixel } from '../src/webgl/pixels.js'

function host() {
  const gl = fakeGL()
  const g = { __native: fakeNative({ gl }), console: { warn() {} } }
  install(g)
  const ctx = g.__hostCreateWebGLContext({ width: 8, height: 8 }, {})
  return { g, gl, ctx }
}
// 2 × 2 RGBA8: row 0 = red, green; row 1 = blue, half-alpha white.
const RGBA_2x2 = () => new Uint8Array([255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 128])

test('a typed-array upload with no flags is handed over by reference, with its element offset', () => {
  const { gl, ctx } = host()
  const px = RGBA_2x2()
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, 2, 2, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, px)
  const c = last(gl, 'texImage2D')
  assert.equal(c[9], px, 'same object, no copy'); assert.equal(c[10], 0)
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, 1, 1, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, px, 4)
  assert.equal(last(gl, 'texImage2D')[10], 4, 'srcOffset is passed through in elements')
})

test('UNPACK_FLIP_Y_WEBGL flips rows of a typed-array upload on the CPU, never touching the source', () => {
  const { gl, ctx } = host()
  ctx.pixelStorei(ctx.UNPACK_FLIP_Y_WEBGL, true)
  const px = RGBA_2x2(), orig = RGBA_2x2()
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, 2, 2, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, px)
  const c = last(gl, 'texImage2D')
  assert.notEqual(c[9], px)
  assert.deepEqual(Array.from(c[9]), [0, 0, 255, 255, 255, 255, 255, 128, 255, 0, 0, 255, 0, 255, 0, 255])
  assert.deepEqual(Array.from(px), Array.from(orig), 'the caller\'s array is untouched')
  assert.equal(c[10], 0)
  // A Float32 RGBA 1x2 flips by its own row size.
  const f = new Float32Array([1, 2, 3, 4, 5, 6, 7, 8])
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA32F, 1, 2, 0, ctx.RGBA, ctx.FLOAT, f)
  const d = last(gl, 'texImage2D')[9]
  assert.deepEqual(Array.from(new Float32Array(d.buffer, d.byteOffset, 8)), [5, 6, 7, 8, 1, 2, 3, 4])
  // texSubImage2D too, with srcOffset folded in.
  const big = new Uint8Array(4 + 16); big.set(RGBA_2x2(), 4)
  ctx.texSubImage2D(ctx.TEXTURE_2D, 0, 0, 0, 2, 2, ctx.RGBA, ctx.UNSIGNED_BYTE, big, 4)
  const s = last(gl, 'texSubImage2D')
  assert.deepEqual(Array.from(s[9]).slice(0, 4), [0, 0, 255, 255]); assert.equal(s[10], 0)
  // UNPACK_ALIGNMENT pads RGB rows.
  ctx.pixelStorei(ctx.UNPACK_ALIGNMENT, 4)
  const rgb = new Uint8Array([1, 2, 3, 0, /* row 1 */ 4, 5, 6, 0])  // 1 px wide RGB, 4-aligned rows
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGB, 1, 2, 0, ctx.RGB, ctx.UNSIGNED_BYTE, rgb)
  assert.deepEqual(Array.from(last(gl, 'texImage2D')[9]), [4, 5, 6, 0, 1, 2, 3, 0])
})

test('UNPACK_PREMULTIPLY_ALPHA_WEBGL premultiplies RGBA8 only', () => {
  const { gl, ctx } = host()
  ctx.pixelStorei(ctx.UNPACK_PREMULTIPLY_ALPHA_WEBGL, true)
  const px = RGBA_2x2()
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, 2, 2, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, px)
  const out = Array.from(last(gl, 'texImage2D')[9])
  assert.deepEqual(out.slice(12), [128, 128, 128, 128])
  assert.deepEqual(out.slice(0, 12), Array.from(px).slice(0, 12))
  const f = new Float32Array(8)
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA32F, 1, 2, 0, ctx.RGBA, ctx.FLOAT, f)
  assert.equal(last(gl, 'texImage2D')[9], f, 'a float upload is not premultiplied (and not copied)')
})

test('image sources: width/height from the source, flip and premultiply applied, formats converted', () => {
  const { gl, ctx } = host()
  const img = { width: 2, height: 2, __rgba: RGBA_2x2() }
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  let c = last(gl, 'texImage2D')
  assert.deepEqual(c.slice(1, 9), [GL.TEXTURE_2D, 0, GL.RGBA, 2, 2, 0, GL.RGBA, GL.UNSIGNED_BYTE])
  assert.equal(c[9], img.__rgba, 'straight RGBA8 with nothing to apply goes by reference')
  ctx.pixelStorei(ctx.UNPACK_FLIP_Y_WEBGL, true)
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.SRGB8_ALPHA8, 2, 2, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  c = last(gl, 'texImage2D')
  assert.equal(c[3], GL.SRGB8_ALPHA8)
  assert.deepEqual(Array.from(c[9]).slice(0, 8), [0, 0, 255, 255, 255, 255, 255, 128])
  ctx.pixelStorei(ctx.UNPACK_FLIP_Y_WEBGL, false)
  ctx.pixelStorei(ctx.UNPACK_PREMULTIPLY_ALPHA_WEBGL, true)
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  assert.deepEqual(Array.from(last(gl, 'texImage2D')[9]).slice(12), [128, 128, 128, 128])
  const pre = { width: 2, height: 2, __rgba: RGBA_2x2(), __premultiplied: true }
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, ctx.RGBA, ctx.UNSIGNED_BYTE, pre)
  assert.equal(last(gl, 'texImage2D')[9], pre.__rgba, 'an already premultiplied bitmap is not premultiplied twice')
  ctx.pixelStorei(ctx.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false)
  // RGB drops alpha, rows padded to UNPACK_ALIGNMENT 4 (2 px × 3 = 6 → 8).
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGB, ctx.RGB, ctx.UNSIGNED_BYTE, img)
  c = last(gl, 'texImage2D')
  assert.equal(c[7], GL.RGB)
  const rgb = Array.from(c[9])
  assert.equal(rgb.length, 16)
  assert.deepEqual(rgb.slice(0, 6), [255, 0, 0, 0, 255, 0]); assert.deepEqual(rgb.slice(8, 14), [0, 0, 255, 255, 255, 255])
  ctx.pixelStorei(ctx.UNPACK_ALIGNMENT, 1)
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.LUMINANCE_ALPHA, ctx.LUMINANCE_ALPHA, ctx.UNSIGNED_BYTE, img)
  assert.deepEqual(Array.from(last(gl, 'texImage2D')[9]), [255, 255, 0, 255, 0, 255, 255, 128])
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.ALPHA, ctx.ALPHA, ctx.UNSIGNED_BYTE, img)
  assert.deepEqual(Array.from(last(gl, 'texImage2D')[9]), [255, 255, 255, 128])
  // 9-arg form with an image source keeps the caller's size; 7-arg texSubImage2D takes the source's.
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, 2, 2, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  assert.deepEqual(last(gl, 'texImage2D').slice(4, 6), [2, 2])
  ctx.texSubImage2D(ctx.TEXTURE_2D, 0, 3, 5, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  assert.deepEqual(last(gl, 'texSubImage2D').slice(1, 9), [GL.TEXTURE_2D, 0, 3, 5, 2, 2, GL.RGBA, GL.UNSIGNED_BYTE])
  // A float type asked of an 8-bit image is uploaded as RGBA8 (warned once), an ImageData-shaped `data` is accepted, a closed bitmap throws.
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA16F, ctx.RGBA, ctx.HALF_FLOAT, img)
  assert.deepEqual(last(gl, 'texImage2D').slice(7, 9), [GL.RGBA, GL.UNSIGNED_BYTE])
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, ctx.RGBA, ctx.UNSIGNED_BYTE, { width: 1, height: 1, data: new Uint8ClampedArray([9, 8, 7, 6]) })
  assert.deepEqual(Array.from(last(gl, 'texImage2D')[9]), [9, 8, 7, 6])
  assert.throws(() => ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, ctx.RGBA, ctx.UNSIGNED_BYTE, { width: 1, height: 1, __rgba: null, data: null }), TypeError)
  // texImage3D with an image source passes the converted pixels and the caller's depth.
  ctx.texImage3D(ctx.TEXTURE_2D_ARRAY, 0, ctx.RGBA, 2, 2, 1, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  assert.deepEqual(last(gl, 'texImage3D').slice(1, 10), [GL.TEXTURE_2D_ARRAY, 0, GL.RGBA, 2, 2, 1, 0, GL.RGBA, GL.UNSIGNED_BYTE])
})

test('a window of a persistent bitmap uploads that rectangle and does not copy or read the rest back', () => {
  const { gl, ctx } = host()
  // 4×3 bitmap. The dirty rectangle is the middle 2×2.
  const bitmap = new Uint8Array(4 * 3 * 4)
  const put = (x, y, rgba) => bitmap.set(rgba, (y * 4 + x) * 4)
  put(1, 1, [1, 2, 3, 4]); put(2, 1, [5, 6, 7, 8]); put(1, 2, [9, 10, 11, 12]); put(2, 2, [13, 14, 15, 16])
  const view = { width: 2, height: 2, __rgba: bitmap, __rowStride: 4, __originX: 1, __originY: 1 }
  const before = bitmap.slice()
  ctx.texSubImage3D(ctx.TEXTURE_2D_ARRAY, 0, 8, 9, 1, 2, 2, 1, ctx.RGBA, ctx.UNSIGNED_BYTE, view)
  const sub = last(gl, 'texSubImage3D')
  assert.deepEqual(sub.slice(1, 11), [GL.TEXTURE_2D_ARRAY, 0, 8, 9, 1, 2, 2, 1, GL.RGBA, GL.UNSIGNED_BYTE])
  assert.equal(sub[11], bitmap, 'the upload is the persistent bitmap, not a copy')
  assert.equal(sub[12], (1 * 4 + 1) * 4, 'read from the rectangle\'s first pixel on: the rows above it are not part of the upload')
  assert.deepEqual(Array.from(bitmap), Array.from(before))
  const stores = gl.calls.filter(c => c[0] === 'pixelStorei')
  assert.deepEqual(stores.slice(0, 5), [
    ['pixelStorei', GL.UNPACK_ROW_LENGTH, 4],
    ['pixelStorei', GL.UNPACK_SKIP_PIXELS, 0],
    ['pixelStorei', GL.UNPACK_SKIP_ROWS, 0],
    ['pixelStorei', GL.UNPACK_SKIP_IMAGES, 0],
    ['pixelStorei', GL.UNPACK_IMAGE_HEIGHT, 0],
  ])
  assert.deepEqual(stores.slice(5), [
    ['pixelStorei', GL.UNPACK_ROW_LENGTH, 0],
    ['pixelStorei', GL.UNPACK_SKIP_PIXELS, 0],
    ['pixelStorei', GL.UNPACK_SKIP_ROWS, 0],
    ['pixelStorei', GL.UNPACK_SKIP_IMAGES, 0],
    ['pixelStorei', GL.UNPACK_IMAGE_HEIGHT, 0],
  ])
  // Wonderland sets UNPACK_FLIP_Y and uploads the same window: only those four pixels move, rows reversed.
  gl.calls.length = 0
  ctx.pixelStorei(ctx.UNPACK_FLIP_Y_WEBGL, true)
  ctx.texSubImage3D(ctx.TEXTURE_2D_ARRAY, 0, 8, 9, 1, 2, 2, 1, ctx.RGBA, ctx.UNSIGNED_BYTE, view)
  const flipped = last(gl, 'texSubImage3D')
  assert.notEqual(flipped[11], bitmap)
  assert.deepEqual(Array.from(flipped[11]), [9, 10, 11, 12, 13, 14, 15, 16, 1, 2, 3, 4, 5, 6, 7, 8])
  assert.deepEqual(Array.from(bitmap), Array.from(before), 'the bitmap is still the caller\'s')
  assert.equal(gl.calls.filter(c => c[0] === 'readPixels').length, 0)
  // A sub-rectangle of the window (the page's own UNPACK_SKIP_*): the offset moves, and the page's state comes back.
  gl.calls.length = 0
  ctx.pixelStorei(ctx.UNPACK_FLIP_Y_WEBGL, false); ctx.pixelStorei(ctx.UNPACK_SKIP_PIXELS, 1); ctx.pixelStorei(ctx.UNPACK_SKIP_ROWS, 1)
  ctx.texSubImage2D(ctx.TEXTURE_2D, 0, 0, 0, 1, 1, ctx.RGBA, ctx.UNSIGNED_BYTE, view)
  const one = last(gl, 'texSubImage2D')
  assert.equal(one[9], bitmap); assert.equal(one[10], (2 * 4 + 2) * 4)
  assert.deepEqual(gl.calls.filter(c => c[0] === 'pixelStorei').slice(-5, -2), [['pixelStorei', GL.UNPACK_ROW_LENGTH, 0], ['pixelStorei', GL.UNPACK_SKIP_PIXELS, 1], ['pixelStorei', GL.UNPACK_SKIP_ROWS, 1]])
  ctx.pixelStorei(ctx.UNPACK_SKIP_PIXELS, 0); ctx.pixelStorei(ctx.UNPACK_SKIP_ROWS, 0)
  // An odd row length under UNPACK_ALIGNMENT 8 is not GL's row stride: that window is copied out, tightly packed.
  const odd = new Uint8Array(3 * 2 * 4).map((_, i) => i)
  ctx.pixelStorei(ctx.UNPACK_ALIGNMENT, 8)
  ctx.texSubImage2D(ctx.TEXTURE_2D, 0, 0, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, { width: 2, height: 2, __rgba: odd, __rowStride: 3, __originX: 1, __originY: 0 })
  ctx.pixelStorei(ctx.UNPACK_ALIGNMENT, 4)
  const packed = last(gl, 'texSubImage2D')
  assert.notEqual(packed[9], odd); assert.deepEqual(Array.from(packed[9].subarray(0, 16)), [4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19, 20, 21, 22, 23])
  // A window that does not lie inside the bitmap's rows, or runs past its end, carries no pixels.
  assert.throws(() => ctx.texSubImage2D(ctx.TEXTURE_2D, 0, 0, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, { width: 2, height: 2, __rgba: bitmap, __rowStride: 4, __originX: 3, __originY: 0 }), TypeError)
  assert.throws(() => ctx.texSubImage2D(ctx.TEXTURE_2D, 0, 0, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, { width: 2, height: 2, __rgba: bitmap, __rowStride: 4, __originX: 1, __originY: 2 }), TypeError)
})

test('bytesPerPixel covers the WebGL2 format/type table', () => {
  assert.equal(bytesPerPixel(GL.RGBA, GL.UNSIGNED_BYTE), 4)
  assert.equal(bytesPerPixel(GL.RGB, GL.UNSIGNED_BYTE), 3)
  assert.equal(bytesPerPixel(GL.RGBA, GL.FLOAT), 16)
  assert.equal(bytesPerPixel(GL.RGBA, GL.HALF_FLOAT), 8)
  assert.equal(bytesPerPixel(GL.RGB, GL.UNSIGNED_SHORT_5_6_5), 2)
  assert.equal(bytesPerPixel(GL.RGBA, GL.UNSIGNED_INT_2_10_10_10_REV), 4)
  assert.equal(bytesPerPixel(GL.DEPTH_STENCIL, GL.UNSIGNED_INT_24_8), 4)
  assert.equal(bytesPerPixel(GL.RED_INTEGER, GL.UNSIGNED_SHORT), 2)
  assert.equal(bytesPerPixel(0x1234, GL.UNSIGNED_BYTE), 0)
})

test('rewriteDrawId: placement after #version / #extension, no-op without gl_DrawID', () => {
  const r0 = rewriteDrawId('#version 300 es\nvoid main(){}')
  assert.equal(r0.usesDrawId, false); assert.equal(r0.source, '#version 300 es\nvoid main(){}')
  const r1 = rewriteDrawId('#version 300 es\n#extension GL_OES_foo : enable\nvoid main(){ int i = gl_DrawID; }')
  assert.equal(r1.usesDrawId, true)
  assert.equal(r1.source, '#version 300 es\n#extension GL_OES_foo : enable\nuniform highp int webgl_gl_DrawID;\nvoid main(){ int i = webgl_gl_DrawID; }')
  const r2 = rewriteDrawId('void main(){ int i = gl_DrawID; }')
  assert.equal(r2.source.split('\n')[0], 'uniform highp int webgl_gl_DrawID;', 'no directives: declared first')
  const r3 = rewriteDrawId('#version 300 es\n#extension GL_ANGLE_multi_draw : require\nvoid main(){}')
  assert.equal(r3.usesDrawId, false)
  assert.equal(r3.source, '#version 300 es\n#define webgl_ANGLE_multi_draw 1\nvoid main(){}', 'the ANGLE line becomes the macro ANGLE would define, even when gl_DrawID is unused')
})

// A 4 × 3 RGBA8 source whose every pixel says where it is: (x, y, 0, 255), y counted from the top.
const GRID_4x3 = () => { const p = new Uint8Array(4 * 3 * 4); for (let y = 0; y < 3; y++) for (let x = 0; x < 4; x++) p.set([x, y, 0, 255], (y * 4 + x) * 4); return { width: 4, height: 3, __rgba: p } }
const cells = (data, w, h) => { const out = []; for (let i = 0; i < w * h; i++) out.push(`${data[i * 4]},${data[i * 4 + 1]}`); return out.join(' ') }

test('an explicit-size source upload sends the WebGL 2 sub-rectangle at the unpack skips, not the whole source', () => {
  const { gl, ctx } = host()
  const img = GRID_4x3()
  // Wonderland's Texture.updateSubImage at the canvas origin: the whole canvas with the dirty rect's size
  ctx.texSubImage3D(ctx.TEXTURE_2D_ARRAY, 0, 5, 6, 1, 2, 2, 1, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  let c = last(gl, 'texSubImage3D')
  assert.deepEqual([c[6], c[7]], [2, 2])
  assert.equal(cells(c[11], 2, 2), '0,0 1,0 0,1 1,1', 'the top-left 2 × 2 of the source, rows at the rect width')
  // the skips pick where the rect starts, at the source's own width
  ctx.pixelStorei(ctx.UNPACK_SKIP_PIXELS, 1); ctx.pixelStorei(ctx.UNPACK_SKIP_ROWS, 1)
  ctx.texSubImage2D(ctx.TEXTURE_2D, 0, 0, 0, 3, 2, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  c = last(gl, 'texSubImage2D')
  assert.deepEqual([c[5], c[6]], [3, 2])
  assert.equal(cells(c[9], 3, 2), '1,1 2,1 3,1 1,2 2,2 3,2')
  // and GL does not apply them a second time to the rect it is handed: zeroed around the call, then put back
  const i = gl.calls.lastIndexOf(c), store = (k) => gl.calls.slice(0, i).filter(x => x[0] === 'pixelStorei' && x[1] === k).at(-1)?.[2]
  assert.equal(store(ctx.UNPACK_SKIP_PIXELS), 0); assert.equal(store(ctx.UNPACK_SKIP_ROWS), 0)
  const after = gl.calls.slice(i).filter(x => x[0] === 'pixelStorei')
  assert.ok(after.some(x => x[1] === ctx.UNPACK_SKIP_PIXELS && x[2] === 1) && after.some(x => x[1] === ctx.UNPACK_SKIP_ROWS && x[2] === 1))
})

test('UNPACK_FLIP_Y flips the selected sub-rectangle, not the whole source', () => {
  const { gl, ctx } = host()
  const img = GRID_4x3()
  ctx.pixelStorei(ctx.UNPACK_FLIP_Y_WEBGL, true)
  ctx.texSubImage3D(ctx.TEXTURE_2D_ARRAY, 0, 0, 0, 0, 2, 2, 1, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  assert.equal(cells(last(gl, 'texSubImage3D')[11], 2, 2), '0,1 1,1 0,0 1,0', 'rows 0..1 of the source, bottom row first')
  // the whole-source form still flips the whole source
  ctx.texSubImage2D(ctx.TEXTURE_2D, 0, 0, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  assert.equal(cells(last(gl, 'texSubImage2D')[9], 4, 3).split(' ').slice(0, 4).join(' '), '0,2 1,2 2,2 3,2')
})

test('a sub-rectangle reaching past the source is zero there; one that matches the source goes by reference', () => {
  const { gl, ctx } = host()
  const img = GRID_4x3()
  ctx.pixelStorei(ctx.UNPACK_SKIP_PIXELS, 3)
  ctx.texSubImage2D(ctx.TEXTURE_2D, 0, 0, 0, 2, 1, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  assert.deepEqual([...last(gl, 'texSubImage2D')[9].subarray(0, 8)], [3, 0, 0, 255, 0, 0, 0, 0])
  ctx.pixelStorei(ctx.UNPACK_SKIP_PIXELS, 0)
  ctx.texSubImage2D(ctx.TEXTURE_2D, 0, 0, 0, 4, 3, ctx.RGBA, ctx.UNSIGNED_BYTE, img)
  assert.equal(last(gl, 'texSubImage2D')[9], img.__rgba)
})
