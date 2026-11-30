// hello-camera: camera capture on the host (host.json media.camera). On a Quest 3 / 3S the cameras are the
// passthrough cameras; pattern.json (debug.cameraPattern) puts a generated test pattern in their place, the only
// camera a host without a headset has.
//  1. the API is there: navigator.mediaDevices, MediaStream, MediaStreamTrack, a <video> with srcObject
//  2. permissions.query({ name: 'camera' }) and enumerateDevices before
//  3. getUserMedia({ video: true }) resolves (the system's permission prompt the first time) with one live video track
//  4. the permission is 'granted' after; the cameras have labels now
//  5. a <video> plays the stream: play() settles with the first frame, videoWidth / videoHeight are the track's
//  6. frames keep coming at about the track's rate (requestVideoFrameCallback)
//  7. drawImage(video) into a 2D canvas gives a picture (not one flat colour)
//  8. texImage2D(video) gives WebGL the same picture, the same way up
//  9. with the test pattern: the bars are where they belong and the frame counter runs
// 10. enabled = false is black; true brings the picture back
// 11. a second getUserMedia and a clone share the open camera; a constraint it cannot meet is refused
// 12. where there are two cameras (a headset's left and right), both run at once
// 13. stop() ends the tracks; the last one closes the camera
// Then the camera's picture, live, inside a border that is green when all pass and red otherwise; the log ends with
// "hello-camera: PASS n/n" (or FAIL) and READY. Where the host has an immersive session (a headset, which shows
// nothing of a page outside one) the page enters it and puts the picture on a panel in front of the wearer, logging
// the camera's rate inside the session ("XR READY"); elsewhere, or with "?flat" as the page's query, it fills the canvas.
const log = (m) => console.log('hello-camera: ' + m)
const results = []
const check = (name, ok, detail = '') => { results.push(!!ok); log(`${ok ? 'PASS' : 'FAIL'} ${name}${detail ? ' (' + detail + ')' : ''}`) }
const sleep = (ms) => new Promise((r) => setTimeout(r, ms))
const timeout = (p, ms, what) => { let t; return Promise.race([p, new Promise((_, r) => { t = setTimeout(() => r(new Error(what + ' timed out')), ms) })]).finally(() => clearTimeout(t)) }
const native = () => globalThis.__native?.camera?.stats?.() ?? {}
const pattern = globalThis.__native?.config?.debug?.cameraPattern === true

let state = 'running', shown = null  // what the canvas shows: the border's colour, the <video> to draw
const canvas = document.createElement('canvas'); document.body.appendChild(canvas)
const gl = canvas.getContext('webgl2', { xrCompatible: true })

