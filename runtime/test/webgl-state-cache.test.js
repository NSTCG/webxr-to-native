// The redundant-state cache (WP-28c, runtime/src/webgl/state-cache.js): unchanged binds, enables and fixed-function
// state never reach the native; everything that changes the state behind JS forgets what it would contradict.
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { fakeGL, count } from './webgl-fake-gl.js'
import { install } from '../src/webgl/index.js'
import { GL } from '../src/webgl/constants.gen.js'
import { cacheCounters } from '../src/webgl/state-cache.js'

function host(config, glOpts) {
  const gl = fakeGL(glOpts)
  const g = { __native: fakeNative({ gl, config }), console: { warn() {} } }
  install(g)
  const ctx = g.__hostCreateWebGLContext({ width: 64, height: 64, dispatchEvent() {} }, {})
  return { g, gl, ctx }
}
const calls = (gl, fn) => { const n = gl.calls.length; fn(); return gl.calls.slice(n).map((c) => c[0]) }

test('unchanged binds and state are dropped, changed ones pass, and the skips are counted', () => {
  const { gl, ctx } = host()
  const b = ctx.createBuffer(), c = ctx.createBuffer(), p = ctx.createProgram()
  const skipped0 = cacheCounters()[0]
  assert.deepEqual(calls(gl, () => {
    ctx.bindBuffer(ctx.ARRAY_BUFFER, b); ctx.bindBuffer(ctx.ARRAY_BUFFER, b); ctx.bindBuffer(ctx.ARRAY_BUFFER, c)
    ctx.useProgram(p); ctx.useProgram(p)
    ctx.enable(ctx.BLEND); ctx.enable(ctx.BLEND); ctx.disable(ctx.BLEND)
    ctx.viewport(0, 0, 10, 10); ctx.viewport(0, 0, 10, 10); ctx.viewport(0, 0, 10, 11)
    ctx.blendFunc(ctx.ONE, ctx.ZERO); ctx.blendFuncSeparate(ctx.ONE, ctx.ZERO, ctx.ONE, ctx.ZERO)   // the same state
    ctx.blendEquation(ctx.FUNC_ADD); ctx.blendEquationSeparate(ctx.FUNC_ADD, ctx.FUNC_ADD)
    ctx.depthMask(false); ctx.depthMask(0); ctx.colorMask(true, true, true, false); ctx.colorMask(1, 1, 1, 0)
    ctx.clearColor(0, 0, 0, 1); ctx.clearColor(0, 0, 0, 1); ctx.depthFunc(ctx.LEQUAL); ctx.depthFunc(ctx.LEQUAL)
    ctx.cullFace(ctx.BACK); ctx.cullFace(ctx.BACK); ctx.frontFace(ctx.CCW); ctx.frontFace(ctx.CCW)
  }), ['bindBuffer', 'bindBuffer', 'useProgram', 'enable', 'disable', 'viewport', 'viewport', 'blendFunc', 'blendEquation',
    'depthMask', 'colorMask', 'clearColor', 'depthFunc', 'cullFace', 'frontFace'])
  assert.equal(cacheCounters()[0] - skipped0, 12)
  assert.equal(ctx.isEnabled(ctx.BLEND), false, 'isEnabled answered from the cache')
  assert.equal(count(gl, 'isEnabled'), 0)
})

test('textures per unit and target; activeTexture; deletes unbind as GL does', () => {
  const { gl, ctx } = host()
  const t = ctx.createTexture(), u = ctx.createTexture()
  assert.deepEqual(calls(gl, () => ctx.bindTexture(ctx.TEXTURE_2D, t)), ['bindTexture'], 'the active unit is not known yet: through')
  assert.deepEqual(calls(gl, () => { ctx.activeTexture(ctx.TEXTURE0); ctx.bindTexture(ctx.TEXTURE_2D, t); ctx.bindTexture(ctx.TEXTURE_2D, t) }), ['activeTexture', 'bindTexture'])
  assert.deepEqual(calls(gl, () => { ctx.activeTexture(ctx.TEXTURE1); ctx.bindTexture(ctx.TEXTURE_2D, t); ctx.bindTexture(ctx.TEXTURE_CUBE_MAP, u) }), ['activeTexture', 'bindTexture', 'bindTexture'], 'another unit, another target')
  assert.deepEqual(calls(gl, () => { ctx.activeTexture(ctx.TEXTURE0); ctx.bindTexture(ctx.TEXTURE_2D, t) }), ['activeTexture'])
  const name = t._name
  ctx.deleteTexture(t)
  // GL names come back: a new texture with the same name must bind again
  const t2 = ctx._create('texture', name)
  assert.deepEqual(calls(gl, () => ctx.bindTexture(ctx.TEXTURE_2D, t2)), ['bindTexture'])
  // the bound texture is read from the cache
  assert.deepEqual(calls(gl, () => assert.equal(ctx.getParameter(ctx.TEXTURE_BINDING_2D), t2)), [])
  // buffers, framebuffers and renderbuffers the same
  const b = ctx.createBuffer(); ctx.bindBuffer(ctx.ARRAY_BUFFER, b); const bn = b._name; ctx.deleteBuffer(b)
  assert.deepEqual(calls(gl, () => ctx.bindBuffer(ctx.ARRAY_BUFFER, ctx._create('buffer', bn))), ['bindBuffer'])
})

