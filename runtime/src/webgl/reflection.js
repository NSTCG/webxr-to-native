// Program reflection answered in JS (WP-28c). After a link the native side collects everything WebGL can ask about
// the program in one record (host/gl/webgl_bind.cpp, programInfo / collectProgram: one native call, and with the GL
// thread on at most one wait, where every getActiveUniform / getUniformLocation / ... used to be one each). This
// module decodes that record and resolves names the way WebGL and GLES do: "a", "a[0]" and "a[3]" for arrays of
// basic types, struct members by their full name ("s.f", "s[1].f"), block members by name only through
// getUniformIndices (they have no location). Names starting with "webgl_" are the runtime's own (the gl_DrawID
// emulation, shader-rewrite.js): hidden from every list, as a browser hides ANGLE's.
// The design follows @iwer/native's web/webgl/reflection.ts (MIT, Meta); the code and the record layout are ours.

export const INVALID_INDEX = 0xFFFFFFFF
const HIDDEN = 'webgl_'
const DRAW_ID_UNIFORM = 'webgl_gl_DrawID'

// The flat record (layout in webgl_bind.cpp recordToJs) → { linked, log, tfMode, attribs, uniforms, blocks,
// varyings, shaders, drawIdLoc } plus the name tables. Uniform and attribute indices are the page's (hidden
// entries removed); a block's `indices` are mapped the same way.
export function decodeProgram(raw) {
  let k = 0
  const next = () => raw[k++]
  const rec = {
    linked: next() !== 0, log: String(next() ?? ''), tfMode: next() | 0,
    attribs: [], uniforms: [], blocks: [], varyings: [], shaders: [],
    attribByName: new Map(), uniformByName: new Map(), uniformIndexByName: new Map(), blockByName: new Map(), drawIdLoc: -1,
  }
  const nA = next() | 0, nU = next() | 0, nB = next() | 0, nV = next() | 0, nS = next() | 0
  for (let i = 0; i < nA; i++) {
    const a = { name: String(next()), type: next() >>> 0, size: next() | 0, loc: next() | 0 }
    if (a.name.startsWith(HIDDEN)) continue
    rec.attribs.push(a); rec.attribByName.set(a.name, a)
  }
  const glToJs = []
  for (let i = 0; i < nU; i++) {
    const u = { name: String(next()), type: next() >>> 0, size: next() | 0, block: next() | 0, offset: next() | 0, aStride: next() | 0, mStride: next() | 0, rowMajor: next() !== 0, locs: null, base: '', isArray: false }
    const nl = next() | 0
    const locs = new Array(nl); for (let j = 0; j < nl; j++) locs[j] = next() | 0
    u.locs = locs
    glToJs.push(-1)
    if (u.name === DRAW_ID_UNIFORM) { rec.drawIdLoc = nl ? locs[0] : -1; continue }
    if (u.name.startsWith(HIDDEN)) continue
    u.isArray = u.name.endsWith('[0]')
    u.base = u.isArray ? u.name.slice(0, -3) : u.name
    const index = rec.uniforms.length
    glToJs[i] = index
    rec.uniforms.push(u)
    if (!rec.uniformIndexByName.has(u.name)) rec.uniformIndexByName.set(u.name, index)
    if (u.isArray && !rec.uniformIndexByName.has(u.base)) rec.uniformIndexByName.set(u.base, index)
    if (u.block < 0) { rec.uniformByName.set(u.name, index); if (u.isArray) rec.uniformByName.set(u.base, index) }
  }
  for (let i = 0; i < nB; i++) {
    const b = { name: String(next()), binding: next() | 0, dataSize: next() | 0, refV: next() !== 0, refF: next() !== 0, indices: [] }
    const ni = next() | 0
    for (let j = 0; j < ni; j++) { const g = next() | 0, js = glToJs[g]; if (js !== undefined && js >= 0) b.indices.push(js) }
    rec.blockByName.set(b.name, rec.blocks.length)
    rec.blocks.push(b)
  }
  for (let i = 0; i < nV; i++) rec.varyings.push({ name: String(next()), type: next() >>> 0, size: next() | 0 })
  for (let i = 0; i < nS; i++) rec.shaders.push({ name: next() >>> 0, ok: next() !== 0, log: String(next() ?? '') })
  return rec
}

