// hello-shared: Quest Browser's experimental shared space (host.json xr.sharedSpaces): one origin and one id for
// every headset in the room that runs this app. Headsets only: the desktop hosts have no shared space.
//  1. the `shared` feature is granted
//  2. requestReferenceSpace('shared') gives an XRSharedReferenceSpace whose UUId is '' at first
//  3. the space settles: its UUId is set within 40 s. Alone in the room this headset makes the space (no reset
//     event); with another headset already running this app it joins that one (a reset, as the origin moves)
//  4. the viewer has a pose in the shared space
// Then it reports once every five seconds: the UUId and where this headset is in the shared space. On two headsets
// in one room the UUId is the same, and a headset held where the other's square is reads about 0,0,0.
// A square a third of a metre wide lies on the floor at the shared space's origin: grey while the checks run, green
// when all pass, red otherwise. Two headsets see it in the same place.
// The log ends with "hello-shared: PASS n/n" (or FAIL) and READY, then the reports.
const log = (m) => console.log('hello-shared: ' + m)
const results = []
const check = (name, ok, detail = '') => { results.push(!!ok); log(`${ok ? 'PASS' : 'FAIL'} ${name}${detail ? ' (' + detail + ')' : ''}`) }
const sleep = (ms) => new Promise((r) => setTimeout(r, ms))
const timeout = (p, ms, what) => { let t; return Promise.race([p, new Promise((_, r) => { t = setTimeout(() => r(new Error(what + ' timed out')), ms) })]).finally(() => clearTimeout(t)) }
const fmt = (p) => (p ? p.map((v) => v.toFixed(3)).join(',') : 'none')
const dist = (a, b) => Math.hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2])

// ---- the session, and a square drawn at each marked space (grey while the checks run, then green or red) ----
const canvas = document.createElement('canvas'); document.body.appendChild(canvas)
const gl = canvas.getContext('webgl2', { xrCompatible: true })
const mode = (await navigator.xr.isSessionSupported('immersive-ar')) ? 'immersive-ar' : 'immersive-vr'
const session = await navigator.xr.requestSession(mode, { optionalFeatures: ['shared', 'local-floor'] })
session.updateRenderState({ baseLayer: new XRWebGLLayer(session, gl) })
const local = await session.requestReferenceSpace('local-floor')
const granted = session.enabledFeatures ?? []
log(`${mode} session, features ${granted.join(',')}`)
const prog = gl.createProgram()
for (const [type, src] of [[gl.VERTEX_SHADER, `#version 300 es
in vec2 p; uniform mat4 m; uniform float flat; void main() { gl_Position = m * (flat > 0.5 ? vec4(p.x, 0.0, p.y, 1.0) : vec4(p, 0.0, 1.0)); }`], [gl.FRAGMENT_SHADER, `#version 300 es
precision mediump float; uniform vec4 c; out vec4 o; void main() { o = c; }`]]) { const s = gl.createShader(type); gl.shaderSource(s, src); gl.compileShader(s); gl.attachShader(prog, s) }
gl.bindAttribLocation(prog, 0, 'p'); gl.linkProgram(prog)
const uM = gl.getUniformLocation(prog, 'm'), uC = gl.getUniformLocation(prog, 'c'), uFlat = gl.getUniformLocation(prog, 'flat')
const vao = gl.createVertexArray(); gl.bindVertexArray(vao)
gl.bindBuffer(gl.ARRAY_BUFFER, gl.createBuffer()); gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-0.5, -0.5, 0.5, -0.5, -0.5, 0.5, 0.5, 0.5]), gl.STATIC_DRAW)
gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 0)
const mul = (a, b) => { const o = new Float32Array(16); for (let c = 0; c < 4; c++) for (let r = 0; r < 4; r++) o[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3]; return o }
const scaled = (m, s) => { const o = new Float32Array(m); for (let i = 0; i < 12; i++) o[i] *= s; return o }
let state = 'running'
const colour = () => (state === 'pass' ? [0.1, 0.8, 0.25, 1] : state === 'fail' ? [0.9, 0.15, 0.2, 1] : [0.6, 0.6, 0.65, 1])
const marks = new Map()   // XRSpace -> { size, flat }: a square of `size` metres, upright in the space or flat on its floor
const pending = []        // work for the next frame (anchors are made, and poses read, inside one)
const inFrame = (f) => new Promise((resolve, reject) => pending.push((frame) => { try { resolve(f(frame)) } catch (e) { reject(e) } }))
session.requestAnimationFrame(function tick(t, frame) {
  session.requestAnimationFrame(tick)
  const layer = session.renderState.baseLayer, viewer = frame.getViewerPose(local)
  gl.bindFramebuffer(gl.FRAMEBUFFER, layer.framebuffer); gl.disable(gl.DEPTH_TEST); gl.clearColor(0, 0, 0, 0); gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT)
  if (viewer) {
    gl.useProgram(prog); gl.bindVertexArray(vao); gl.uniform4fv(uC, colour())
    for (const view of viewer.views) {
      const vp = layer.getViewport(view); gl.viewport(vp.x, vp.y, vp.width, vp.height)
      const viewProj = mul(view.projectionMatrix, view.transform.inverse.matrix)
      for (const [space, { size, flat }] of marks) {
        const pose = frame.getPose(space, local); if (!pose) continue
        gl.uniform1f(uFlat, flat ? 1 : 0); gl.uniformMatrix4fv(uM, false, mul(viewProj, scaled(pose.transform.matrix, size))); gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4)
      }
    }
  }
  for (const p of pending.splice(0)) p(frame)
})
const positionOf = (space) => inFrame((frame) => { const p = frame.getPose(space, local); return p ? [p.transform.position.x, p.transform.position.y, p.transform.position.z] : null })
// A pose that may take a moment (an anchor just loaded from storage is located a few frames later).
async function located(space, ms = 5000) { const end = performance.now() + ms; let p = null; while (performance.now() < end && !(p = await positionOf(space))) await sleep(100); return p }
function finish() {
  const ok = results.length > 0 && results.every(Boolean)
  state = ok ? 'pass' : 'fail'
  log(`${ok ? 'PASS' : 'FAIL'} ${results.filter(Boolean).length}/${results.length}`)
  log(ok ? 'READY' : 'FAILED')
}

