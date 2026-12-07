// Redundant-state cache (WP-28c): binds, enables and fixed-function state that would not change anything never
// reach the native (and with the GL thread on, never take room in the ring or time on the GL thread). It sits in
// the native holder chain the generated methods call through (methods.gen.js setNative):
//   N → CACHED → NX → (QUEUED →) __native.gl
// so the page's calls, context.js's own N.x calls and extensions.js all pass it. CACHED's methods compare against
// the last value set (V, NaN = unknown, so nothing equals it) and call NX.x when it differs; every method it does
// not define falls through to NX by prototype. Values arrive WebIDL-converted (the generated pass-throughs convert
// them), so a compare is exact. No allocation on any path.
//
// The cache is only true while every change of this state goes through it. What changes it behind JS invalidates:
// - switch.js restore() (several WebGL contexts over the one GL) calls the native directly: index.js resets after it.
// - a flat frame's screenshot binds READ_FRAMEBUFFER 0: __hostBeginFlatFrame forgets both framebuffer bindings. (The
//   host unbinds for every XR submit too, but binds the page's framebuffers again as soon as it returns: host.cpp
//   submitKeepingPageFb, so XR frames keep them, and so does the time between them.)
// - glqSaveFb / glqRestoreFb (context.js _reattachOpaque) put the bindings back on the GL thread: the cached ones are
//   put back with them (fbCacheGet / fbCacheSet).
// - context loss and restore: everything forgotten.
// - the indexed draw-buffer calls (OES_draw_buffers_indexed) change BLEND, the blend function / equation and the
//   colour mask per buffer: those slots are forgotten.
// The host's other GL (clearFrame, clearDrawingBuffer, the touch controls, the multi-draw id buffer, the acquired
// image's invalidation) saves and restores what it touches. Uniform values are not cached: they are per program
// and location, a compare costs about what the GL thread's encoder does, and three already skips unchanged ones.
// A call GL would reject (a bad enum, a texture of another target) is recorded as if it had been applied; the state
// stays right (a later call with GL's real value differs from the record), only the repeat's error is not raised.

const UNKNOWN = NaN
// Slots of V.
const B_ARRAY = 0, B_ELEMENT = 1, B_COPY_READ = 2, B_COPY_WRITE = 3, B_PACK = 4, B_UNPACK = 5, B_UNIFORM = 6
const ACTIVE = 7, PROGRAM = 8, VAO = 9, DRAW_FB = 10, READ_FB = 11, RB = 12
const CAP0 = 13                       // 11 caps
const VIEWPORT = 24, SCISSOR = 28     // 4 each
const BLEND_FN = 32, BLEND_EQ = 36    // 4, 2
const DEPTH_FUNC = 38, DEPTH_MASK = 39, COLOR_MASK = 40, CULL = 44, FRONT = 45
const CLEAR_COLOR = 46, CLEAR_DEPTH = 50, CLEAR_STENCIL = 51
const ST_FRONT = 52, ST_BACK = 59     // func, ref, mask, writemask, fail, zfail, zpass
const TEX0 = 66, UNITS = 32           // [unit * 4 + 2D | CUBE | 3D | 2D_ARRAY]
const SLOTS = TEX0 + UNITS * 4
const V = new Float64Array(SLOTS).fill(UNKNOWN)

// Counters shared with the host's stats (__native.gl.counters, a Uint32Array view; a local one without it):
// [0] calls skipped.
let C = new Uint32Array(4)
export function cacheCounters() { return C }

export function cacheReset() { V.fill(UNKNOWN) }
// The framebuffer bindings as cached ([draw, read], NaN unknown), and putting them back (glqRestoreFb).
export function fbCacheGet(out) { out[0] = V[DRAW_FB]; out[1] = V[READ_FB]; return out }
export function fbCacheSet(d, r) { V[DRAW_FB] = d; V[READ_FB] = r }

