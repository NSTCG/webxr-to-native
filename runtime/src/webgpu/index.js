// ============================================================================
// runtime/src/webgpu — WebGPU-over-WebGL2 facade
// ============================================================================
// Implements the slice of the WebGPU API that WebXR/WebGPU games use (render
// pipelines, bind groups, render passes, textures incl. 3D/depth, buffers, queue
// writes, canvas 'webgpu' context) on top of the runtime's WebGL 2 surface, so a
// WebGPU-style renderer runs on the native GL stack without a browser.
//
// Shader modules: pass GLSL directly (desc.code), or WGSL with a compiler hook
// registered on g.__nativeWebGPU.registerCompiler((wgsl, stage, entry) => glsl).
// A tint-WASM WGSL compiler is the intended production backend; see README-webgpu.md.
//
// Conventions the facade relies on (PORTING.md in the Abyssal Garden port):
// - entry points are GLSL functions named after the WGSL entry (vs*, fs*); the
//   facade splits a module's source per stage and wraps entries in main()
// - ESSL 3.00 links varyings BY NAME (no location qualifiers on varyings)
// - uniform blocks: std140, no layout(binding), members unqualified; the facade
//   calls gl.uniformBlockBinding after linking
// - no sampler objects: textures bind per unit with paired sampler params, and
//   sampler uniforms are reflected by name (bind group layout 'names' map)
// - float/depth texture fetch probes degrade gracefully (NO_SHADOW_SAMPLE etc.)
// ============================================================================
// gpu-gl.js — the WebGPU-over-WebGL2 facade
// ============================================================================
// Implements the subset of the WebGPU API the game uses (see PORTING.md) on top
// of a WebGL 2 context, so main.js / cast.js / story.js keep their code.
// Commands execute immediately in call order (single-threaded game; WebGPU
// ordering is preserved because everything is synchronous).
//
// Conventions the facade relies on (from the translated shaders):
// - entry points are GLSL functions named after the WGSL entry (vs*, fs*);
//   the facade splits a module's source per stage: functions whose name starts
//   with "vs" go to the vertex compile, "fs" to the fragment compile, everything
//   else is shared; global declarations are routed by their identifier
//   (contains "_vs" or starts with "vs" -> vertex; "_fs" or "fs" -> fragment).
// - fragment entries write `layout(location = 0) out vec4 <entry>_color;`
// - the facade wraps each entry: void main() { <entry>(); }
// - uniform blocks are std140; texture/sampler pairing is declared per layout.

const GPU_PRELUDE_BASE = `#version 300 es
precision highp float;
precision highp int;
precision highp sampler2D;
precision highp sampler2DShadow;
precision highp sampler3D;
#define h1 float
#define h2 vec2
#define h3 vec3
#define h4 vec4
`;

// ---------------------------------------------------------------- module splitting
// Blank comments and string literals (keep positions), then walk top level.
function blankComments(src) {
  let out = '', i = 0;
  while (i < src.length) {
    const c = src[i], d = src[i + 1];
    if (c === '/' && d === '/') { const j = src.indexOf('\n', i); if (j < 0) { out += ' '.repeat(src.length - i); break; } out += ' '.repeat(j - i); i = j; continue; }
    if (c === '/' && d === '*') { const j = src.indexOf('*/', i + 2); const e = j < 0 ? src.length : j + 2; out += ' '.repeat(e - i); i = e; continue; }
    if (c === '"' || c === "'") { // string/char literal: keep length, blank contents
      let j = i + 1; while (j < src.length && src[j] !== c) { if (src[j] === '\\') j++; j++; }
      out += src.slice(i, j + 1); i = j + 1; continue;
    }
    out += c; i++;
  }
  return out;
}