let space = null, resets = 0
async function run() {
  check('the shared feature is granted', granted.includes('shared'), granted.includes('shared') ? '' : 'this host has no shared space (a headset with xr.sharedSpaces, online, with Enhanced Spatial Services on)')
  if (!granted.includes('shared')) return
  space = await session.requestReferenceSpace('shared')
  space.addEventListener('reset', () => { resets++; log(`reset: the origin moved onto the room's space, UUId ${space.UUId}`) })
  check("requestReferenceSpace('shared') gives a shared space, its UUId empty at first", typeof XRSharedReferenceSpace === 'function' && space instanceof XRSharedReferenceSpace && space.UUId === '', `"${space.UUId}"`)
  marks.set(space, { size: 0.33, flat: true })
  const t0 = performance.now()
  while (performance.now() - t0 < 40000 && space.UUId === '') await sleep(250)
  const how = resets ? 'joined the space another headset made' : 'made the space (no other headset heard)'
  check('the space settles: a UUId is set', /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/.test(space.UUId), `${space.UUId || 'none'} after ${((performance.now() - t0) / 1000).toFixed(1)} s: ${how}`)
  const p = await inFrame((frame) => frame.getViewerPose(space))
  check('the viewer has a pose in the shared space', !!p, p ? fmt([p.transform.position.x, p.transform.position.y, p.transform.position.z]) : 'none')
}
try { await run() } catch (e) { check('run', false, `${e?.name}: ${e?.message ?? e}`) }
finish()
if (space) setInterval(async () => {
  const p = await inFrame((frame) => frame.getViewerPose(space))
  log(`shared space ${space.UUId || '(none)'}: this headset at ${p ? fmt([p.transform.position.x, p.transform.position.y, p.transform.position.z]) : 'no pose'}, ${resets} reset(s)`)
}, 5000)
