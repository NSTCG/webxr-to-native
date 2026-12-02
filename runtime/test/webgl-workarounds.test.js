// Adreno API workarounds on the JS side (WP-28c; from @iwer/native's web/webgl/, our code). The C++ ones
// (blitFramebuffer's draw buffers without an image, the renderbuffer re-attached after reallocation) need a driver
// and are checked on the device.
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { fakeGL, last } from './webgl-fake-gl.js'
import { install } from '../src/webgl/index.js'
import { GL } from '../src/webgl/constants.gen.js'

function host(answers) {
  const gl = fakeGL({ answers })
  const g = { __native: fakeNative({ gl }), console: { warn() {} } }
  install(g)
  const ctx = g.__hostCreateWebGLContext({ width: 64, height: 64, dispatchEvent() {} }, {})
  return { gl, ctx }
}

test('the context starts with sampleCoverage(1, false)', () => {
  const { gl } = host()
  assert.deepEqual(gl.calls.find((c) => c[0] === 'sampleCoverage'), ['sampleCoverage', 1, false])
})

test('uniform-buffer ranges reach the driver as whole vec4s; other targets and whole sizes as asked', () => {
  const { gl, ctx } = host()
  const b = ctx.createBuffer()
  ctx.bindBufferRange(ctx.UNIFORM_BUFFER, 0, b, 256, 100)
  assert.deepEqual(last(gl, 'bindBufferRange'), ['bindBufferRange', GL.UNIFORM_BUFFER, 0, b._name, 256, 112])
  ctx.bindBufferRange(ctx.UNIFORM_BUFFER, 1, b, 0, 64)
  assert.deepEqual(last(gl, 'bindBufferRange'), ['bindBufferRange', GL.UNIFORM_BUFFER, 1, b._name, 0, 64])
  ctx.bindBufferRange(ctx.TRANSFORM_FEEDBACK_BUFFER, 0, b, 0, 100)
  assert.equal(last(gl, 'bindBufferRange')[5], 100)
  ctx.bindBufferRange(ctx.UNIFORM_BUFFER, 2, b, 0, 0)
  assert.equal(last(gl, 'bindBufferRange')[5], 0, 'an invalid size stays invalid (GL raises INVALID_VALUE)')
})

test('deleting an active query ends it first; an ended one is just deleted', () => {
  const { gl, ctx } = host()
  const q = ctx.createQuery()
  ctx.beginQuery(ctx.ANY_SAMPLES_PASSED, q)
  gl.calls.length = 0
  ctx.deleteQuery(q)
  assert.deepEqual(gl.calls.map((c) => c[0]), ['endQuery', 'deleteQuery'])
  assert.equal(gl.calls[0][1], GL.ANY_SAMPLES_PASSED)
  const r = ctx.createQuery()
  ctx.beginQuery(ctx.ANY_SAMPLES_PASSED, r); ctx.endQuery(ctx.ANY_SAMPLES_PASSED)
  gl.calls.length = 0
  ctx.deleteQuery(r)
  assert.deepEqual(gl.calls.map((c) => c[0]), ['deleteQuery'])
})

test('MAX_VIEWS_OVR is at most 4', () => {
  assert.equal(host({ params: { 0x9631: 6 } }).ctx.getParameter(0x9631), 4)
  assert.equal(host({ params: { 0x9631: 2 } }).ctx.getParameter(0x9631), 2)
})