// ---- the picture on the canvas: one textured quad --------------------------------------------------------------
const VS = `#version 300 es
in vec2 p; uniform mat4 m; out vec2 uv;
void main() { uv = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5); gl_Position = m * vec4(p, 0.0, 1.0); }`
const FS = `#version 300 es
precision mediump float; in vec2 uv; uniform sampler2D t; out vec4 o;
void main() { o = vec4(texture(t, uv).rgb, 1.0); }`
function program() {
  const sh = (type, src) => { const s = gl.createShader(type); gl.shaderSource(s, src); gl.compileShader(s); if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(s)); return s }
  const p = gl.createProgram(); gl.attachShader(p, sh(gl.VERTEX_SHADER, VS)); gl.attachShader(p, sh(gl.FRAGMENT_SHADER, FS)); gl.bindAttribLocation(p, 0, 'p'); gl.linkProgram(p)
  if (!gl.getProgramParameter(p, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(p))
  return p
}
const prog = program(), uM = gl.getUniformLocation(prog, 'm')
const vao = gl.createVertexArray(); gl.bindVertexArray(vao)
const quad = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, quad); gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 1, -1, -1, 1, 1, 1]), gl.STATIC_DRAW)
gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 0)
const tex = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, tex)
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE)
let texFrames = 0, uploadMs = 0, uploads = 0, texSeen = -1
let texFilled = false  // the texture holds a frame (the counters above are reset with each report)
// The <video>'s newest frame into the texture, once per camera frame (the frame callback counts them).
function upload(v) {
  if (v.readyState < 2 || texSeen === texFrames) return
  texSeen = texFrames
  const t0 = performance.now()
  gl.bindTexture(gl.TEXTURE_2D, tex); gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, v)
  uploadMs += performance.now() - t0; uploads++; texFilled = true
}
const IDENTITY = new Float32Array([1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1])
function drawQuad(m, t = tex) { gl.useProgram(prog); gl.bindVertexArray(vao); gl.uniformMatrix4fv(uM, false, m); gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D, t); gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4) }
// One pixel of the border's colour (the immersive session's panel has no canvas behind it to clear).
const borderTex = gl.createTexture(); let borderState = ''
function border() {
  if (borderState !== state) {
    borderState = state
    const c = state === 'pass' ? [26, 179, 51, 255] : state === 'fail' ? [204, 26, 51, 255] : [38, 38, 46, 255]
    gl.bindTexture(gl.TEXTURE_2D, borderTex); gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(c))
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST)
  }
  return borderTex
}
let inXr = false
function paint() {
  if (!inXr) {
    const w = gl.drawingBufferWidth, h = gl.drawingBufferHeight
    gl.bindFramebuffer(gl.FRAMEBUFFER, null); gl.viewport(0, 0, w, h); gl.disable(gl.SCISSOR_TEST); gl.disable(gl.DEPTH_TEST)
    if (state === 'pass') gl.clearColor(0.1, 0.7, 0.2, 1); else if (state === 'fail') gl.clearColor(0.8, 0.1, 0.2, 1); else gl.clearColor(0.15, 0.15, 0.18, 1)
    gl.clear(gl.COLOR_BUFFER_BIT)
    if (shown) {
      upload(shown)
      // the picture inside a border, at its own aspect ratio
      const a = shown.videoWidth / shown.videoHeight, bw = w * 0.9, bh = h * 0.9, pw = Math.min(bw, bh * a), ph = pw / a
      gl.viewport(Math.round((w - pw) / 2), Math.round((h - ph) / 2), Math.round(pw), Math.round(ph))
      if (texFilled) drawQuad(IDENTITY)
    }
  }
  requestAnimationFrame(paint)
}

// ---- reading pixels back -------------------------------------------------------------------------------------------
const c2 = new OffscreenCanvas(4, 4).getContext('2d', { willReadFrequently: true })
// The <video>'s frame through a 2D canvas: { w, h, data }.
function grab2d(v) {
  const w = v.videoWidth, h = v.videoHeight
  if (c2.canvas.width !== w || c2.canvas.height !== h) { c2.canvas.width = w; c2.canvas.height = h }
  c2.drawImage(v, 0, 0)
  return { w, h, data: c2.getImageData(0, 0, w, h).data }
}
// The same frame through a WebGL texture and a framebuffer.
function grabGl(v) {
  const w = v.videoWidth, h = v.videoHeight, t = gl.createTexture(), fb = gl.createFramebuffer(), data = new Uint8Array(w * h * 4)
  gl.bindTexture(gl.TEXTURE_2D, t); gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, v)
  gl.bindFramebuffer(gl.FRAMEBUFFER, fb); gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0)
  const complete = gl.checkFramebufferStatus(gl.FRAMEBUFFER) === gl.FRAMEBUFFER_COMPLETE
  if (complete) gl.readPixels(0, 0, w, h, gl.RGBA, gl.UNSIGNED_BYTE, data)
  gl.bindFramebuffer(gl.FRAMEBUFFER, null); gl.deleteFramebuffer(fb); gl.deleteTexture(t)
  return { w, h, data, complete }
}
const at = (f, x, y) => { const i = (y * f.w + x) * 4; return [f.data[i], f.data[i + 1], f.data[i + 2], f.data[i + 3]] }
// How much a picture varies: the number of distinct luma values over a grid of samples, and their mean.
function spread(f) {
  const seen = new Set(); let sum = 0, n = 0
  for (let y = 4; y < f.h; y += Math.max(1, f.h >> 5)) for (let x = 4; x < f.w; x += Math.max(1, f.w >> 5)) {
    const [r, g, b] = at(f, x, y), l = Math.round(0.299 * r + 0.587 * g + 0.114 * b); seen.add(l); sum += l; n++
  }
  return { distinct: seen.size, mean: sum / n }
}
// The test pattern's frame counter (the top eighth: 16 blocks, the highest bit leftmost).
function counter(f) { let n = 0; for (let bit = 0; bit < 16; bit++) if (at(f, Math.floor((15 - bit + 0.5) * f.w / 16), f.h >> 4)[0] > 127) n |= 1 << bit; return n }
const BARS = [[255, 255, 255], [255, 255, 0], [0, 255, 255], [0, 255, 0], [255, 0, 255], [255, 0, 0], [0, 0, 255], [0, 0, 0]]
const barsOk = (f) => BARS.every((c, i) => { const p = at(f, Math.floor((i + 0.5) * f.w / 8), f.h - 8); return c.every((v, k) => Math.abs(p[k] - v) <= 2) && p[3] === 255 })
// Frames a <video> presents in `ms`.
function countFrames(v, ms) {
  return new Promise((resolve) => {
    let n = 0, live = true; const cb = () => { if (!live) return; n++; v.requestVideoFrameCallback(cb) }
    v.requestVideoFrameCallback(cb); setTimeout(() => { live = false; resolve(n) }, ms)
  })
}
async function playing(stream) {
  const v = document.createElement('video'); v.muted = true; v.playsInline = true; v.srcObject = stream
  await timeout(v.play(), 10000, 'play() (the first frame)')
  return v
}

