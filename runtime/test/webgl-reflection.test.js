// Program reflection answered in JS (WP-28c, runtime/src/webgl/reflection.js): one programInfo record per link,
// every reflection query answered from it without a native call, the attached shaders' status and log riding
// along, and KHR_parallel_shader_compile's COMPLETION_STATUS_KHR without a wait.
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { fakeGL, last, count } from './webgl-fake-gl.js'
import { install } from '../src/webgl/index.js'
import { GL } from '../src/webgl/constants.gen.js'
import { decodeProgram, uniformLocation } from '../src/webgl/reflection.js'

// A record in the layout webgl_bind.cpp recordToJs writes.
function record({ linked = 1, log = '', tfMode = GL.SEPARATE_ATTRIBS, attribs = [], uniforms = [], blocks = [], varyings = [], shaders = [] }) {
  const out = [linked, log, tfMode, attribs.length, uniforms.length, blocks.length, varyings.length, shaders.length]
  for (const a of attribs) out.push(a.name, a.type, a.size, a.loc)
  for (const u of uniforms) out.push(u.name, u.type, u.size, u.block ?? -1, u.offset ?? -1, u.aStride ?? -1, u.mStride ?? -1, u.rowMajor ?? 0, u.locs.length, ...u.locs)
  for (const b of blocks) out.push(b.name, b.binding, b.dataSize, b.refV, b.refF, b.indices.length, ...b.indices)
  for (const v of varyings) out.push(v.name, v.type, v.size)
  for (const s of shaders) out.push(s.name, s.ok, s.log)
  return out
}

const PROG = {
  log: 'program log',
  attribs: [{ name: 'webgl_DrawID', type: GL.INT, size: 1, loc: 31 }, { name: 'position', type: GL.FLOAT_VEC3, size: 1, loc: 0 }, { name: 'uv', type: GL.FLOAT_VEC2, size: 1, loc: 1 }],
  uniforms: [
    { name: 'modelMatrix', type: GL.FLOAT_MAT4, size: 1, locs: [0] },
    { name: 'webgl_gl_DrawID', type: GL.INT, size: 1, locs: [9] },
    { name: 'bones[0]', type: GL.FLOAT_VEC4, size: 4, locs: [10, 11, 13, 14] },   // not consecutive: each element's own
    { name: 'lights[1].color', type: GL.FLOAT_VEC3, size: 1, locs: [20] },
    { name: 'Camera.view', type: GL.FLOAT_MAT4, size: 1, block: 0, offset: 0, aStride: 0, mStride: 16, rowMajor: 0, locs: [] },
    { name: 'Camera.proj', type: GL.FLOAT_MAT4, size: 1, block: 0, offset: 64, aStride: 0, mStride: 16, rowMajor: 1, locs: [] },
  ],
  blocks: [{ name: 'Camera', binding: 0, dataSize: 128, refV: 1, refF: 0, indices: [4, 5] }],
  varyings: [{ name: 'vOut', type: GL.FLOAT_VEC4, size: 1 }],
}

function host(rec = PROG) {
  const gl = fakeGL()
  let tickets = 0, done = 0
  gl.reflectProgram = (p) => { gl.calls.push(['reflectProgram', p]); return ++tickets }
  gl.programReady = (t) => { gl.calls.push(['programReady', t]); return t <= done }
  gl.programInfo = (p, t) => { gl.calls.push(['programInfo', p, t]); done = Math.max(done, t); return record({ ...rec, shaders: (rec.shaders || []).concat(gl.attachedFor(p)) }) }
  gl.reflectDrop = (p) => { gl.calls.push(['reflectDrop', p]) }
  gl.shaderInfo = (s) => { gl.calls.push(['shaderInfo', s]); return [1, 'recompiled log ' + s] }
  gl.attachedFor = () => []
  const g = { __native: fakeNative({ gl }), console: { warn() {} } }
  install(g)
  const ctx = g.__hostCreateWebGLContext({ width: 64, height: 64, dispatchEvent() {} }, {})
  return { gl, ctx, finish: (t) => { done = t } }
}
function linked(ctx, gl) {
  const vs = ctx.createShader(ctx.VERTEX_SHADER), fs = ctx.createShader(ctx.FRAGMENT_SHADER)
  ctx.shaderSource(vs, 'void main(){}'); ctx.shaderSource(fs, 'void main(){}'); ctx.compileShader(vs); ctx.compileShader(fs)
  gl.attachedFor = () => [{ name: vs._name, ok: 1, log: 'vs log' }, { name: fs._name, ok: 0, log: 'fs: error' }]
  const p = ctx.createProgram(); ctx.attachShader(p, vs); ctx.attachShader(p, fs); ctx.linkProgram(p)
  return { p, vs, fs }
}
// Native calls made by fn (the fake records every one).
function calls(gl, fn) { const n = gl.calls.length; fn(); return gl.calls.slice(n).map((c) => c[0]) }