function bufSlot(t) {
  switch (t) {
    case 0x8892: return B_ARRAY; case 0x8893: return B_ELEMENT; case 0x8F36: return B_COPY_READ; case 0x8F37: return B_COPY_WRITE
    case 0x88EB: return B_PACK; case 0x88EC: return B_UNPACK; case 0x8A11: return B_UNIFORM
  }
  return -1
}
function capSlot(c) {
  switch (c) {
    case 0x0BE2: return CAP0; case 0x0B44: return CAP0 + 1; case 0x0B71: return CAP0 + 2; case 0x0BD0: return CAP0 + 3   // BLEND CULL_FACE DEPTH_TEST DITHER
    case 0x8037: return CAP0 + 4; case 0x809E: return CAP0 + 5; case 0x80A0: return CAP0 + 6; case 0x0C11: return CAP0 + 7  // POLYGON_OFFSET_FILL SAMPLE_ALPHA_TO_COVERAGE SAMPLE_COVERAGE SCISSOR_TEST
    case 0x0B90: return CAP0 + 8; case 0x8C89: return CAP0 + 9; case 0x8DB9: return CAP0 + 10   // STENCIL_TEST RASTERIZER_DISCARD FRAMEBUFFER_SRGB_EXT
  }
  return -1
}
function texIdx(t) { return t === 0x0DE1 ? 0 : t === 0x8513 ? 1 : t === 0x806F ? 2 : t === 0x8C1A ? 3 : -1 }
// The bound-texture slot for target on the active unit, -1 when the unit is unknown or out of range.
function texSlot(target) {
  const i = texIdx(target), a = V[ACTIVE] - 0x84C0
  return i >= 0 && a >= 0 && a < UNITS ? TEX0 + a * 4 + i : -1
}
const same4 = (k, a, b, c, d) => V[k] === a && V[k + 1] === b && V[k + 2] === c && V[k + 3] === d
const set4 = (k, a, b, c, d) => { V[k] = a; V[k + 1] = b; V[k + 2] = c; V[k + 3] = d }
function stencilFace(face) { return face === 0x0404 ? 1 : face === 0x0405 ? 2 : face === 0x0408 ? 3 : 0 }   // FRONT BACK FRONT_AND_BACK
function forget(k, n) { for (let i = 0; i < n; i++) V[k + i] = UNKNOWN }

// The next holder in the chain (setNative points its prototype at QUEUED or the native object): a const object,
// so `NX.x` folds to a constant in optimized code as `N.x` does.
export const NX = {}
const EXT = ['enableiOES', 'disableiOES', 'blendEquationiOES', 'blendEquationSeparateiOES', 'blendFunciOES', 'blendFuncSeparateiOES', 'colorMaskiOES']