// Split a module's GLSL source into the parts a program needs:
// - functions named exactly vsEntry -> vertex stage; fsEntry -> fragment stage;
//   other vs*/fs* functions (entries of other pipelines) are dropped; everything else is shared.
// - declarations routed by identifier: "<x>_<entry>_" or "<entry>_" marks stage-local io;
//   uniforms/blocks/consts/helpers are shared.
// Then varying locations are assigned by declaration order: the vertex stage's K-th `out`
// and the fragment stage's K-th `in` both get layout(location = K) (GLSL ES links varyings
// across stages by name or location; the translations use entry-prefixed names that differ
// between stages, so locations are the reliable link).
function splitModule(src, vsEntry, fsEntry, req) {
  const s = blankComments(src);
  const shared = [], vert = [], frag = [];
  // An identifier like "solid_vs_p", "fsDown0_color", "anim_vsFish_wp" or "actor_fsGhost_tint"
  // carries its entry as a vs*/fs* token between word boundaries. Declarations are routed:
  // token === vsEntry -> vertex, === fsEntry -> fragment, a *different* entry token -> dropped
  // (that declaration belongs to another pipeline), no token -> shared (uniforms, blocks, helpers).
  // boundary = start or any non-alphanumeric (underscore INCLUDED: tokens look like
  // "solid_vs_b" / "anim_vsFish_wp", where the entry is delimited by underscores)
  const ENTRY_TOKEN = /(?:^|[^A-Za-z0-9])((?:vs|fs)[A-Za-z0-9]*)_/;
  let depth = 0, start = 0, i = 0;
  const flushDecl = (end) => {
    const t = s.slice(start, end); start = end;
    if (!t.trim()) return;
    const ids = (t.match(/\b[A-Za-z_]\w*\b/g) || []);
    let v = false, f = false, other = false;
    for (const id of ids) {
      const m = id.match(ENTRY_TOKEN);
      if (!m) continue;
      if (m[1] === vsEntry) v = true;
      else if (m[1] === fsEntry) f = true;
      else other = true;
    }
    if (v) vert.push(t);
    else if (f) frag.push(t);
    else if (!other) shared.push(t);
  };
  while (i < s.length) {
    const c = s[i];
    if (c === '{') { depth++; i++; continue; }
    if (c === '}') {
      depth--;
      if (depth === 0) {
        const t = s.slice(start, i + 1);
        const nm = (t.match(/(\w+)\s*\(/) || [, ''])[1];
        start = i + 1; i++;
        if (nm === vsEntry) vert.push(t);
        else if (nm === fsEntry) frag.push(t);
        else if (/^vs|^fs/.test(nm)) { /* another pipeline's entry: drop */ }
        else if (/\b(dFdx|dFdy|fwidth)\s*\(/.test(t)) frag.push(t); // fragment-only helper (e.g. triplanar tri()): keep out of the vertex stage
        else shared.push(t);
        continue;
      }
      i++; continue;
    }
    if (depth === 0 && c === ';') { flushDecl(i + 1); i++; continue; }
    i++;
  }
  if (s.slice(start).trim()) flushDecl(s.length);
  const hasFn = (arr, entry) => arr.some((t) => (t.match(/(\w+)\s*\(/) || [, ''])[1] === entry);
  // req: { vert: true } when this split feeds a vertex stage, { frag: true } for a
  // fragment stage — a fragment-only module has no vs() and vice versa
  if (req && req.vert && !hasFn(vert, vsEntry)) throw new Error('facade: vertex entry ' + vsEntry + ' not found in module');
  if (req && req.frag && !hasFn(frag, fsEntry)) throw new Error('facade: fragment entry ' + fsEntry + ' not found in module');
  return { shared: shared.join('\n'), vert: vert.join('\n'), frag: frag.join('\n') };
}

// Assign layout(location = K) to bare in/out declarations, in declaration order.
// Declarations that already carry a layout(...) (vertex attributes, fragment color
// outputs) do not match the pattern and are left alone.
function addLocations(src, dir) {
  let k = 0;
  return src.replace(/^([ \t]*)((?:flat\s+)?)(in|out)\s+(vec[234]|float|int|uint|mat[234]|bool)\s+(\w+)\s*;/gm,
    (m, ind, flat, d, ty, name) => {
      if (d !== dir) return m;
      return ind + 'layout(location = ' + (k++) + ') ' + flat + d + ' ' + ty + ' ' + name + ';';
    });
}

// ---------------------------------------------------------------- formats
function fmtInfo(gl, format) {
  switch (format) {
    case 'rgba16float': return { internal: gl.RGBA16F, fmt: gl.RGBA, type: gl.HALF_FLOAT, bytes: 8, color: true };
    case 'rg11b10ufloat': return { internal: gl.R11F_G11F_B10F, fmt: gl.RGB, type: gl.FLOAT, bytes: 4, color: true };
    case 'rgba8unorm': case 'b8g8r8a8unorm': return { internal: gl.RGBA8, fmt: gl.RGBA, type: gl.UNSIGNED_BYTE, bytes: 4, color: true };
    case 'rg8unorm': return { internal: gl.RG8, fmt: gl.RG, type: gl.UNSIGNED_BYTE, bytes: 2, color: true };
    case 'r32float': return { internal: gl.R32F, fmt: gl.RED, type: gl.FLOAT, bytes: 4, color: true };
    case 'depth32float': return { internal: gl.DEPTH_COMPONENT32F, fmt: gl.DEPTH_COMPONENT, type: gl.FLOAT, bytes: 4, depth: true };
    case 'depth24plus': return { internal: gl.DEPTH_COMPONENT24, fmt: gl.DEPTH_COMPONENT, type: gl.UNSIGNED_INT, bytes: 4, depth: true };
    case 'depth24plus-stencil': return { internal: gl.DEPTH24_STENCIL8, fmt: gl.DEPTH_STENCIL, type: gl.UNSIGNED_INT_24_8, bytes: 4, depth: true };
    default: throw new Error('facade: unsupported texture format ' + format);
  }
}

const ATTR_FMT = (gl, f) => {
  switch (f) {
    case 'float32': return [1, gl.FLOAT, false];
    case 'float32x2': return [2, gl.FLOAT, false];
    case 'float32x3': return [3, gl.FLOAT, false];
    case 'float32x4': return [4, gl.FLOAT, false];
    case 'snorm8x4': return [4, gl.BYTE, true];
    case 'unorm8x4': return [4, gl.UNSIGNED_BYTE, true];
    case 'sint8x4': return [4, gl.BYTE, true];
    case 'uint8x4': return [4, gl.UNSIGNED_BYTE, false];
    default: throw new Error('facade: unsupported vertex format ' + f);
  }
};

const BLEND_FACTOR = (gl, f) => {
  switch (f) {
    case 'zero': return gl.ZERO;
    case 'one': return gl.ONE;
    case 'src-alpha': return gl.SRC_ALPHA;
    case 'one-minus-src-alpha': return gl.ONE_MINUS_SRC_ALPHA;
    case 'dst-alpha': return gl.DST_ALPHA;
    case 'one-minus-dst-alpha': return gl.ONE_MINUS_DST_ALPHA;
    case 'src-alpha-saturated': return gl.SRC_ALPHA_SATURATE;
    case 'dst-color': return gl.DST_COLOR;
    case 'one-minus-dst-color': return gl.ONE_MINUS_DST_COLOR;
    default: throw new Error('facade: unsupported blend factor ' + f);
  }
};

const DEPTH_CMP = (gl, c) => ({ 'never': gl.NEVER, 'less': gl.LESS, 'equal': gl.EQUAL, 'lequal': gl.LEQUAL, 'less-equal': gl.LEQUAL, 'greater': gl.GREATER, 'notequal': gl.NOTEQUAL, 'greater-equal': gl.GEQUAL, 'always': gl.ALWAYS }[c] ?? gl.LESS);

// ---------------------------------------------------------------- the facade
export function createGPU(canvas, opts = {}) {
  const gl = canvas.getContext('webgl2', {
    // depth: the flat/optLow path renders the scene straight to the canvas with depth
    // testing on; XR frames get their own swapchain framebuffer
    alpha: false, depth: true, stencil: false, antialias: false,
    powerPreference: 'high-performance', preserveDrawingBuffer: opts.preserve === true, desynchronized: false,
  });
  if (!gl) throw new Error('WebGL 2 is required for this port.');
  // ---- capability probe: some ANGLE builds (observed on ANGLE-D3D11) return 0 when
  // sampling float or depth textures. When broken: shadows fall back to "always lit"
  // (NO_SHADOW_SAMPLE) and the game swaps scene-depth bindings for a dummy far view.
  // Real GLES (Quest) passes the probe and keeps full effects.
  const cap = { depthFetch: true, floatFetch: true };
  try {
    const mkp = (vsSrc, fsSrc) => {
      const vs = gl.createShader(gl.VERTEX_SHADER); gl.shaderSource(vs, vsSrc); gl.compileShader(vs);
      if (!gl.getShaderParameter(vs, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(vs));
      const fs = gl.createShader(gl.FRAGMENT_SHADER); gl.shaderSource(fs, fsSrc); gl.compileShader(fs);
      if (!gl.getShaderParameter(fs, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(fs));
      const p = gl.createProgram(); gl.attachShader(p, vs); gl.attachShader(p, fs); gl.linkProgram(p);
      if (!gl.getProgramParameter(p, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(p));
      return p;
    };
    const VSQ = '#version 300 es\nvoid main(){ vec2 p = vec2(float(gl_VertexID & 1) * 2.0 - 1.0, float((gl_VertexID >> 1) & 1) * 2.0 - 1.0); gl_Position = vec4(p, 0., 1.); }';
    const FETCH_FS = '#version 300 es\nprecision highp float; precision highp sampler2D;\nuniform sampler2D t; layout(location=0) out vec4 c;\nvoid main(){ c = vec4(texelFetch(t, ivec2(0, 0), 0).r, 0., 0., 1.); }';
    const rt = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, rt);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, 4, 4, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    const fbR = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbR);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, rt, 0);
    gl.getExtension('EXT_color_buffer_float');
    // float fetch: render 0.5 into R32F, fetch it back
    const r32 = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, r32);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.R32F, 4, 4, 0, gl.RED, gl.FLOAT, null);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    const fbW = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbW);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, r32, 0);
    let p = mkp(VSQ, '#version 300 es\nprecision highp float; layout(location=0) out vec4 c;\nvoid main(){ c = vec4(0.5, 0., 0., 1.); }');
    gl.useProgram(p); gl.viewport(0, 0, 4, 4); gl.drawArrays(gl.TRIANGLES, 0, 3);
    gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D, r32);
    p = mkp(VSQ, FETCH_FS);
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbR); gl.useProgram(p); gl.viewport(0, 0, 4, 4); gl.drawArrays(gl.TRIANGLES, 0, 3);
    const b = new Uint8Array(4);
    gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, b);
    cap.floatFetch = b[0] > 32; // 0.5 -> ~128
    // depth fetch: clear depth to 0.5, fetch it back
    const dt = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, dt);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.DEPTH_COMPONENT32F, 4, 4, 0, gl.DEPTH_COMPONENT, gl.FLOAT, null);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    const fbD = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbD);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.DEPTH_ATTACHMENT, gl.TEXTURE_2D, dt, 0);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, rt, 0);
    gl.clearDepth(0.5); gl.clear(gl.DEPTH_BUFFER_BIT);
    gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D, dt);
    p = mkp(VSQ, FETCH_FS);
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbR); gl.useProgram(p); gl.viewport(0, 0, 4, 4); gl.drawArrays(gl.TRIANGLES, 0, 3);
    gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, b);
    cap.depthFetch = b[0] > 32;
    while (gl.getError() !== gl.NO_ERROR);
  } catch (e) { /* probe failed: assume capabilities are fine */ }
  const GPU_PRELUDE = GPU_PRELUDE_BASE + (cap.floatFetch ? '' : '#define NO_SHADOW_SAMPLE\n');
  gl.getExtension('EXT_color_buffer_float');
  gl.getExtension('EXT_color_buffer_half_float');
  gl.getExtension('OES_texture_float_linear');
  const aniso = gl.getExtension('EXT_texture_filter_anisotropic') || gl.getExtension('WEBKIT_EXT_texture_filter_anisotropic');
  const maxAniso = aniso ? gl.getParameter(aniso.MAX_TEXTURE_MAX_ANISOTROPY_EXT) : 1;

  const TU = { COPY_SRC: 1, COPY_DST: 2, INDEX: 4, VERTEX: 8, UNIFORM: 16, STORAGE: 32, TRANSIENT: 64, RENDER_ATTACHMENT: 128, TEXTURE_BINDING: 256 };
  const BU = { MAP_READ: 1, MAP_WRITE: 2, COPY_SRC: 4, COPY_DST: 8, INDEX: 16, VERTEX: 32, UNIFORM: 64, STORAGE: 128, INDIRECT: 256, QUERY_RESOLVE: 512 };
  const SS = { NONE: 0, VERTEX: 1, FRAGMENT: 2, COMPUTE: 4 };

  const BACK_VIEW = { __back: true };
  let modId = 0;
  const stats = { drawArrays: 0, drawElements: 0, instanced: 0 };

  // ---------------------------------------------------------------- buffers
  class Buf {
    constructor(desc) {
      this.size = desc.size; this.usage = desc.usage;
      this.b = gl.createBuffer();
      this.staging = null;
      this._target = null; // ES 3.0: a buffer bound to ELEMENT_ARRAY_BUFFER is exclusive — track and unbind
      this._alloc = false;
      if (desc.mappedAtCreation) this.staging = new Uint8Array(desc.size);
      else {
        // no mapped upload: allocate the storage now (bufferSubData on a zero-sized
        // buffer is an overflow, and a zero-sized UBO is "too small" at draw time).
        // ANGLE/ES 3.0: a buffer ever uploaded via ARRAY_BUFFER can NEVER be bound as
        // ELEMENT_ARRAY_BUFFER — index buffers must be uploaded with the ELEMENT target.
        const t = (this.usage & 16) ? gl.ELEMENT_ARRAY_BUFFER : gl.ARRAY_BUFFER; // BU.INDEX = 16
        gl.bindBuffer(t, this.b);
        gl.bufferData(t, this.size, gl.DYNAMIC_DRAW);
        this._target = t;
        this._alloc = true;
      }
    }
    bindFor(target) {
      // always (re)bind: another buffer's unbind may have cleared the current GL binding
      if (this._target != null && this._target !== target) gl.bindBuffer(this._target, null);
      while (gl.getError() !== gl.NO_ERROR); // drain: earlier ops' errors would false-positive the check below
      gl.bindBuffer(target, this.b);
      if (target === gl.ELEMENT_ARRAY_BUFFER && gl.getError() === gl.INVALID_OPERATION) {
        console.error('facade: ELEMENT_ARRAY bind failed: usage ' + this.usage + ' size ' + this.size + ' prevTarget ' + this._target);
      }
      this._target = target;
    }
    getMappedRange() { if (!this.staging) throw new Error('facade: buffer not mapped'); return this.staging; }
    unmap() {
      if (this.staging) {
        const t = (this.usage & 16) ? gl.ELEMENT_ARRAY_BUFFER : gl.ARRAY_BUFFER; // index buffers: ELEMENT target only
        this.bindFor(t);
        gl.bufferData(t, this.staging, gl.STATIC_DRAW);
        this.staging = null;
        this._alloc = true;
      }
    }
    write(offset, data) {
      if (offset + data.byteLength > this.size) console.error('facade: bufferSubData overflow: size ' + this.size + ' offset ' + offset + ' data ' + data.byteLength + ' usage ' + this.usage);
      const t = this._target != null ? this._target : gl.ARRAY_BUFFER;
      this.bindFor(t); // bufferSubData acts on the CURRENT binding at the target
      if (!this._alloc) { gl.bufferData(t, this.size, gl.DYNAMIC_DRAW); this._alloc = true; }
      gl.bufferSubData(t, offset, data);
    }
    destroy() { gl.deleteBuffer(this.b); }
  }

  // ---------------------------------------------------------------- textures
  class View { constructor(tex, base, count) { this.tex = tex; this.base = base; this.count = count; } }
  class Tex {
    constructor(desc) {
      const [w, h, d] = desc.size;
      this.w = w; this.h = h; this.d = d || 1; this.format = desc.format; this.usage = desc.usage;
      this.info = fmtInfo(gl, desc.format);
      this.target = this.d > 1 ? gl.TEXTURE_3D : gl.TEXTURE_2D;
      this.t = gl.createTexture();
      this.mips = desc.mipLevelCount || 1;
      gl.bindTexture(this.target, this.t);
      if (this.target === gl.TEXTURE_3D) {
        gl.texImage3D(this.target, 0, this.info.internal, w, h, this.d, 0, this.info.fmt, this.info.type, null);
      } else {
        for (let m = 0; m < this.mips; m++) {
          const mw = Math.max(1, w >> m), mh = Math.max(1, h >> m);
          gl.texImage2D(this.target, m, this.info.internal, mw, mh, 0, this.info.fmt, this.info.type, null);
        }
      }
      // depth textures sample best (and portably) with NEAREST: the game does its own PCF taps
      const filt = this.info.depth ? gl.NEAREST : gl.LINEAR;
      gl.texParameteri(this.target, gl.TEXTURE_MIN_FILTER, filt);
      gl.texParameteri(this.target, gl.TEXTURE_MAG_FILTER, filt);
      gl.texParameteri(this.target, gl.TEXTURE_WRAP_S, gl.REPEAT);
      gl.texParameteri(this.target, gl.TEXTURE_WRAP_T, gl.REPEAT);
      if (this.info.depth) { gl.texParameteri(this.target, gl.TEXTURE_COMPARE_MODE, gl.NONE); }
      this._params = { u: gl.REPEAT, v: gl.REPEAT, min: filt, mag: filt, cmp: false };
    }
    createView(o = {}) { return new View(this, o.baseMipLevel || 0, o.mipLevelCount || 1); }
    bindUnit(unit, params) {
      gl.activeTexture(gl.TEXTURE0 + unit);
      gl.bindTexture(this.target, this.t);
      const p = params || this._params;
      const wrap = (m) => m === 'repeat' ? gl.REPEAT : m === 'mirror-repeat' ? gl.MIRRORED_REPEAT : gl.CLAMP_TO_EDGE;
      const filt = (f) => f === 'nearest' ? gl.NEAREST : gl.LINEAR;
      let min = filt(p.minFilter || 'linear');
      if ((p.mipmapFilter || 'linear') !== 'nearest' && this.mips > 1 && !this.info.depth) {
        min = (p.minFilter === 'nearest' ? gl.NEAREST_MIPMAP_NEAREST : gl.LINEAR_MIPMAP_LINEAR);
      }
      gl.texParameteri(this.target, gl.TEXTURE_MIN_FILTER, min);
      gl.texParameteri(this.target, gl.TEXTURE_MAG_FILTER, filt(p.magFilter || 'linear'));
      gl.texParameteri(this.target, gl.TEXTURE_WRAP_S, wrap(p.addressModeU || 'repeat'));
      gl.texParameteri(this.target, gl.TEXTURE_WRAP_T, wrap(p.addressModeV || 'repeat'));
      if (aniso) gl.texParameterf(this.target, aniso.TEXTURE_MAX_ANISOTROPY_EXT, Math.min(p.maxAnisotropy || 1, maxAniso));
      if (this.info.depth) {
        gl.texParameteri(this.target, gl.TEXTURE_COMPARE_MODE, p.cmp ? gl.COMPARE_TO_TEXTURE : gl.NONE);
        if (p.cmp) gl.texParameteri(this.target, gl.TEXTURE_COMPARE_FUNC, DEPTH_CMP(gl, p.compare || 'less-equal'));
      }
    }
    write(data, o = {}, size = [this.w, this.h, this.d]) {
      // Level 0 only (the game's writeTexture targets): replace the level with
      // texImage2D/3D rather than texSubImage2D/3D — some ANGLE/SwiftShader builds
      // silently drop texSubImage uploads, while texImage always lands.
      const [w, h, d] = size;
      gl.bindTexture(this.target, this.t);
      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
      if (this.target === gl.TEXTURE_3D) {
        const rowPx = (o.bytesPerRow != null ? o.bytesPerRow : w * this.info.bytes) / this.info.bytes;
        gl.pixelStorei(gl.UNPACK_ROW_LENGTH, rowPx);
        gl.pixelStorei(gl.UNPACK_IMAGE_HEIGHT, o.rowsPerImage != null ? o.rowsPerImage : h);
        gl.texImage3D(this.target, 0, this.info.internal, w, h, d, 0, this.info.fmt, this.info.type, data);
        gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
        gl.pixelStorei(gl.UNPACK_IMAGE_HEIGHT, 0);
      } else {
        if (o.bytesPerRow != null && o.bytesPerRow !== w * this.info.bytes) {
          gl.pixelStorei(gl.UNPACK_ROW_LENGTH, o.bytesPerRow / this.info.bytes);
          gl.texImage2D(this.target, 0, this.info.internal, w, h, 0, this.info.fmt, this.info.type, data);
          gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
        } else {
          gl.texImage2D(this.target, 0, this.info.internal, w, h, 0, this.info.fmt, this.info.type, data);
        }
      }
      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
    }
    destroy() { gl.deleteTexture(this.t); }
  }

  // ---------------------------------------------------------------- samplers
  class Sampler {
    constructor(desc) {
      this.magFilter = desc.magFilter || 'nearest';
      this.minFilter = desc.minFilter || 'nearest';
      this.mipmapFilter = desc.mipmapFilter || 'nearest';
      this.addressModeU = desc.addressModeU || 'clamp-to-edge';
      this.addressModeV = desc.addressModeV || 'clamp-to-edge';
      this.maxAnisotropy = desc.maxAnisotropy || 1;
      this.compare = desc.compare || null;
    }
  }

  // ---------------------------------------------------------------- shader modules
  // Shader modules: desc.code is GLSL (already translated), or WGSL routed through the
  // compiler hook registered by the host (g.__nativeWebGPU.registerCompiler(fn), where
  // fn(wgsl, stage, entry) -> GLSL source). desc.glsl = {vert, frag} bypasses both.
  class ShaderModule {
    constructor(desc) { this.code = desc.code; this.wgsl = desc.wgsl; this.glsl = desc.glsl; this.id = ++modId; this.getCompilationInfo = async () => ({ messages: [] }); }
  }
  const compileHook = opts.compiler || (opts.wgslCompiler);
  function stageSource(module, type, entry) {
    if (module.glsl) return type === gl.VERTEX_SHADER ? module.glsl.vert : module.glsl.frag;
    if (compileHook) { const s = compileHook(module.wgsl || module.code, type === gl.VERTEX_SHADER ? 'vert' : 'frag', entry); if (s != null) return s; }
    return module.code; // module.code is already GLSL in the default case
  }
  const progCache = new Map();
  // Depth-copy fragment for shadow pipelines (no fragment descriptor): writes the
  // window-space depth into an R32F color attachment, so shadows can be sampled from
  // a plain float texture — depth-texture sampling is broken on some ANGLE builds.
  const SHADOW_FS_SRC = `layout(location = 0) out vec4 shad_fs_color;
void fs() { shad_fs_color = vec4(gl_FragCoord.z, 0., 0., 1.); }
`;
  const shadowFsModule = new ShaderModule({ code: SHADOW_FS_SRC });
  function compileStage(type, src, entry, defines) {
    const sh = gl.createShader(type);
    const full = GPU_PRELUDE + defines + src + `\nvoid main() { ${entry}(); }\n`;
    gl.shaderSource(sh, full);
    gl.compileShader(sh);
    if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) {
      const log = gl.getShaderInfoLog(sh);
      // include the source lines the compiler points at, so failures are self-diagnosing
      const lines = full.split('\n');
      const bad = [...new Set((log.match(/0:(\d+)/g) || []).map((s) => +s.slice(2)))].slice(0, 5);
      const ctx = bad.map((n) => {
        const a = Math.max(0, n - 2);
        return lines.slice(a, n + 1).map((l, i) => (a + i + 1) + ': ' + l).join('\n');
      }).join('\n---\n');
      throw new Error('facade: shader compile failed (' + (type === gl.VERTEX_SHADER ? 'vs' : 'fs') + ' ' + entry + '):\n' + log + '\n--- source at error lines ---\n' + ctx);
    }
    return sh;
  }
  function buildProgram(vsModule, vsEntry, fsEntry, defines, fsModule) {
    const key = vsModule.id + '|' + (fsModule ? fsModule.id : '-') + '|' + vsEntry + '|' + (fsEntry || '');
    if (progCache.has(key)) return progCache.get(key);
    const vsCode = stageSource(vsModule, gl.VERTEX_SHADER, vsEntry);
    const fsCode = stageSource(fsModule || vsModule, gl.FRAGMENT_SHADER, fsEntry);
    const vp = splitModule(vsCode, vsEntry, fsEntry, { vert: true });
    const fp = fsModule ? splitModule(fsCode, vsEntry, fsEntry, { frag: true }) : vp;
    // Shared code (uniforms, blocks, helpers) must precede the entry functions: GLSL
    // requires declarations before use, and helpers reference the shared uniforms.
    //
    // ESSL 3.00 links varyings BY NAME — `layout(location)` on varyings is rejected —
    // and the translations name stage-local io "<module>_<entry>_<field>" with different
    // entry prefixes per stage. Rename the fragment side's entry prefix to the vertex
    // side's so the pairs match (solid_fs_wp -> solid_vs_wp, fsMip_color -> vs_color).
    // Function definitions are untouched: they are followed by "(", not "_".
    const renameFrag = fsEntry ? (t) => t.replace(new RegExp('(^|[^A-Za-z0-9])' + fsEntry + '_', 'g'), (m, p) => p + vsEntry + '_') : (t) => t;
    const vsSrc = vp.shared + '\n' + vp.vert;
    const vs = compileStage(gl.VERTEX_SHADER, vsSrc, vsEntry, defines);
    const fsSrc = fp.shared + '\n' + renameFrag(fp.frag);
    const fs = compileStage(gl.FRAGMENT_SHADER, fsSrc, fsEntry || 'fs', defines);
    const p = gl.createProgram();
    gl.attachShader(p, vs); gl.attachShader(p, fs); gl.linkProgram(p);
    p._srcs = { vs: vsSrc, fs: fsSrc };
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) throw new Error('facade: program link failed (' + vsEntry + '/' + fsEntry + '):\n' + gl.getProgramInfoLog(p));
    // ESSL 3.00 has no layout(binding) on uniform blocks: associate every block with
    // binding point 0 explicitly (the facade binds UBOs there in setBindGroup).
    const nBlocks = gl.getProgramParameter(p, gl.ACTIVE_UNIFORM_BLOCKS);
    for (let i = 0; i < nBlocks; i++) {
      const bi = gl.getUniformBlockIndex(p, gl.getActiveUniformBlockName(p, i));
      if (bi !== gl.INVALID_INDEX) gl.uniformBlockBinding(p, bi, 0);
    }
    progCache.set(key, p);
    return p;
  }

  // ---------------------------------------------------------------- bind groups
  class BindGroupLayout {
    // opts: { pairing: {textureBinding: samplerBinding}, names: {textureBinding: glslSamplerUniformName} }
    constructor(desc, opts) { this.entries = desc.entries; this.pairing = (opts && opts.pairing) || {}; this.names = (opts && opts.names) || {}; }
  }
  class BindGroup {
    constructor(layout, desc) {
      this.ubos = []; this.texs = []; this.samps = {};
      const samps = {};
      for (const e of desc.entries) {
        const le = layout.entries.find((x) => x.binding === e.binding);
        if (!le) continue;
        if (le.buffer) this.ubos.push({ binding: e.binding, buf: e.resource.buffer, offset: e.resource.offset || 0, size: e.resource.size != null ? e.resource.size : e.resource.buffer.size });
        else if (le.sampler) samps[e.binding] = e.resource;
        else if (le.texture) {
          const sBinding = layout.pairing[e.binding];
          this.texs.push({ binding: e.binding, view: e.resource, params: sBinding != null && samps[sBinding] ? samps[sBinding] : null });
        }
      }
      this.texs.sort((a, b) => a.binding - b.binding);
    }
  }

  // ---------------------------------------------------------------- pipelines
  class RenderPipeline {
    constructor(desc) {
      this.desc = desc;
      this.layout = desc.layout || null;
      const consts = (desc.vertex && desc.vertex.constants) || {};
      let defines = '';
      for (const k in consts) { const v = consts[k]; defines += `#define ${k} ${Number.isInteger(v) ? v + '.' : v}\n`; }
      this.defines = defines;
      this.tag = desc.vertex.entryPoint + '/' + (desc.fragment ? desc.fragment.entryPoint : '-');
      // depth-only pipelines (shadow maps) get the depth-copy fragment stage
      this.prog = buildProgram(desc.vertex.module, desc.vertex.entryPoint,
        desc.fragment ? desc.fragment.entryPoint : 'fs', defines,
        desc.fragment ? desc.fragment.module : shadowFsModule);
      this.topology = (desc.primitives && desc.primitives.topology) === 'triangle-strip' ? gl.TRIANGLE_STRIP : gl.TRIANGLES;
      this.cull = (desc.primitives && desc.primitives.cullMode) || 'none';
      const t0 = (desc.fragment && desc.fragment.targets[0]) || {};
      this.blend = t0.blend || null;
      this.depthWrite = !!(desc.depthStencil && desc.depthStencil.depthWriteEnabled);
      this.depthCmp = desc.depthStencil ? DEPTH_CMP(gl, desc.depthStencil.depthCompare || 'less') : gl.LESS;
      this.depthTest = !!desc.depthStencil;
      this.polyOffset = desc.depthStencil && desc.depthStencil.depthBias ? [desc.depthStencil.depthBias, desc.depthStencil.depthBiasSlopeScale || 0] : null;
      this.buffers = (desc.vertex && desc.vertex.buffers) || [];
      this._vao = null; this._vaoKey = '';
      this._vb = this.buffers.map(() => null);
      this._ib = null; this._ibType = gl.UNSIGNED_INT;
    }
    getBindGroupLayout() { return this.layout; }
    _ensureVAO() {
      const key = this._vb.map((b) => b ? b.b : 0).join(',') + '|' + (this._ib ? this._ib.b : 0);
      if (key === this._vaoKey && this._vao) return;
      this._vaoKey = key;
      if (this._vao) gl.deleteVertexArray(this._vao);
      this._vao = gl.createVertexArray();
      gl.bindVertexArray(this._vao);
      this.buffers.forEach((layout, slot) => {
        const b = this._vb[slot]; if (!b) return;
        b.bindFor(gl.ARRAY_BUFFER);
        for (const a of layout.attributes) {
          const [sz, type, norm] = ATTR_FMT(gl, a.format);
          gl.enableVertexAttribArray(a.shaderLocation);
          gl.vertexAttribPointer(a.shaderLocation, sz, type, norm, layout.arrayStride, a.offset);
          gl.vertexAttribDivisor(a.shaderLocation, layout.stepMode === 'instance' ? 1 : 0);
        }
      });
      if (this._ib) this._ib.bindFor(gl.ELEMENT_ARRAY_BUFFER);
      gl.bindVertexArray(null);
    }
    _applyState() {
      gl.useProgram(this.prog);
      if (this.cull === 'none') gl.disable(gl.CULL_FACE);
      else { gl.enable(gl.CULL_FACE); gl.cullFace(this.cull === 'front' ? gl.FRONT : gl.BACK); gl.frontFace(gl.CCW); }
      if (this.blend) {
        gl.enable(gl.BLEND);
        const c = this.blend.color || this.blend.alpha, a = this.blend.alpha || this.blend.color;
        if (this.blend.color && this.blend.alpha && (this.blend.color.srcFactor !== this.blend.alpha.srcFactor || this.blend.color.dstFactor !== this.blend.alpha.dstFactor)) {
          gl.blendFuncSeparate(BLEND_FACTOR(gl, this.blend.color.srcFactor), BLEND_FACTOR(gl, this.blend.color.dstFactor), BLEND_FACTOR(gl, this.blend.alpha.srcFactor), BLEND_FACTOR(gl, this.blend.alpha.dstFactor));
        } else {
          const f = BLEND_FACTOR(gl, c.srcFactor), g = BLEND_FACTOR(gl, c.dstFactor);
          gl.blendFunc(f, g);
        }
      } else gl.disable(gl.BLEND);
      gl.depthMask(this.depthWrite);
      gl.depthFunc(this.depthCmp);
      if (this.depthTest) gl.enable(gl.DEPTH_TEST); else gl.disable(gl.DEPTH_TEST);
      if (this.polyOffset) { gl.enable(gl.POLYGON_OFFSET_FILL); gl.polygonOffset(this.polyOffset[1], this.polyOffset[0]); }
      else gl.disable(gl.POLYGON_OFFSET_FILL);
    }
  }

  // ---------------------------------------------------------------- command encoder
  // FBOs are created per render pass (no cache): shared cached FBOs picked up
  // phantom attachments on some ANGLE builds. The previous pass's FBO is deleted
  // when the next pass starts, so the cost stays bounded.
  let pendingFbo = null;
  function newFbo() { const f = gl.createFramebuffer(); gl.bindFramebuffer(gl.FRAMEBUFFER, f); return f; }
  function fboFor(view, wantDepth) {
    if (view.__back) return null;
    if (view.__raw) { // raw GL texture (probes): attach directly
      const f = newFbo();
      gl.framebufferTexture2D(gl.FRAMEBUFFER, wantDepth ? gl.DEPTH_ATTACHMENT : gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, view.__raw, 0);
      return f;
    }
    if (view.__fbo != null) return view.__fbo;
    const f = newFbo();
    const t = view.tex;
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, t.target, t.t, view.base);
    return f;
  }
  function depthFboFor(view) {
    if (view.__back) return null;
    const f = newFbo();
    const t = view.tex;
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.DEPTH_ATTACHMENT, t.target, t.t, view.base);
    gl.drawBuffers([gl.NONE]); gl.readBuffer(gl.NONE);
    return f;
  }

  class Encoder {
    constructor() { this._pipe = null; }
    beginRenderPass(desc) {
      // WebGPU pass state is per-pass: a new pass starts with no pipeline and no
      // bound group (otherwise state leaks from the previous pass)
      this._pipe = null;
      this._curBG = null;
      const ca = desc.colorAttachments || [];
      const da = desc.depthStencilAttachment;
      let fbo = null, w = canvas.width, h = canvas.height;
      if (ca.length) {
        const v = ca[0].view;
        fbo = fboFor(v, false);
        if (!v.__back && !v.__fbo && !v.__raw) { w = Math.max(1, v.tex.w >> v.base); h = Math.max(1, v.tex.h >> v.base); }
        if (da && da.view && !da.view.__back && !da.view.__fbo && v.__back !== true) {
          // attach depth to the same fbo
          const dv = da.view;
          if (dv.__raw) {
            gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
            gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.DEPTH_ATTACHMENT, gl.TEXTURE_2D, dv.__raw, 0);
          } else if (dv.__fbo == null && !dv.__back) {
            gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
            gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.DEPTH_ATTACHMENT, dv.tex.target, dv.tex.t, dv.base);
          }
        }
      } else if (da && da.view) {
        fbo = depthFboFor(da.view);
        const dv = da.view;
        if (!dv.__back && !dv.__fbo) { w = Math.max(1, dv.tex.w >> dv.base); h = Math.max(1, dv.tex.h >> dv.base); }
      }
      if (pendingFbo != null && pendingFbo !== fbo) gl.deleteFramebuffer(pendingFbo);
      pendingFbo = fbo;
      gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
      // multi-attachment passes (e.g. color + R32F depth copy): attach and list each
      if (fbo != null) {
        if (ca.length === 0) gl.drawBuffers([gl.NONE]);
        else if (ca.length === 1) gl.drawBuffers([gl.COLOR_ATTACHMENT0]);
        else {
          const dbs = [gl.COLOR_ATTACHMENT0];
          for (let i = 1; i < ca.length; i++) {
            const v = ca[i].view;
            gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0 + i, v.tex.target, v.tex.t, v.base);
            dbs.push(gl.COLOR_ATTACHMENT0 + i);
          }
          gl.drawBuffers(dbs);
        }
      }
      gl.viewport(0, 0, w, h);
      gl.disable(gl.SCISSOR_TEST);
      // clears
      let clearMask = 0, cc = ca[0];
      if (cc && (cc.loadOp === 'clear')) {
        const cv = cc.clearValue || [0, 0, 0, 0];
        gl.clearColor(cv[0], cv[1], cv[2], cv[3]);
        clearMask |= gl.COLOR_BUFFER_BIT;
      }
      if (da && (da.depthLoadOp === 'clear')) {
        gl.clearDepth(da.depthClearValue != null ? da.depthClearValue : 1.0);
        clearMask |= gl.DEPTH_BUFFER_BIT;
      }
      if (window.__gltrace) console.error('facade: pass fbo=' + (fbo ? 'fb' : 'null') + ' clearMask=0x' + clearMask.toString(16) + ' depthLoad=' + (da && da.depthLoadOp));
      if (clearMask) gl.clear(clearMask);
      const self = this;
      // WebGPU allows setBindGroup before setPipeline; the sampler-uniform names live on
      // the pipeline's layout, so defer uniform reflection until a pipeline is set.
      const applyBGUniforms = (bg) => {
        const p = self._pipe;
        if (!p._uloc) p._uloc = {};
        const map = {};
        for (let unit = 0; unit < bg.texs.length; unit++) {
          const t = bg.texs[unit];
          const name = p.layout && p.layout.names ? p.layout.names[t.binding] : null;
          if (name) {
            if (!(name in p._uloc)) p._uloc[name] = gl.getUniformLocation(p.prog, name);
            if (p._uloc[name]) gl.uniform1i(p._uloc[name], unit);
            map[name] = unit + (p._uloc[name] ? '' : '(NOLOC)');
          } else map['b' + t.binding] = unit + '(unnamed)';
        }
        // one log line per (pipeline, binding-set) so the unit map is auditable over CDP
        const key = bg.texs.map((t) => t.binding).join(',');
        if (!p._bgLogged) p._bgLogged = {};
        if (!p._bgLogged[key]) {
          p._bgLogged[key] = 1;
          console.error('facade: bind map [' + key + '] tag=' + p.tag + ' layoutNames=' + JSON.stringify(p.layout && p.layout.names || null) + ' -> ' + JSON.stringify(map));
        }
        if (!p._sampsLogged) {
          p._sampsLogged = 1;
          const n = gl.getProgramParameter(p.prog, gl.ACTIVE_UNIFORMS);
          const samps = [];
          for (let i = 0; i < n; i++) { const info = gl.getActiveUniform(p.prog, i); if (/sampler/.test(info.type)) samps.push(info.name.replace(/\[0\]$/, '') + ':' + info.type); }
          console.error('facade: prog ' + p.tag + ' samplers: ' + JSON.stringify(samps));
        }
      };
      return {
        // WebGPU: a bound group persists across setPipeline calls within a pass — the
        // game binds once per pass and switches pipelines many times, so every
        // setPipeline must re-apply the current group's sampler uniforms for the
        // new program (different pipelines optimize different samplers out).
        setPipeline(p) { self._pipe = p; p._ensureVAO(); p._applyState(); if (self._curBG) applyBGUniforms(self._curBG); },
        setBindGroup(index, bg) {
          for (let i = 0; i < bg.ubos.length; i++) {
            const u = bg.ubos[i];
            gl.bindBufferRange(gl.UNIFORM_BUFFER, i, u.buf.b, u.offset, u.size);
          }
          for (let unit = 0; unit < bg.texs.length; unit++) {
            const t = bg.texs[unit];
            if (t.view.__raw) {
              gl.activeTexture(gl.TEXTURE0 + unit);
              gl.bindTexture(gl.TEXTURE_2D, t.view.__raw);
              const p = t.params || {};
              const wrap = (m) => m === 'repeat' ? gl.REPEAT : m === 'mirror-repeat' ? gl.MIRRORED_REPEAT : gl.CLAMP_TO_EDGE;
              const filt = (f) => f === 'nearest' ? gl.NEAREST : gl.LINEAR;
              gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, filt(p.minFilter || 'linear'));
              gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, filt(p.magFilter || 'linear'));
              gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, wrap(p.addressModeU || 'repeat'));
              gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, wrap(p.addressModeV || 'repeat'));
            } else {
              t.view.tex.bindUnit(unit, t.params);
            }
          }
          self._curBG = bg;
          if (self._pipe) applyBGUniforms(bg);
        },
        setVertexBuffer(slot, buffer) { if (self._pipe) { self._pipe._vb[slot] = buffer; self._pipe._vaoKey = ''; } },
        setIndexBuffer(buffer, format) { if (self._pipe) { self._pipe._ib = buffer; self._pipe._ibType = format === 'uint16' ? gl.UNSIGNED_SHORT : gl.UNSIGNED_INT; self._pipe._vaoKey = ''; } },
        setViewport(x, y, w2, h2, minD, maxD) { gl.viewport(x, y, w2, h2); },
        setScissorRect(x, y, w2, h2) { gl.enable(gl.SCISSOR_TEST); gl.scissor(x, y, w2, h2); },
        draw(count, instanceCount, firstInstance) {
          const p = self._pipe; p._ensureVAO(); gl.bindVertexArray(p._vao);
          stats.drawArrays++;
          if (instanceCount > 1) { stats.instanced++; gl.drawArraysInstanced(p.topology, firstInstance || 0, count, instanceCount); }
          else gl.drawArrays(p.topology, firstInstance || 0, count);
          if (window.__gltrace) console.error('facade: draw ' + p.tag + ' err=0x' + gl.getError().toString(16) + ' fbo=' + (gl.getParameter(gl.FRAMEBUFFER_BINDING) ? 'fb' : 'null') + ' depthTest=' + gl.getParameter(gl.DEPTH_TEST) + ' depthFunc=0x' + gl.getParameter(gl.DEPTH_FUNC).toString(16) + ' depthMask=' + gl.getParameter(gl.DEPTH_WRITEMASK) + ' clearDepth=' + gl.getParameter(gl.DEPTH_CLEAR_VALUE) + ' depthMaskAfter=0x' + ((gl.getParameter(gl.DEPTH_WRITEMASK) ? 1 : 0)).toString(16));
          if (gl.getError() === gl.INVALID_OPERATION && !p._drawErrLogged) { p._drawErrLogged = 1; console.error('facade: drawArrays failed on ' + p.tag); }
        },
        drawIndexed(count, inst, first, base, firstInst) {
          const p = self._pipe;
          if (base) throw new Error('facade: drawIndexed baseVertex != 0 unsupported on WebGL2 (rebase the index buffer)');
          p._ensureVAO(); gl.bindVertexArray(p._vao);
          stats.drawElements++;
          if (inst > 1) { stats.instanced++; gl.drawElementsInstanced(p.topology, count, p._ibType, first * (p._ibType === gl.UNSIGNED_SHORT ? 2 : 4), inst); }
          else gl.drawElements(p.topology, count, p._ibType, first * (p._ibType === gl.UNSIGNED_SHORT ? 2 : 4));
          if (gl.getError() === gl.INVALID_OPERATION && !p._drawErrLogged) { p._drawErrLogged = 1; console.error('facade: drawElements failed on ' + p.tag); }
        },
        end() { gl.bindVertexArray(null); },
      };
    }
    beginComputePass() { throw new Error('facade: compute passes are not supported (CPU fallback expected)'); }
    copyBufferToBuffer() { }
    resolveQuerySet() { }
    finish() { return { __cmd: true }; }
  }

  // ---------------------------------------------------------------- device
  const device = {
    features: new Set(),
    limits: {},
    createShaderModule(desc) { return new ShaderModule(desc); },
    createRenderPipeline(desc) {
      return new RenderPipeline(desc);
    },
    createComputePipeline() { throw new Error('facade: compute pipelines unsupported'); },
    createBindGroupLayout(desc, opts) { return new BindGroupLayout(desc, opts); },
    createBindGroup(desc) { return new BindGroup(desc.layout, desc); },
    createPipelineLayout(desc) {
      // carry the first layout's names/pairing so pipelines built with a PipelineLayout
      // (pl0, plBlit, plRayAdd, plUI) resolve sampler uniforms the same way as those
      // built with the BindGroupLayout directly
      const l = { layouts: desc.bindGroupLayouts };
      const f = desc.bindGroupLayouts && desc.bindGroupLayouts[0];
      if (f) { l.names = f.names; l.pairing = f.pairing; l.entries = f.entries; }
      return l;
    },
    createBuffer(desc) { return new Buf(desc); },
    createTexture(desc) { return new Tex(desc); },
    createSampler(desc) { return new Sampler(desc); },
    createCommandEncoder() { return new Encoder(); },
    createQuerySet() { return { __query: true }; },
    // WebGL2 port: same-texture mip blit passes would hit framebuffer feedback loops,
    // so the UI/detail/water mip chains use this instead (box-filtered, same result).
    generateMipmap(texture) { gl.bindTexture(texture.target, texture.t); gl.generateMipmap(texture.target); },
    pushErrorScope() { }, popErrorScope() { },
    lost: new Promise(() => { }),
    addEventListener() { },
    destroy() { },
    untitled: undefined,
  };
  device.uncapturederror = null;

  const Q = {
    writeBuffer(buffer, offset, data) { buffer.write(offset, data); },
    writeTexture(dest, data, o, size) { dest.texture.write(data, o || {}, size); },
    submit() { },
    onSubmittedWorkDone() { return Promise.resolve(); },
  };

  const ctx = {
    configure() { },
    unconfigure() { },
    getCurrentTexture() { return { createView() { return BACK_VIEW; } }; },
  };

  return {
    gl, device, Q, ctx, FMT: 'rgba8unorm', TU, BU, SS, BACK_VIEW, GPUMapMode: { READ: 1, WRITE: 2 },
    depthFetchOK: cap.depthFetch, floatFetchOK: cap.floatFetch, stats,
    // debugging: the generated stage sources for a (module, vsEntry, fsEntry) pair
    debugSplit(code, vsEntry, fsEntry) {
      const p = splitModule(code, vsEntry, fsEntry);
      const renameFrag = (t) => t.replace(new RegExp('(^|[^A-Za-z0-9])' + fsEntry + '_', 'g'), (m, q) => q + vsEntry + '_');
      return { shared: p.shared, vert: p.vert, frag: renameFrag(p.frag) };
    },
  };
}

