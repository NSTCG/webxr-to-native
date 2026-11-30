// hello-anchors: the WebXR `anchors` feature, in one launch of an immersive session.
//  1. the feature is granted, and XRFrame.createAnchor is there
//  2. createAnchor resolves with an XRAnchor (two of them, a metre apart, a metre in front at chest height)
//  3. each is tracked where it was made (its anchorSpace has a pose there)
//  4. frame.trackedAnchors lists both
//  5. a few seconds on they are still where they were made (the session's origin may drift; an anchor does not)
//  6. delete() takes an anchor off trackedAnchors and its space gives no pose any more
//  7. createAnchor without a pose or a space rejects
// A square is drawn at each anchor: grey while the checks run, green when all pass, red otherwise. The second anchor
// is left in place at the end, to walk around. The log ends with "hello-anchors: PASS n/n" (or FAIL) and READY.
const log = (m) => console.log('hello-anchors: ' + m)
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
const session = await navigator.xr.requestSession(mode, { optionalFeatures: ['anchors', 'local-floor'] })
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

async function run() {
  check('the anchors feature is granted', granted.includes('anchors') && typeof XRAnchor === 'function' && typeof XRFrame.prototype.createAnchor === 'function', granted.join(','))
  const at = [[-0.5, 1.2, -1], [0.5, 1.2, -1]]
  const t0 = performance.now()
  const made = []
  for (const [x, y, z] of at) made.push(await timeout(inFrame((f) => f.createAnchor(new XRRigidTransform({ x, y, z }), local)), 10000, 'createAnchor'))
  check('createAnchor resolves with an XRAnchor', made.every((a) => a instanceof XRAnchor && a.anchorSpace), `${Math.round(performance.now() - t0)} ms for two`)
  for (const a of made) marks.set(a.anchorSpace, { size: 0.15 })
  const first = [await located(made[0].anchorSpace), await located(made[1].anchorSpace)]
  check('each is tracked where it was made', first.every((p, i) => p && dist(p, at[i]) < 0.03), `${fmt(first[0])} and ${fmt(first[1])}`)
  check('trackedAnchors lists both', await inFrame((f) => f.trackedAnchors.size === 2 && made.every((a) => f.trackedAnchors.has(a))))
  await sleep(3000)
  const later = [await positionOf(made[0].anchorSpace), await positionOf(made[1].anchorSpace)]
  check('three seconds on they are a metre apart still', later[0] && later[1] && Math.abs(dist(later[0], later[1]) - 1) < 0.02, `${later[0] && later[1] ? dist(later[0], later[1]).toFixed(3) : '?'} m`)
  const gone = made[0]; marks.delete(gone.anchorSpace)
  await inFrame(() => gone.delete())
  const after = await inFrame((f) => ({ size: f.trackedAnchors.size, has: f.trackedAnchors.has(gone) }))
  let pose = 'a pose'
  try { pose = (await positionOf(gone.anchorSpace)) ? 'a pose' : 'no pose' } catch (e) { pose = e.name }
  check('delete() takes it off trackedAnchors, and its space is located no more', after.size === 1 && !after.has && pose !== 'a pose', `${after.size} tracked, ${pose}`)
  const bad = []
  for (const args of [[], [new XRRigidTransform()], [null, local]]) { try { await inFrame((f) => f.createAnchor(...args)); bad.push('resolved') } catch (e) { bad.push(e.name) } }
  check('createAnchor without a pose or a space rejects', bad.every((b) => b !== 'resolved'), bad.join(', '))
}
try { await run() } catch (e) { check('run', false, `${e?.name}: ${e?.message ?? e}`) }
finish()
