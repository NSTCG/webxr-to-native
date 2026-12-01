// hello-video: a <video> that plays a file (host.json video.elements): WebM with VP9 or VP8, decoded by the
// platform's hardware decoder where there is one (a Quest) and by libvpx otherwise; the log says which.
// The clip, assets/bars.webm (host/tests/video_test.cpp says how it is made): five bars, black, white, red, green
// and blue, under a strip that is 0x20, 0x60, 0xA0 then 0xE0 grey for half a second each; 128x72, 24 fps, 2 s.
// assets/tone.webm is its first second in VP8 with a 440 Hz tone beside it (Vorbis); assets/bars-720p.webm is the
// same picture at 1280x720 and 30 fps, a size a hardware decoder takes (a Quest's refuses 128x72).
//  1. canPlayType answers for WebM as pages ask it, and not for MP4
//  2. setting src loads the video: metadata, the first frame, paused
//  3. the colours are the clip's: black is black and white is white (studio range stretched), the primaries pure
//  4. texImage2D(video) gives WebGL the same picture as drawImage
//  5. a seek while paused brings the frame at its time; seeking then seeked fire
//  6. playing: frames keep coming at the clip's rate, the clock runs at real time
//  7. at the end: ended fires, paused; play() starts over
//  8. loop goes around instead of ending
//  9. two elements with one src are two playbacks
// 10. a video with sound (VP8 and Vorbis) plays through unmuted, at the sound's pace
// 11. a file that is not there: error fires, play() rejects
// 12. the 720p clip plays, its colours and its frames in place: by the hardware decoder where there is one
// Then the clip, looping, inside a border that is green when all pass and red otherwise; the log ends with
// "hello-video: PASS n/n" (or FAIL) and READY. Where the host has an immersive session (a headset, which shows
// nothing of a page outside one) the page enters it and puts the picture on a panel in front of the wearer, logging
// the video's rate inside the session ("XR READY"); elsewhere, or with "?flat" as the page's query, it fills the canvas.
const log = (m) => console.log('hello-video: ' + m)
const results = []
const check = (name, ok, detail = '') => { results.push(!!ok); log(`${ok ? 'PASS' : 'FAIL'} ${name}${detail ? ' (' + detail + ')' : ''}`) }
const sleep = (ms) => new Promise((r) => setTimeout(r, ms))
const timeout = (p, ms, what) => { let t; return Promise.race([p, new Promise((_, r) => { t = setTimeout(() => r(new Error(what + ' timed out')), ms) })]).finally(() => clearTimeout(t)) }
const once = (el, type, ms = 5000) => timeout(new Promise((r) => el.addEventListener(type, r, { once: true })), ms, `'${type}'`)
const SRC = '/assets/bars.webm', TONE = '/assets/tone.webm', BIG = '/assets/bars-720p.webm'
// Which decoder plays an element, from the host (not a web API): "MediaCodec c2.qti.vp9.decoder", "libvpx VP9".
const decoderOf = (v) => { const st = globalThis.__native?.video?.stats?.(v.__vstate?.handle); return st ? `${st.decoder}${st.hardware ? ', hardware' : ', software'}` : 'unknown' }

let state = 'running', shown = null, shownRate = 24  // what the canvas shows: the border's colour, the <video> to draw and its frame rate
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
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST)
gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE)
let texFrames = 0, texSeen = -1, texFilled = false, uploadMs = 0, uploads = 0
// The <video>'s newest frame into the texture, once per video frame (the frame callback counts them).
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
const nearRgb = (p, c, tol) => c.every((v, k) => Math.abs(p[k] - v) <= tol) && p[3] === 255
const BARS = [[0, 0, 0], [255, 255, 255], [255, 0, 0], [0, 255, 0], [0, 0, 255]]
// (positions on the 128x72 clip; the 720p one is the same picture ten times the size)
const scale = (f) => f.w / 128
const bars = (f) => BARS.map((_, i) => at(f, (13 + i * 26) * scale(f), 48 * scale(f)))
const barsOk = (f, tol = 8) => bars(f).every((p, i) => nearRgb(p, BARS[i], tol))
// The strip's grey says which half second a frame is from.
const strip = (f) => at(f, 64 * scale(f), 6 * scale(f))[0]
const stripIs = (f, grey, tol = 8) => { const p = at(f, 64 * scale(f), 6 * scale(f)); return nearRgb(p, [grey, grey, grey], tol) }
// Frames a <video> presents in `ms`.
function countFrames(v, ms) {
  return new Promise((resolve) => {
    let n = 0, live = true; const cb = () => { if (!live) return; n++; v.requestVideoFrameCallback(cb) }
    v.requestVideoFrameCallback(cb); setTimeout(() => { live = false; resolve(n) }, ms)
  })
}