export const CACHED = {
  bindBuffer(t, b) { const k = bufSlot(t); if (k >= 0) { if (V[k] === b) { C[0]++; return } V[k] = b } NX.bindBuffer(t, b) },
  // bindBufferBase/Range also set the generic binding.
  bindBufferBase(t, i, b) { if (t === 0x8A11) V[B_UNIFORM] = b; NX.bindBufferBase(t, i, b) },
  bindBufferRange(t, i, b, o, s) { if (t === 0x8A11) V[B_UNIFORM] = b; NX.bindBufferRange(t, i, b, o, s) },
  deleteBuffer(b) { for (let k = B_ARRAY; k <= B_UNIFORM; k++) if (V[k] === b) V[k] = 0; NX.deleteBuffer(b) },
  activeTexture(t) { if (V[ACTIVE] === t) { C[0]++; return } V[ACTIVE] = t; NX.activeTexture(t) },
  bindTexture(target, tex) {
    const k = texSlot(target)
    if (k >= 0) { if (V[k] === tex) { C[0]++; return } V[k] = tex }
    NX.bindTexture(target, tex)
  },
  // GL unbinds a deleted texture from every unit of the current context.
  deleteTexture(t) { for (let k = TEX0; k < SLOTS; k++) if (V[k] === t) V[k] = 0; NX.deleteTexture(t) },
  useProgram(p) { if (V[PROGRAM] === p) { C[0]++; return } V[PROGRAM] = p; NX.useProgram(p) },
  // The ELEMENT_ARRAY_BUFFER binding belongs to the VAO.
  bindVertexArray(v) { if (V[VAO] === v) { C[0]++; return } V[VAO] = v; V[B_ELEMENT] = UNKNOWN; NX.bindVertexArray(v) },
  deleteVertexArray(v) { if (V[VAO] === v) { V[VAO] = 0; V[B_ELEMENT] = UNKNOWN } NX.deleteVertexArray(v) },
  bindFramebuffer(t, f) {
    if (t === 0x8D40) { if (V[DRAW_FB] === f && V[READ_FB] === f) { C[0]++; return } V[DRAW_FB] = f; V[READ_FB] = f }
    else if (t === 0x8CA9) { if (V[DRAW_FB] === f) { C[0]++; return } V[DRAW_FB] = f }
    else if (t === 0x8CA8) { if (V[READ_FB] === f) { C[0]++; return } V[READ_FB] = f }
    NX.bindFramebuffer(t, f)
  },
  deleteFramebuffer(f) { if (V[DRAW_FB] === f) V[DRAW_FB] = 0; if (V[READ_FB] === f) V[READ_FB] = 0; NX.deleteFramebuffer(f) },
  bindRenderbuffer(t, r) { if (t === 0x8D41) { if (V[RB] === r) { C[0]++; return } V[RB] = r } NX.bindRenderbuffer(t, r) },
  deleteRenderbuffer(r) { if (V[RB] === r) V[RB] = 0; NX.deleteRenderbuffer(r) },
  enable(c) { const k = capSlot(c); if (k >= 0) { if (V[k] === 1) { C[0]++; return } V[k] = 1 } NX.enable(c) },
  disable(c) { const k = capSlot(c); if (k >= 0) { if (V[k] === 0) { C[0]++; return } V[k] = 0 } NX.disable(c) },
  // Answered from the cache when known: a round trip to the GL thread otherwise.
  isEnabled(c) {
    const k = capSlot(c)
    if (k >= 0 && V[k] === V[k]) return V[k] === 1
    const r = NX.isEnabled(c)
    if (k >= 0) V[k] = r ? 1 : 0
    return r
  },
  // The bindings the runtime itself asks for (layer-target.js, context.js) without a round trip, when known.
  getParameter(p) {
    let k = -1
    switch (p) {
      case 0x8CA6: k = DRAW_FB; break; case 0x8CAA: k = READ_FB; break; case 0x8CA7: k = RB; break       // DRAW_/READ_FRAMEBUFFER_BINDING, RENDERBUFFER_BINDING
      case 0x8894: k = B_ARRAY; break; case 0x8B8D: k = PROGRAM; break; case 0x85B5: k = VAO; break      // ARRAY_BUFFER_BINDING, CURRENT_PROGRAM, VERTEX_ARRAY_BINDING
      case 0x84E0: k = ACTIVE; break                                                                    // ACTIVE_TEXTURE
      case 0x8069: k = texSlot(0x0DE1); break; case 0x8514: k = texSlot(0x8513); break                  // TEXTURE_BINDING_2D, _CUBE_MAP
    }
    if (k >= 0 && V[k] === V[k]) return V[k]
    return NX.getParameter(p)
  },
  viewport(x, y, w, h) { if (same4(VIEWPORT, x, y, w, h)) { C[0]++; return } set4(VIEWPORT, x, y, w, h); NX.viewport(x, y, w, h) },
  scissor(x, y, w, h) { if (same4(SCISSOR, x, y, w, h)) { C[0]++; return } set4(SCISSOR, x, y, w, h); NX.scissor(x, y, w, h) },
  blendFunc(s, d) { if (same4(BLEND_FN, s, d, s, d)) { C[0]++; return } set4(BLEND_FN, s, d, s, d); NX.blendFunc(s, d) },
  blendFuncSeparate(a, b, c, d) { if (same4(BLEND_FN, a, b, c, d)) { C[0]++; return } set4(BLEND_FN, a, b, c, d); NX.blendFuncSeparate(a, b, c, d) },
  blendEquation(m) { if (V[BLEND_EQ] === m && V[BLEND_EQ + 1] === m) { C[0]++; return } V[BLEND_EQ] = m; V[BLEND_EQ + 1] = m; NX.blendEquation(m) },
  blendEquationSeparate(a, b) { if (V[BLEND_EQ] === a && V[BLEND_EQ + 1] === b) { C[0]++; return } V[BLEND_EQ] = a; V[BLEND_EQ + 1] = b; NX.blendEquationSeparate(a, b) },
  depthFunc(f) { if (V[DEPTH_FUNC] === f) { C[0]++; return } V[DEPTH_FUNC] = f; NX.depthFunc(f) },
  depthMask(m) { const v = m ? 1 : 0; if (V[DEPTH_MASK] === v) { C[0]++; return } V[DEPTH_MASK] = v; NX.depthMask(m) },
  colorMask(r, g, b, a) {
    const R = r ? 1 : 0, G = g ? 1 : 0, B = b ? 1 : 0, A = a ? 1 : 0
    if (same4(COLOR_MASK, R, G, B, A)) { C[0]++; return } set4(COLOR_MASK, R, G, B, A); NX.colorMask(r, g, b, a)
  },
  cullFace(m) { if (V[CULL] === m) { C[0]++; return } V[CULL] = m; NX.cullFace(m) },
  frontFace(m) { if (V[FRONT] === m) { C[0]++; return } V[FRONT] = m; NX.frontFace(m) },
  clearColor(r, g, b, a) { if (same4(CLEAR_COLOR, r, g, b, a)) { C[0]++; return } set4(CLEAR_COLOR, r, g, b, a); NX.clearColor(r, g, b, a) },
  clearDepth(d) { if (V[CLEAR_DEPTH] === d) { C[0]++; return } V[CLEAR_DEPTH] = d; NX.clearDepth(d) },
  clearStencil(s) { if (V[CLEAR_STENCIL] === s) { C[0]++; return } V[CLEAR_STENCIL] = s; NX.clearStencil(s) },
  stencilFunc(f, r, m) {
    if (V[ST_FRONT] === f && V[ST_FRONT + 1] === r && V[ST_FRONT + 2] === m && V[ST_BACK] === f && V[ST_BACK + 1] === r && V[ST_BACK + 2] === m) { C[0]++; return }
    V[ST_FRONT] = V[ST_BACK] = f; V[ST_FRONT + 1] = V[ST_BACK + 1] = r; V[ST_FRONT + 2] = V[ST_BACK + 2] = m
    NX.stencilFunc(f, r, m)
  },
  stencilFuncSeparate(face, f, r, m) {
    const s = stencilFace(face)
    if (s === 0) { forget(ST_FRONT, 14); NX.stencilFuncSeparate(face, f, r, m); return }
    const front = (s & 1) === 0 || (V[ST_FRONT] === f && V[ST_FRONT + 1] === r && V[ST_FRONT + 2] === m)
    const back = (s & 2) === 0 || (V[ST_BACK] === f && V[ST_BACK + 1] === r && V[ST_BACK + 2] === m)
    if (front && back) { C[0]++; return }
    if (s & 1) { V[ST_FRONT] = f; V[ST_FRONT + 1] = r; V[ST_FRONT + 2] = m }
    if (s & 2) { V[ST_BACK] = f; V[ST_BACK + 1] = r; V[ST_BACK + 2] = m }
    NX.stencilFuncSeparate(face, f, r, m)
  },
  stencilMask(m) { if (V[ST_FRONT + 3] === m && V[ST_BACK + 3] === m) { C[0]++; return } V[ST_FRONT + 3] = V[ST_BACK + 3] = m; NX.stencilMask(m) },
  stencilMaskSeparate(face, m) {
    const s = stencilFace(face)
    if (s === 0) { forget(ST_FRONT, 14); NX.stencilMaskSeparate(face, m); return }
    if (((s & 1) === 0 || V[ST_FRONT + 3] === m) && ((s & 2) === 0 || V[ST_BACK + 3] === m)) { C[0]++; return }
    if (s & 1) V[ST_FRONT + 3] = m
    if (s & 2) V[ST_BACK + 3] = m
    NX.stencilMaskSeparate(face, m)
  },
  stencilOp(f, zf, zp) {
    if (V[ST_FRONT + 4] === f && V[ST_FRONT + 5] === zf && V[ST_FRONT + 6] === zp && V[ST_BACK + 4] === f && V[ST_BACK + 5] === zf && V[ST_BACK + 6] === zp) { C[0]++; return }
    V[ST_FRONT + 4] = V[ST_BACK + 4] = f; V[ST_FRONT + 5] = V[ST_BACK + 5] = zf; V[ST_FRONT + 6] = V[ST_BACK + 6] = zp
    NX.stencilOp(f, zf, zp)
  },
  stencilOpSeparate(face, f, zf, zp) {
    const s = stencilFace(face)
    if (s === 0) { forget(ST_FRONT, 14); NX.stencilOpSeparate(face, f, zf, zp); return }
    const front = (s & 1) === 0 || (V[ST_FRONT + 4] === f && V[ST_FRONT + 5] === zf && V[ST_FRONT + 6] === zp)
    const back = (s & 2) === 0 || (V[ST_BACK + 4] === f && V[ST_BACK + 5] === zf && V[ST_BACK + 6] === zp)
    if (front && back) { C[0]++; return }
    if (s & 1) { V[ST_FRONT + 4] = f; V[ST_FRONT + 5] = zf; V[ST_FRONT + 6] = zp }
    if (s & 2) { V[ST_BACK + 4] = f; V[ST_BACK + 5] = zf; V[ST_BACK + 6] = zp }
    NX.stencilOpSeparate(face, f, zf, zp)
  },
  // OES_draw_buffers_indexed: per-buffer state the global slots cannot describe any more.
  enableiOES(c, i) { const k = capSlot(c); if (k >= 0) V[k] = UNKNOWN; NX.enableiOES(c, i) },
  disableiOES(c, i) { const k = capSlot(c); if (k >= 0) V[k] = UNKNOWN; NX.disableiOES(c, i) },
  blendEquationiOES(b, m) { forget(BLEND_EQ, 2); NX.blendEquationiOES(b, m) },
  blendEquationSeparateiOES(b, x, y) { forget(BLEND_EQ, 2); NX.blendEquationSeparateiOES(b, x, y) },
  blendFunciOES(b, s, d) { forget(BLEND_FN, 4); NX.blendFunciOES(b, s, d) },
  blendFuncSeparateiOES(b, w, x, y, z) { forget(BLEND_FN, 4); NX.blendFuncSeparateiOES(b, w, x, y, z) },
  colorMaskiOES(b, r, g, bl, a) { forget(COLOR_MASK, 4); NX.colorMaskiOES(b, r, g, bl, a) },
}

// Puts the cache between N and `next` (QUEUED or the native object) and forgets everything (a new native).
const EXT_FNS = {}
for (const k of EXT) EXT_FNS[k] = CACHED[k]
export function installCache(N, next, native) {
  for (const k of EXT) CACHED[k] = typeof native[k] === 'function' ? EXT_FNS[k] : undefined
  Object.setPrototypeOf(NX, next); Object.setPrototypeOf(CACHED, NX); Object.setPrototypeOf(N, CACHED)
  C = native.counters instanceof ArrayBuffer ? new Uint32Array(native.counters, 0, 4) : new Uint32Array(4)
  cacheReset()
}