test('decodeProgram / uniformLocation: WebGL\'s name rules over the record', () => {
  const r = decodeProgram(record(PROG))
  assert.equal(r.linked, true); assert.equal(r.log, 'program log')
  assert.deepEqual(r.attribs.map((a) => a.name), ['position', 'uv'], 'webgl_ attributes hidden')
  assert.deepEqual(r.uniforms.map((u) => u.name), ['modelMatrix', 'bones[0]', 'lights[1].color', 'Camera.view', 'Camera.proj'])
  assert.equal(r.drawIdLoc, 9)
  assert.deepEqual(r.blocks[0].indices, [3, 4], 'block member indices follow the hidden uniform out')
  assert.equal(uniformLocation(r, 'modelMatrix'), 0)
  assert.equal(uniformLocation(r, 'bones'), 10); assert.equal(uniformLocation(r, 'bones[0]'), 10)
  assert.equal(uniformLocation(r, 'bones[2]'), 13); assert.equal(uniformLocation(r, 'bones[3]'), 14)
  assert.equal(uniformLocation(r, 'bones[4]'), -1, 'past the end'); assert.equal(uniformLocation(r, 'bones[02]'), -1, 'a leading zero')
  assert.equal(uniformLocation(r, 'bones[ 1]'), -1); assert.equal(uniformLocation(r, 'modelMatrix[0]'), -1, 'not an array')
  assert.equal(uniformLocation(r, 'lights[1].color'), 20); assert.equal(uniformLocation(r, 'lights[0].color'), -1)
  assert.equal(uniformLocation(r, 'Camera.view'), -1, 'block members have no location')
})