async function run() {
  const md = navigator.mediaDevices
  check('API shape', typeof md?.getUserMedia === 'function' && typeof MediaStream === 'function' && typeof MediaStreamTrack === 'function' && 'srcObject' in HTMLVideoElement.prototype &&
    typeof HTMLVideoElement.prototype.requestVideoFrameCallback === 'function' && md.getSupportedConstraints().width === true && md.getSupportedConstraints().facingMode === true)
  const status = await navigator.permissions.query({ name: 'camera' }); const before = status.state; let changed = 0; status.onchange = () => changed++
  const devBefore = (await md.enumerateDevices()).filter((d) => d.kind === 'videoinput')
  check('permission and devices before', ['prompt', 'granted'].includes(before) && (before === 'granted' ? devBefore.length >= 1 : devBefore.every((d) => d.label === '')),
    `permission ${before}, ${devBefore.length} camera(s)${devBefore.length ? ', label "' + devBefore[0].label + '"' : ''}`)

  const stream = await timeout(md.getUserMedia({ video: true }), 60000, 'getUserMedia (the permission prompt)')
  const track = stream.getVideoTracks()[0], set = track?.getSettings() ?? {}
  check('getUserMedia resolves', stream.active && stream.getTracks().length === 1 && track.readyState === 'live' && track.kind === 'video' && set.width > 0 && set.height > 0 && set.frameRate > 0,
    `${set.width}x${set.height} at ${set.frameRate} fps, facing ${set.facingMode}, "${track?.label}"`)
  const devAfter = (await md.enumerateDevices()).filter((d) => d.kind === 'videoinput')
  check('permission and devices after', status.state === 'granted' && (before === 'granted' || changed === 1) && devAfter.length >= 1 && devAfter.every((d) => d.label !== '' && d.deviceId !== ''),
    `${status.state}, change events ${changed}, ${devAfter.map((d) => `"${d.label}"`).join(', ')}`)
  for (const d of devAfter) { const c = d.getCapabilities(); log(`  ${d.label}: ${c.width.min}-${c.width.max} x ${c.height.min}-${c.height.max}, up to ${c.frameRate.max} fps`) }

  const t0 = performance.now(), v = await playing(stream)
  check('a <video> plays the stream', v.videoWidth === set.width && v.videoHeight === set.height && v.readyState === 4 && !v.paused, `${v.videoWidth}x${v.videoHeight}, first frame after ${Math.round(performance.now() - t0)} ms`)
  shown = v; v.requestVideoFrameCallback(function cb() { texFrames++; v.requestVideoFrameCallback(cb) })

  const n = await countFrames(v, 2000), rate = n / 2
  check('frames keep coming at about the track\'s rate', rate > set.frameRate * 0.6 && rate < set.frameRate * 1.4, `${rate.toFixed(1)} fps of ${set.frameRate}`)

  const a = grab2d(v), sa = spread(a)
  check('drawImage(video) gives a picture', a.data.length === a.w * a.h * 4 && sa.distinct > 3 && at(a, 1, 1)[3] === 255, `${sa.distinct} luma values over the samples, mean ${sa.mean.toFixed(0)}`)

  // The same frame both ways: paused, the element holds one frame.
  v.pause(); const held = grab2d(v), viaGl = grabGl(v); v.play()
  // WebGL's rows are bottom-up in readPixels: row y of the texture is row y of the upload, so the top row comes first.
  let diff = 0, worst = 0
  for (let y = 2; y < held.h; y += 7) for (let x = 2; x < held.w; x += 7) { const p = at(held, x, y), q = at(viaGl, x, y); for (let k = 0; k < 3; k++) { const d = Math.abs(p[k] - q[k]); if (d > worst) worst = d; diff += d } }
  check('texImage2D(video) gives WebGL the same picture', viaGl.complete && worst === 0, `largest channel difference ${worst} over a grid of samples`)

  if (pattern) {
    const c0 = counter(held); await sleep(250); const c1 = counter(grab2d(v))
    check('the test pattern: bars in place, the frame counter runs', barsOk(held) && ((c1 - c0) & 0xffff) > 0 && ((c1 - c0) & 0xffff) < 60, `counter ${c0} -> ${c1}`)
  }

  track.enabled = false; const off = grab2d(v), so = spread(off)
  track.enabled = true; await sleep(100); const on = spread(grab2d(v))
  check('enabled = false is black', so.distinct === 1 && so.mean === 0 && at(off, 5, 5)[3] === 255 && on.distinct > 3, `off: mean ${so.mean}, on again: ${on.distinct} luma values`)

  // Counted from here, not from the first open: the system may pause and resume the app once more as its permission
  // dialog leaves, and the camera is opened again with the resume.
  const opens = native().opens
  const second = await md.getUserMedia({ video: true }), copy = track.clone()
  let refused = ''
  try { const other = set.width === 320 ? 640 : 320; (await md.getUserMedia({ video: { deviceId: { exact: set.deviceId }, width: { exact: other } } })).getTracks().forEach((t) => t.stop()) } catch (e) { refused = e.name + ':' + e.constraint }
  check('a second getUserMedia and a clone share the camera', native().opens === opens && native().live === 3 && copy.readyState === 'live' && second.getVideoTracks()[0].getSettings().width === set.width && refused === 'OverconstrainedError:width',
    `opened ${native().opens - opens} more time(s), ${native().live} live tracks, another size: ${refused}`)
  second.getTracks()[0].stop(); copy.stop()

  if (devAfter.length > 1) {
    const other = devAfter.find((d) => d.deviceId !== set.deviceId)
    try {
      const s2 = await md.getUserMedia({ video: { deviceId: { exact: other.deviceId } } }), v2 = await playing(s2)
      const [n1, n2] = await Promise.all([countFrames(v, 1000), countFrames(v2, 1000)]), p2 = spread(grab2d(v2))
      check('two cameras at once', n1 > 5 && n2 > 5 && p2.distinct > 3 && native().live === 2, `"${s2.getVideoTracks()[0].label}": ${n1} and ${n2} frames in a second`)
      s2.getTracks()[0].stop(); v2.srcObject = null
    } catch (e) { check('two cameras at once', false, `${e.name}: ${e.message}`) }
  }

  let inactive = 0; stream.oninactive = () => inactive++
  track.stop(); await sleep(200)
  const end = native()
  check('stop() ends the tracks and closes the camera', track.readyState === 'ended' && !stream.active && inactive === 1 && end.live === 0, `live ${end.live}, inactive events ${inactive}`)
  shown = null; v.srcObject = null; texFilled = false
}