// ---------------------------------------------------------------- host wiring
// g.__nativeWebGPU: namespace for hosts/tests; install(g) publishes it and, when
// the page opts in via config web.webgpu, a navigator.gpu shim whose adapter/device
// serve the single-canvas case (the device binds to the first canvas that calls
// getContext('webgpu'); requestDevice before any canvas returns a device bound to
// a hidden 1x1 canvas — blit-on-present is out of scope, see README-webgpu.md).
export function install(g, config) {
  const ns = { createGPU, registerCompiler: (fn) => { compilerRegistry.push(fn); } };
  const compilerRegistry = ns.__registry = [];
  g.__nativeWebGPU = ns;
  if (config && config.web && config.web.webgpu === true && g.navigator && !g.navigator.gpu) {
    let first = null;
    g.navigator.gpu = {
      async requestAdapter() { return { features: { has: () => false }, limits: {}, requestDevice: async () => { if (!first) first = createGPU(hiddenCanvas(g), { compiler: compilerRegistry[0] }); return first.device; } }; },
      getPreferredCanvasFormat: () => 'rgba8unorm',
    };
    const origGetContext = g.HTMLCanvasElement && g.HTMLCanvasElement.prototype.getContext;
    if (origGetContext) {
      g.HTMLCanvasElement.prototype.getContext = function (type, attrs) {
        if (type === 'webgpu' && !first) first = createGPU(this, { compiler: compilerRegistry[0] });
        return type === 'webgpu' ? (first && first.canvas === this ? first.ctx : origGetContext.call(this, type, attrs)) : origGetContext.call(this, type, attrs);
      };
    }
  }
  return ns;
}
function hiddenCanvas(g) { const c = g.document.createElement('canvas'); c.width = 1; c.height = 1; return c; }