test('linkProgram asks for the record behind the link; every reflection query then answers from it', () => {
  const { gl, ctx } = host()
  const { p, vs, fs } = linked(ctx, gl)
  assert.deepEqual(gl.calls.slice(-2), [['linkProgram', p._name], ['reflectProgram', p._name]], 'link, then the record request: no query at link time')
  // three's order: program log, shader logs, LINK_STATUS, then the uniform and attribute walk
  assert.deepEqual(calls(gl, () => ctx.getProgramInfoLog(p)), ['programInfo'], 'one native call for the lot')
  assert.deepEqual(last(gl, 'programInfo'), ['programInfo', p._name, 1], 'with the ticket of the link')
  const answered = calls(gl, () => {
    assert.equal(ctx.getShaderInfoLog(vs), 'vs log'); assert.equal(ctx.getShaderInfoLog(fs), 'fs: error')
    assert.equal(ctx.getShaderParameter(vs, ctx.COMPILE_STATUS), true); assert.equal(ctx.getShaderParameter(fs, ctx.COMPILE_STATUS), false)
    assert.equal(ctx.getShaderParameter(vs, ctx.SHADER_TYPE), ctx.VERTEX_SHADER)
    assert.equal(ctx.getProgramParameter(p, ctx.LINK_STATUS), true)
    assert.equal(ctx.getProgramParameter(p, ctx.ACTIVE_UNIFORMS), 5)
    assert.equal(ctx.getProgramParameter(p, ctx.ACTIVE_ATTRIBUTES), 2)
    assert.equal(ctx.getProgramParameter(p, ctx.ACTIVE_UNIFORM_BLOCKS), 1)
    assert.equal(ctx.getProgramParameter(p, ctx.TRANSFORM_FEEDBACK_VARYINGS), 1)
    assert.equal(ctx.getProgramParameter(p, ctx.TRANSFORM_FEEDBACK_BUFFER_MODE), ctx.SEPARATE_ATTRIBS)
    assert.equal(ctx.getProgramParameter(p, 0x91B1), true, 'COMPLETION_STATUS_KHR: the record is there')
    const u = ctx.getActiveUniform(p, 1); assert.equal(u.name, 'bones[0]'); assert.equal(u.size, 4); assert.equal(u.type, GL.FLOAT_VEC4)
    assert.equal(ctx.getUniformLocation(p, 'bones[3]')._loc, 14)
    assert.equal(ctx.getUniformLocation(p, 'bones[3]')._program, p)
    assert.equal(ctx.getUniformLocation(p, 'webgl_gl_DrawID'), null)
    assert.equal(ctx.getUniformLocation(p, 'nope'), null)
    assert.equal(ctx.getActiveAttrib(p, 0).name, 'position'); assert.equal(ctx.getAttribLocation(p, 'uv'), 1)
    assert.equal(ctx.getAttribLocation(p, 'webgl_DrawID'), -1); assert.equal(ctx.getAttribLocation(p, 'nope'), -1)
    assert.equal(ctx.getUniformBlockIndex(p, 'Camera'), 0); assert.equal(ctx.getUniformBlockIndex(p, 'Nope'), 0xFFFFFFFF)
    assert.equal(ctx.getActiveUniformBlockName(p, 0), 'Camera')
    assert.equal(ctx.getActiveUniformBlockParameter(p, 0, ctx.UNIFORM_BLOCK_DATA_SIZE), 128)
    assert.deepEqual(Array.from(ctx.getActiveUniformBlockParameter(p, 0, ctx.UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES)), [3, 4])
    assert.ok(ctx.getActiveUniformBlockParameter(p, 0, ctx.UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES) instanceof Uint32Array)
    assert.equal(ctx.getActiveUniformBlockParameter(p, 0, ctx.UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER), true)
    assert.equal(ctx.getActiveUniformBlockParameter(p, 0, ctx.UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER), false)
    assert.deepEqual(ctx.getUniformIndices(p, ['Camera.proj', 'bones', 'bones[0]', 'x']), [4, 1, 1, 0xFFFFFFFF])
    assert.deepEqual(ctx.getActiveUniforms(p, [3, 4], ctx.UNIFORM_OFFSET), [0, 64])
    assert.deepEqual(ctx.getActiveUniforms(p, [3, 4], ctx.UNIFORM_IS_ROW_MAJOR), [false, true])
    assert.deepEqual(ctx.getActiveUniforms(p, [0, 3], ctx.UNIFORM_BLOCK_INDEX), [-1, 0])
    assert.equal(ctx.getTransformFeedbackVarying(p, 0).name, 'vOut')
    assert.equal(ctx.getProgramInfoLog(p), 'program log')
  })
  assert.deepEqual(answered, [], 'no native call: ' + answered.join(', '))
})

test('reflection errors: out of range is INVALID_VALUE and null, raised on the JS side', () => {
  const { gl, ctx } = host()
  const { p } = linked(ctx, gl)
  assert.equal(ctx.getActiveUniform(p, 5), null); assert.equal(ctx.getError(), GL.INVALID_VALUE)
  assert.equal(ctx.getActiveAttrib(p, -1), null); assert.equal(ctx.getError(), GL.INVALID_VALUE)
  assert.equal(ctx.getActiveUniforms(p, [0, 9], ctx.UNIFORM_TYPE), null); assert.equal(ctx.getError(), GL.INVALID_VALUE)
  assert.equal(ctx.getActiveUniforms(p, [0], ctx.UNIFORM_NAME_LENGTH), null); assert.equal(ctx.getError(), GL.INVALID_ENUM)
  assert.equal(ctx.getActiveUniformBlockName(p, 1), null); assert.equal(ctx.getError(), GL.INVALID_VALUE)
  assert.equal(ctx.getError(), GL.NO_ERROR)
})