async function run() {
  const probe = document.createElement('video')
  const can = (t) => probe.canPlayType(t)
  check('canPlayType', can('video/webm') === 'maybe' && can('video/webm; codecs="vp9"') === 'probably' && can('video/webm; codecs="vp8, vorbis"') === 'probably' &&
    can('video/webm; codecs="vp09.00.10.08"') === 'probably' && can('video/mp4') === '' && can('video/mp4; codecs="avc1.42E01E"') === '',
    `webm "${can('video/webm')}", vp9 "${can('video/webm; codecs="vp9"')}", vp8+vorbis "${can('video/webm; codecs="vp8, vorbis"')}", vp09.* "${can('video/webm; codecs="vp09.00.10.08"')}", mp4 "${can('video/mp4')}"`)

  const v = document.createElement('video'); v.muted = true; v.playsInline = true
  const seen = []; for (const t of ['loadedmetadata', 'loadeddata', 'canplay', 'play', 'playing', 'pause', 'seeking', 'seeked', 'ended', 'error']) v.addEventListener(t, () => seen.push(t))
  const t0 = performance.now()
  v.src = SRC
  await once(v, 'canplay')
  check('src loads the video', v.videoWidth === 128 && v.videoHeight === 72 && Math.abs(v.duration - 2) < 0.05 && v.readyState === 4 && v.paused && v.currentTime === 0 &&
    seen.join() === 'loadedmetadata,loadeddata,canplay', `${v.videoWidth}x${v.videoHeight}, ${v.duration.toFixed(3)} s, loaded in ${Math.round(performance.now() - t0)} ms, events ${seen.join(' ')}`)
  log(`decoder: ${decoderOf(v)}`)
  shown = v; v.requestVideoFrameCallback(function cb() { texFrames++; v.requestVideoFrameCallback(cb) }); texFrames++

  const first = grab2d(v)
  check('the colours are the clip\'s', barsOk(first) && stripIs(first, 0x20), `bars ${bars(first).map((p) => p.slice(0, 3).join(' ')).join(' | ')}, strip ${strip(first)}`)

  const viaGl = grabGl(v); let worst = 0
  for (let y = 1; y < first.h; y += 5) for (let x = 1; x < first.w; x += 5) { const p = at(first, x, y), q = at(viaGl, x, y); for (let k = 0; k < 4; k++) worst = Math.max(worst, Math.abs(p[k] - q[k])) }
  check('texImage2D(video) gives WebGL the same picture', viaGl.complete && worst === 0, `largest channel difference ${worst} over a grid of samples`)

  seen.length = 0
  const s0 = performance.now()
  v.currentTime = 1.2
  const wasSeeking = v.seeking, clockAtOnce = v.currentTime
  await once(v, 'seeked')
  const sought = grab2d(v), took = performance.now() - s0
  check('a seek while paused brings its frame', stripIs(sought, 0xA0) && barsOk(sought) && wasSeeking && !v.seeking && v.paused && Math.abs(clockAtOnce - 1.2) < 0.001 && Math.abs(v.currentTime - 1.2) < 0.001 && seen.join() === 'seeking,seeked',
    `strip ${strip(sought)} at ${v.currentTime.toFixed(3)} s after ${took.toFixed(0)} ms, events ${seen.join(' ')}`)
  v.currentTime = 0.6; await once(v, 'seeked'); const back = grab2d(v)
  check('a seek back too', stripIs(back, 0x60), `strip ${strip(back)}`)

  v.currentTime = 0; await once(v, 'seeked'); seen.length = 0
  const p0 = performance.now(); await timeout(v.play(), 5000, 'play()')
  const [n] = await Promise.all([countFrames(v, 1000), sleep(1000)])
  const clock = v.currentTime, wall = (performance.now() - p0) / 1000, mid = grab2d(v)
  check('playing: frames at the clip\'s rate, the clock at real time', n >= 18 && n <= 27 && Math.abs(clock - wall) < 0.15 && !v.paused && seen.join() === 'play,playing' && (stripIs(mid, 0x60) || stripIs(mid, 0xA0)),
    `${n} frames in a second (24 fps), clock ${clock.toFixed(2)} s after ${wall.toFixed(2)} s, strip ${strip(mid)}`)

  await once(v, 'ended', 4000)
  const end = grab2d(v)
  check('at the end: ended, paused, the last frame', v.ended && v.paused && Math.abs(v.currentTime - v.duration) < 0.05 && stripIs(end, 0xE0) && seen.slice(-2).join() === 'pause,ended', `at ${v.currentTime.toFixed(3)} s, strip ${strip(end)}, events ${seen.join(' ')}`)
  await v.play(); await sleep(150)
  check('play() at the end starts over', !v.ended && !v.paused && v.currentTime < 0.6 && stripIs(grab2d(v), 0x20), `at ${v.currentTime.toFixed(2)} s`)

  v.loop = true; seen.length = 0
  await sleep(2600)  // more than one length of the clip
  check('loop goes around', !v.paused && !v.ended && !seen.includes('ended') && v.currentTime < v.duration, `still playing, at ${v.currentTime.toFixed(2)} s, events ${seen.join(' ') || 'none'}`)

  const w = document.createElement('video'); w.muted = true; w.src = SRC
  await once(w, 'canplay')
  w.currentTime = 1.7; await once(w, 'seeked')
  v.pause(); v.currentTime = 0.2; await once(v, 'seeked')
  const fv = grab2d(v), tv = v.currentTime; const fw = grab2d(w)
  log(`second element's decoder: ${decoderOf(w)}`)
  await w.play(); await sleep(200)
  check('two elements with one src are two playbacks', stripIs(fv, 0x20) && stripIs(fw, 0xE0) && v.paused && !w.paused && v.currentTime === tv && w.currentTime > 1.7,
    `one paused at ${v.currentTime.toFixed(2)} s (strip ${strip(fv)}), one playing at ${w.currentTime.toFixed(2)} s (strip ${strip(fw)})`)
  w.pause(); w.removeAttribute('src'); w.load()

  // Sound: the element is not muted, so its audio track is decoded and played, and the picture follows its clock.
  const t = document.createElement('video'); t.volume = 0.2; const tSeen = []
  for (const e of ['playing', 'ended', 'error']) t.addEventListener(e, () => tSeen.push(e))
  t.src = TONE
  try {
    const a0 = performance.now(); await timeout(t.play(), 5000, 'play() of the clip with sound')
    await sleep(500); const half = t.currentTime, mid = grab2d(t)
    await once(t, 'ended', 4000)
    const wall = (performance.now() - a0) / 1000
    check('a video with sound plays through unmuted', t.duration > 0.95 && t.duration < 1.05 && half > 0.3 && half < 0.7 && barsOk(mid, 12) && t.ended && wall > 0.9 && wall < 1.6 && tSeen.join() === 'playing,ended',
      `${decoderOf(t)}; ${t.duration.toFixed(2)} s played in ${wall.toFixed(2)} s, at ${half.toFixed(2)} s after half a second, events ${tSeen.join(' ')}`)
  } catch (e) { check('a video with sound plays through unmuted', false, `${e?.name}: ${e?.message ?? e}; ${t.error?.message ?? ''}`) }
  t.removeAttribute('src'); t.load()

  const bad = document.createElement('video'); let errored = false; bad.addEventListener('error', () => { errored = true })
  bad.src = '/assets/nothing-here.webm'
  let rejected = ''; try { await bad.play() } catch (e) { rejected = e.name }
  check('a file that is not there', errored && rejected === 'NotSupportedError' && bad.paused && bad.readyState === 0 && bad.error?.code === 4, `play() rejected with ${rejected || 'nothing'}: ${bad.error?.message}`)

  // A size a hardware decoder takes. The checks are the same whichever decoder plays it; the log says which did.
  const big = document.createElement('video'); big.muted = true; big.playsInline = true
  try {
    const b0 = performance.now()
    big.src = BIG
    await once(big, 'canplay', 10000)
    const loadMs = performance.now() - b0, f0 = grab2d(big)
    big.currentTime = 1.2; await once(big, 'seeked'); const f1 = grab2d(big)
    big.currentTime = 0; await once(big, 'seeked')
    await timeout(big.play(), 5000, 'play() of the 720p clip')
    const [n] = await Promise.all([countFrames(big, 1000), sleep(1000)]), q = big.getVideoPlaybackQuality()
    check('the 720p clip plays', big.videoWidth === 1280 && big.videoHeight === 720 && barsOk(f0) && stripIs(f0, 0x20) && barsOk(f1) && stripIs(f1, 0xA0) && n >= 24 && n <= 33,
      `${decoderOf(big)}; loaded in ${loadMs.toFixed(0)} ms, ${n} frames in a second (30 fps), ${q.droppedVideoFrames} passed over, bars ${bars(f0).map((p) => p.slice(0, 3).join(' ')).join(' | ')}, strips ${strip(f0)} and ${strip(f1)}`)
    // the picture from here on
    v.pause(); big.loop = true
    big.requestVideoFrameCallback(function cb() { texFrames++; big.requestVideoFrameCallback(cb) })
    shown = big; shownRate = 30; texFilled = false
  } catch (e) { check('the 720p clip plays', false, `${e?.name}: ${e?.message ?? e}; ${big.error?.message ?? ''}`); v.loop = true; await v.play() }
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
  // a panel 1 m wide, 1.5 m in front, at the video's aspect ratio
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
      const vid = (texFrames - lastTex) * 1000 / (now - last), disp = displayFrames * 1000 / (now - last)
      const q = v.getVideoPlaybackQuality()
      log(`xr: video ${vid.toFixed(1)} fps, display ${disp.toFixed(1)} fps, upload ${(uploadMs / Math.max(1, uploads)).toFixed(2)} ms a frame, ${q.droppedVideoFrames} of ${q.totalVideoFrames} frames passed over, ${decoderOf(v)}`)
      if (++reports === 2) { log(`${vid > shownRate * 0.75 ? 'PASS' : 'FAIL'} frames keep coming in the XR session (${vid.toFixed(1)} fps of ${shownRate})`); log('XR READY') }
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
// The clip, looping, from here on.
try {
  const flat = location.search.includes('flat') || !navigator.xr || !((await navigator.xr.isSessionSupported('immersive-ar')) || (await navigator.xr.isSessionSupported('immersive-vr')))
  if (!flat && shown) await immersive(shown)
} catch (e) { log(`live: ${e?.name}: ${e?.message ?? e}`) }
