// hello-persistent-anchors: Quest Browser's persistent anchors (saving a WebXR anchor in the headset and loading it
// again by its handle), on top of the `anchors` feature that hello-anchors checks.
//  1. the API is there: requestPersistentHandle, persistentAnchors, restorePersistentAnchor, deletePersistentAnchor
//  2. the anchor an earlier launch left saved is listed, restored by its handle and located (skipped on the first
//     launch, when nothing is saved yet: launch twice to see it)
//  3. requestPersistentHandle saves a new anchor and gives its handle, a UUID
//  4. persistentAnchors lists the handle; asking again gives the same one
//  5. with the XRAnchor deleted, restorePersistentAnchor(handle) brings it back at the pose it was saved at
//  6. a handle nothing was saved under rejects
//  7. deletePersistentAnchor takes the handle off the list, and it can be restored no more
//  8. one anchor is left saved for the next launch (check 2 there)
// A square is drawn at each anchor that is loaded: grey while the checks run, green when all pass, red otherwise.
// The log ends with "hello-persistent-anchors: PASS n/n" (or FAIL) and READY.
const log = (m) => console.log('hello-persistent-anchors: ' + m)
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

const KEY = 'hello-persistent-anchors.left'
const isUuid = (s) => typeof s === 'string' && /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/.test(s)
const makeAt = (x, y, z) => timeout(inFrame((f) => f.createAnchor(new XRRigidTransform({ x, y, z }), local)), 10000, 'createAnchor')
async function run() {
  check('the API is there', granted.includes('anchors') && typeof XRAnchor.prototype.requestPersistentHandle === 'function' && Array.isArray(session.persistentAnchors) &&
    typeof session.restorePersistentAnchor === 'function' && typeof session.deletePersistentAnchor === 'function', `${session.persistentAnchors.length} saved`)

  // What an earlier launch left: listed by the session (from the app's own file), loaded from the headset's storage.
  const left = localStorage.getItem(KEY)
  if (!left) log('SKIP an anchor saved by an earlier launch (this is the first: launch again)')
  else {
    const listed = session.persistentAnchors.includes(left), t0 = performance.now()
    let detail = `${left}, listed ${listed}`, ok = false
    try {
      const a = await timeout(session.restorePersistentAnchor(left), 20000, 'restorePersistentAnchor')
      marks.set(a.anchorSpace, { size: 0.15 })
      const p = await located(a.anchorSpace)
      ok = listed && a instanceof XRAnchor && !!p; detail += `, restored in ${Math.round(performance.now() - t0)} ms at ${fmt(p)}`
      marks.delete(a.anchorSpace); await inFrame(() => a.delete())
    } catch (e) { detail += `, ${e.name}: ${e.message}` }
    check('the anchor an earlier launch saved is listed, restored and located', ok, detail)
    await session.deletePersistentAnchor(left).catch(() => {})
    localStorage.removeItem(KEY)
  }
  for (const id of session.persistentAnchors) await session.deletePersistentAnchor(id).catch(() => {})  // a clean list for what follows

  const anchor = await makeAt(0, 1.2, -1); marks.set(anchor.anchorSpace, { size: 0.15 })
  const savedAt = await located(anchor.anchorSpace)
  const t1 = performance.now(), handle = await timeout(anchor.requestPersistentHandle(), 20000, 'requestPersistentHandle')
  check('requestPersistentHandle saves the anchor and gives a UUID', isUuid(handle), `${handle}, ${Math.round(performance.now() - t1)} ms`)
  const again = await anchor.requestPersistentHandle()
  check('persistentAnchors lists it; asking again gives the same handle', session.persistentAnchors.length === 1 && session.persistentAnchors[0] === handle && again === handle)

  marks.delete(anchor.anchorSpace); await inFrame(() => anchor.delete())
  const t2 = performance.now(), back = await timeout(session.restorePersistentAnchor(handle), 20000, 'restorePersistentAnchor')
  marks.set(back.anchorSpace, { size: 0.15 })
  const backAt = await located(back.anchorSpace)
  check('with the XRAnchor deleted, the handle restores it where it was saved', back instanceof XRAnchor && savedAt && backAt && dist(savedAt, backAt) < 0.02,
    `${fmt(backAt)}, ${savedAt && backAt ? (dist(savedAt, backAt) * 1000).toFixed(1) : '?'} mm from where it was saved, ${Math.round(performance.now() - t2)} ms`)

  let unknown = 'resolved'
  try { await timeout(session.restorePersistentAnchor('00000000-0000-4000-8000-000000000000'), 15000, 'restoring a handle nothing was saved under') } catch (e) { unknown = e.name }
  check('a handle nothing was saved under rejects', unknown !== 'resolved' && unknown !== 'Error', unknown)

  marks.delete(back.anchorSpace); await inFrame(() => back.delete())
  await timeout(session.deletePersistentAnchor(handle), 20000, 'deletePersistentAnchor')
  let gone = 'resolved'
  try { await timeout(session.restorePersistentAnchor(handle), 15000, 'restoring a deleted handle') } catch (e) { gone = e.name }
  check('deletePersistentAnchor takes it off the list, and it restores no more', session.persistentAnchors.length === 0 && gone !== 'resolved' && gone !== 'Error', `${session.persistentAnchors.length} listed, restore: ${gone}`)

  const keep = await makeAt(0, 1.2, -1); marks.set(keep.anchorSpace, { size: 0.15 })
  const kept = await timeout(keep.requestPersistentHandle(), 20000, 'requestPersistentHandle')
  localStorage.setItem(KEY, kept)
  check('one anchor is left saved for the next launch', isUuid(kept) && session.persistentAnchors.includes(kept), kept)
}
try { await run() } catch (e) { check('run', false, `${e?.name}: ${e?.message ?? e}`) }
finish()