test('relink, recompile, block bindings and delete keep the record truthful', () => {
  const { gl, ctx } = host()
  const { p, vs } = linked(ctx, gl)
  ctx.uniformBlockBinding(p, 0, 3)   // before the record was read: applied to it
  assert.equal(ctx.getActiveUniformBlockParameter(p, 0, ctx.UNIFORM_BLOCK_BINDING), 3)
  ctx.uniformBlockBinding(p, 0, 5)
  assert.equal(ctx.getActiveUniformBlockParameter(p, 0, ctx.UNIFORM_BLOCK_BINDING), 5)
  // a recompile drops the shader's status: the next query asks once (shaderInfo), the one after does not
  ctx.compileShader(vs)
  assert.deepEqual(calls(gl, () => { ctx.getShaderInfoLog(vs); ctx.getShaderParameter(vs, ctx.COMPILE_STATUS) }), ['shaderInfo'])
  assert.equal(ctx.getShaderInfoLog(vs), 'recompiled log ' + vs._name)
  // a relink asks for a new record
  ctx.linkProgram(p)
  assert.equal(last(gl, 'reflectProgram')[1], p._name)
  assert.deepEqual(calls(gl, () => { ctx.getProgramParameter(p, ctx.LINK_STATUS); ctx.getProgramParameter(p, ctx.ACTIVE_UNIFORMS) }), ['programInfo'])
  assert.equal(last(gl, 'programInfo')[2], 2, 'the new ticket')
  assert.equal(ctx.getActiveUniformBlockParameter(p, 0, ctx.UNIFORM_BLOCK_BINDING), 0, 'a link resets block bindings')
  // a program deleted before anyone read its record drops it
  const q = linked(ctx, gl).p, name = q._name
  ctx.deleteProgram(q)
  assert.deepEqual(gl.calls.slice(-2), [['reflectDrop', name], ['deleteProgram', name]])
  assert.equal(ctx.getProgramParameter(q, ctx.LINK_STATUS), false, 'a deleted program goes to GL (name 0)')
  // validateProgram makes the info log GL's again
  ctx.validateProgram(p)
  assert.deepEqual(calls(gl, () => ctx.getProgramInfoLog(p)), ['getProgramInfoLog'])
})

test('KHR_parallel_shader_compile: COMPLETION_STATUS_KHR polls the GL thread without waiting for it', () => {
  const { gl, ctx, finish } = host()
  const { p } = linked(ctx, gl)
  finish(0)
  assert.deepEqual(calls(gl, () => assert.equal(ctx.getProgramParameter(p, 0x91B1), false)), ['programReady'], 'not linked yet: no programInfo, no wait')
  finish(1)
  assert.equal(ctx.getProgramParameter(p, 0x91B1), true)
  assert.equal(count(gl, 'programInfo'), 0)
  ctx.getProgramParameter(p, ctx.LINK_STATUS)
  assert.deepEqual(calls(gl, () => assert.equal(ctx.getProgramParameter(p, 0x91B1), true)), [], 'with the record: no call at all')
  // a program never linked still asks GL
  const fresh = ctx.createProgram()
  assert.deepEqual(calls(gl, () => ctx.getProgramParameter(fresh, ctx.LINK_STATUS)), ['getProgramParameter'])
})

test('without programInfo (an older native) the record is composed from the per-query natives', () => {
  const gl = fakeGL({ answers: { programParams: { [GL.LINK_STATUS]: 1, [GL.ACTIVE_UNIFORMS]: 1, [GL.ACTIVE_ATTRIBUTES]: 1 }, uniformLocations: { modelViewMatrix: 4 } } })
  const g = { __native: fakeNative({ gl }), console: { warn() {} } }
  install(g)
  const ctx = g.__hostCreateWebGLContext({ width: 64, height: 64, dispatchEvent() {} }, {})
  const p = ctx.createProgram(); ctx.linkProgram(p)
  assert.equal(ctx.getActiveUniform(p, 0).name, 'modelViewMatrix')
  assert.equal(ctx.getUniformLocation(p, 'modelViewMatrix')._loc, 4)
  assert.equal(ctx.getActiveAttrib(p, 0).name, 'position')
  const n = gl.calls.length
  ctx.getActiveUniform(p, 0); ctx.getUniformLocation(p, 'modelViewMatrix'); ctx.getProgramParameter(p, ctx.LINK_STATUS)
  assert.equal(gl.calls.length, n, 'then answered from the record')
})