// ---- on a headset: the picture on a panel in an immersive session ---------------------------------------------
function mul(a, b) { const o = new Float32Array(16); for (let c = 0; c < 4; c++) for (let r = 0; r < 4; r++) o[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3]; return o }
async function immersive(v) {
  const mode = (await navigator.xr.isSessionSupported('immersive-ar')) ? 'immersive-ar' : 'immersive-vr'
  const session = await navigator.xr.requestSession(mode)
  await gl.makeXRCompatible()
  session.updateRenderState({ baseLayer: new XRWebGLLayer(session, gl) })
  const space = await session.requestReferenceSpace('local')
  inXr = true
  session.addEventListener('end', () => { inXr = false; log('xr: session ended') })
  log(`xr: ${mode} session`)
  // a panel 1 m wide, 1.5 m in front, at the camera's aspect ratio
  const a = v.videoWidth / v.videoHeight, model = new Float32Array([0.5, 0, 0, 0, 0, 0.5 / a, 0, 0, 0, 0, 1, 0, 0, 0, -1.5, 1])
  const frameModel = new Float32Array([0.53, 0, 0, 0, 0, 0.5 / a + 0.03, 0, 0, 0, 0, 1, 0, 0, 0, -1.5, 1])  // the border, 3 cm wider all round
  let displayFrames = 0, last = performance.now(), lastTex = texFrames, reports = 0
  const frame = (t, f) => {
    session.requestAnimationFrame(frame)
    const pose = f.getViewerPose(space), layer = session.renderState.baseLayer
    if (!pose) return
    upload(v)
    gl.bindFramebuffer(gl.FRAMEBUFFER, layer.framebuffer); gl.disable(gl.SCISSOR_TEST); gl.disable(gl.DEPTH_TEST)
    gl.clearColor(0, 0, 0, 0); gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT)
    for (const view of pose.views) {
      const vp = layer.getViewport(view); gl.viewport(vp.x, vp.y, vp.width, vp.height)
      const vpm = mul(view.projectionMatrix, view.transform.inverse.matrix)
      drawQuad(mul(vpm, frameModel), border())
      if (texFilled) drawQuad(mul(vpm, model))
    }
    displayFrames++
    const now = performance.now()
    if (now - last >= 2000) {
      const cam = (texFrames - lastTex) * 1000 / (now - last), disp = displayFrames * 1000 / (now - last)
      log(`xr: camera ${cam.toFixed(1)} fps, display ${disp.toFixed(1)} fps, upload ${(uploadMs / Math.max(1, uploads)).toFixed(2)} ms a frame`)
      if (++reports === 2) { const want = v.srcObject.getVideoTracks()[0].getSettings().frameRate; log(`${cam > want * 0.6 ? 'PASS' : 'FAIL'} frames keep coming in the XR session (${cam.toFixed(1)} fps of ${want})`); log('XR READY') }
      displayFrames = 0; last = now; lastTex = texFrames; uploadMs = 0; uploads = 0
    }
  }
  session.requestAnimationFrame(frame)
}