// The location getUniformLocation(name) answers: -1 when the name is no active uniform of the default block, or an
// element past the array's end. "a[03]" (a leading zero) and "a[ 1]" match nothing, as in GL.
export function uniformLocation(rec, name) {
  const hit = rec.uniformByName.get(name)
  if (hit !== undefined) { const l = rec.uniforms[hit].locs; return l.length ? l[0] : -1 }
  const m = /^(.*)\[(0|[1-9][0-9]*)\]$/.exec(name)
  if (!m) return -1
  const i = rec.uniformByName.get(m[1])
  if (i === undefined) return -1
  const u = rec.uniforms[i], e = Number(m[2])
  if (!u.isArray || e >= u.size) return -1
  const l = u.locs[e]
  return l === undefined ? -1 : l
}

// The same record built from the per-query natives, for a native object without programInfo (the test fakes, a host
// that predates it). Never used on a host that has it.
export function programInfoFromCalls(N, p) {
  const out = []
  const linked = N.getProgramParameter(p, 0x8B82 /* LINK_STATUS */) ? 1 : 0
  out.push(linked, String(N.getProgramInfoLog(p) ?? ''), linked ? N.getProgramParameter(p, 0x8C7F /* TRANSFORM_FEEDBACK_BUFFER_MODE */) | 0 : 0)
  const attribs = [], uniforms = [], blocks = [], varyings = [], shaders = []
  let nA = 0, nU = 0, nB = 0, nV = 0, nS = 0
  if (linked) {
    const na = N.getProgramParameter(p, 0x8B89 /* ACTIVE_ATTRIBUTES */) | 0
    for (let i = 0; i < na; i++) { const r = N.getActiveAttrib(p, i); if (!r) continue; attribs.push(r.name, r.type, r.size, N.getAttribLocation(p, r.name) | 0); nA++ }
    const nu = N.getProgramParameter(p, 0x8B86 /* ACTIVE_UNIFORMS */) | 0
    const idx = []; for (let i = 0; i < nu; i++) idx.push(i)
    const col = (pname, dflt) => { const v = nu && typeof N.getActiveUniforms === 'function' ? N.getActiveUniforms(p, idx, pname) : null; return Array.isArray(v) || ArrayBuffer.isView(v) ? v : idx.map(() => dflt) }
    const blk = col(0x8A3A, -1), off = col(0x8A3B, -1), as = col(0x8A3C, -1), ms = col(0x8A3D, -1), rm = col(0x8A3E, 0)
    for (let i = 0; i < nu; i++) {
      const r = N.getActiveUniform(p, i); if (!r) continue
      const b = blk[i] | 0, locs = []
      if (b < 0) {
        locs.push(N.getUniformLocation(p, r.name) | 0)
        if (r.name.endsWith('[0]')) for (let e = 1; e < r.size; e++) locs.push(N.getUniformLocation(p, r.name.slice(0, -3) + '[' + e + ']') | 0)
      }
      uniforms.push(r.name, r.type, r.size, b, off[i] | 0, as[i] | 0, ms[i] | 0, rm[i] ? 1 : 0, locs.length, ...locs); nU++
    }
    const nb = N.getProgramParameter(p, 0x8A36 /* ACTIVE_UNIFORM_BLOCKS */) | 0
    for (let i = 0; i < nb; i++) {
      const q = (pname) => N.getActiveUniformBlockParameter(p, i, pname)
      const ind = Array.from(q(0x8A43) || [])
      blocks.push(String(N.getActiveUniformBlockName(p, i) ?? ''), q(0x8A3F) | 0, q(0x8A40) | 0, q(0x8A44) ? 1 : 0, q(0x8A46) ? 1 : 0, ind.length, ...ind); nB++
    }
    const nv = N.getProgramParameter(p, 0x8C83 /* TRANSFORM_FEEDBACK_VARYINGS */) | 0
    for (let i = 0; i < nv; i++) { const r = N.getTransformFeedbackVarying(p, i); if (r) { varyings.push(r.name, r.type, r.size); nV++ } }
  }
  const sh = typeof N.getAttachedShaders === 'function' ? N.getAttachedShaders(p) || [] : []
  for (const s of sh) { shaders.push(s, N.getShaderParameter(s, 0x8B81 /* COMPILE_STATUS */) ? 1 : 0, String(N.getShaderInfoLog(s) ?? '')); nS++ }
  out.push(nA, nU, nB, nV, nS, ...attribs, ...uniforms, ...blocks, ...varyings, ...shaders)
  return out
}