test('the element array buffer belongs to the VAO', () => {
  const { gl, ctx } = host()
  const e = ctx.createBuffer(), v1 = ctx.createVertexArray(), v2 = ctx.createVertexArray()
  ctx.bindVertexArray(v1); ctx.bindBuffer(ctx.ELEMENT_ARRAY_BUFFER, e)
  assert.deepEqual(calls(gl, () => ctx.bindBuffer(ctx.ELEMENT_ARRAY_BUFFER, e)), [])
  assert.deepEqual(calls(gl, () => { ctx.bindVertexArray(v2); ctx.bindBuffer(ctx.ELEMENT_ARRAY_BUFFER, e) }), ['bindVertexArray', 'bindBuffer'])
  assert.deepEqual(calls(gl, () => { ctx.bindVertexArray(v2) }), [])
})

test('stencil faces: the shared call and the separate ones keep both faces right', () => {
  const { gl, ctx } = host()
  assert.deepEqual(calls(gl, () => {
    ctx.stencilFunc(ctx.ALWAYS, 1, 0xFF); ctx.stencilFuncSeparate(ctx.FRONT, ctx.ALWAYS, 1, 0xFF); ctx.stencilFuncSeparate(ctx.FRONT_AND_BACK, ctx.ALWAYS, 1, 0xFF)
    ctx.stencilFuncSeparate(ctx.BACK, ctx.EQUAL, 1, 0xFF); ctx.stencilFunc(ctx.ALWAYS, 1, 0xFF)
    ctx.stencilOp(ctx.KEEP, ctx.KEEP, ctx.REPLACE); ctx.stencilOpSeparate(ctx.BACK, ctx.KEEP, ctx.KEEP, ctx.REPLACE)
    ctx.stencilMask(0xFF); ctx.stencilMaskSeparate(ctx.FRONT, 0xFF); ctx.stencilMaskSeparate(ctx.BACK, 0x0F)
  }), ['stencilFunc', 'stencilFuncSeparate', 'stencilFunc', 'stencilOp', 'stencilMask', 'stencilMaskSeparate'])
})

test('state changed behind JS is forgotten: frame starts, context switches, glqRestoreFb, context loss', () => {
  const { g, gl, ctx } = host()
  const fb = ctx.createFramebuffer()
  ctx.bindFramebuffer(ctx.FRAMEBUFFER, fb)
  assert.deepEqual(calls(gl, () => ctx.bindFramebuffer(ctx.FRAMEBUFFER, fb)), [])
  ctx.__hostXrFrameStart()   // the host bound FRAMEBUFFER 0 after the last XR frame
  assert.deepEqual(calls(gl, () => { ctx.bindFramebuffer(ctx.FRAMEBUFFER, null); ctx.bindFramebuffer(ctx.FRAMEBUFFER, fb) }), ['bindFramebuffer'], 'known 0: binding null is a no-op, fb is not')
  ctx.__hostBeginFlatFrame()  // a screenshot may have rebound them
  assert.deepEqual(calls(gl, () => ctx.bindFramebuffer(ctx.FRAMEBUFFER, fb)), ['bindFramebuffer'])
  // a second context: switch.js restores by calling the native directly, then the cache starts over
  ctx.enable(ctx.DEPTH_TEST)
  const sec = g.__hostCreateWebGLContext({ width: 8, height: 8 }, {})
  sec.getError(); ctx.getError()  // back to the primary: restore() ran
  assert.deepEqual(calls(gl, () => ctx.enable(ctx.DEPTH_TEST)), ['enable'], 'not trusted after a restore')
  // context loss
  ctx.enable(ctx.CULL_FACE); ctx._loseContext(); ctx._restoreContext()
  assert.deepEqual(calls(gl, () => ctx.enable(ctx.CULL_FACE)), ['enable'])
})

test('_reattachOpaque on the GL thread puts the cached framebuffer bindings back with glqRestoreFb', () => {
  const { gl, ctx } = host()
  gl.glqSaveFb = () => gl.calls.push(['glqSaveFb']); gl.glqRestoreFb = () => gl.calls.push(['glqRestoreFb'])
  const fb = ctx.createFramebuffer(), layer = ctx.createFramebuffer()
  let cur = 5
  const tex = ctx.canvas && { _opaque: true, _attachments: [], _lastName: -1, get _name() { return cur } }
  ctx.bindFramebuffer(ctx.FRAMEBUFFER, layer); ctx.framebufferTexture2D(ctx.FRAMEBUFFER, ctx.COLOR_ATTACHMENT0, ctx.TEXTURE_2D, tex, 0)
  ctx.bindFramebuffer(ctx.FRAMEBUFFER, fb)
  cur = 6; ctx._reattachOpaque(tex)
  assert.ok(gl.calls.some((c) => c[0] === 'glqRestoreFb'))
  assert.deepEqual(calls(gl, () => ctx.bindFramebuffer(ctx.FRAMEBUFFER, fb)), [], 'fb is what the GL thread restored')
  assert.deepEqual(calls(gl, () => ctx.bindFramebuffer(ctx.FRAMEBUFFER, layer)), ['bindFramebuffer'])
})

test('OES_draw_buffers_indexed forgets the global blend state; host.json gl.stateCache false turns the cache off', () => {
  const { gl, ctx } = host()
  ctx.enable(ctx.BLEND); ctx.blendFunc(ctx.ONE, ctx.ONE)
  const ext = ctx.getExtension('OES_draw_buffers_indexed')
  if (ext) {
    ext.enableiOES(ctx.BLEND, 1); ext.blendFunciOES(1, ctx.ZERO, ctx.ONE)
    assert.deepEqual(calls(gl, () => { ctx.enable(ctx.BLEND); ctx.blendFunc(ctx.ONE, ctx.ONE) }), ['enable', 'blendFunc'])
  }
  const off = host({ gl: { stateCache: false } })
  assert.deepEqual(calls(off.gl, () => { off.ctx.enable(off.ctx.BLEND); off.ctx.enable(off.ctx.BLEND) }), ['enable', 'enable'])
})