paint()
try { await run() } catch (e) { check('run', false, `${e?.name}: ${e?.message ?? e}`) }
const ok = results.length > 0 && results.every(Boolean)
log(`${ok ? 'PASS' : 'FAIL'} ${results.filter(Boolean).length}/${results.length}`)
state = ok ? 'pass' : 'fail'
log(ok ? 'READY' : 'FAILED')
// The live picture from here on (a fresh getUserMedia, at a size worth looking at).
try {
  const s = await navigator.mediaDevices.getUserMedia({ video: { width: 1280, height: 960 } }), v = await playing(s)
  globalThis.__helloCamera = s
  const set = s.getVideoTracks()[0].getSettings()
  v.requestVideoFrameCallback(function cb() { texFrames++; v.requestVideoFrameCallback(cb) })
  shown = v
  log(`live: ${set.width}x${set.height} at ${set.frameRate} fps`)
  setInterval(() => { if (!inXr && uploads) { log(`live: upload ${(uploadMs / uploads).toFixed(2)} ms a frame over ${uploads} frames`); uploadMs = 0; uploads = 0 } }, 5000)
  const flat = location.search.includes('flat') || !navigator.xr || !((await navigator.xr.isSessionSupported('immersive-ar')) || (await navigator.xr.isSessionSupported('immersive-vr')))
  if (!flat) await immersive(v)
} catch (e) { log(`live: ${e?.name}: ${e?.message ?? e}`) }
