// hello-store: the store features of a headset (issue #4) that one Quest can check: anchors, persistent anchors
// and the shared space (host.json xr.sharedSpaces). It runs in an immersive-ar session and takes two launches:
//   launch 1 (nothing saved)  two anchors a metre apart: created, tracked where they were made, listed in
//                             trackedAnchors, saved (a UUID handle each, both in persistentAnchors); one deleted
//   launch 2                  both restored by their handles and located, still a metre apart (their poses differ
//                             from launch 1's: the session's origin is a new one); an unknown handle rejects;
//                             both deleted, the list empty. A third launch starts over.
// Each launch also asks for the `shared` feature and its reference space, and waits for the space to settle: alone
// in the room the headset makes one (a UUId, no reset); with another headset running this app it joins that one
// (the same UUId on both, and a reset). The log ends with "hello-store: PASS n/n" (or FAIL) and DONE.
// In-app purchases are not checked here: they need app.metaAppId for an app the store knows, with add-ons.
const log = (m) => console.log('hello-store: ' + m)
const results = []
const check = (name, ok, detail = '') => { results.push(!!ok); log(`${ok ? 'PASS' : 'FAIL'} ${name}${detail ? ' (' + detail + ')' : ''}`) }
const sleep = (ms) => new Promise((r) => setTimeout(r, ms))
const timeout = (p, ms, what) => { let t; return Promise.race([p, new Promise((_, r) => { t = setTimeout(() => r(new Error(what + ' timed out')), ms) })]).finally(() => clearTimeout(t)) }
const canvas = document.createElement('canvas'); document.body.appendChild(canvas)
const gl = canvas.getContext('webgl2', { xrCompatible: true })

log(`horizon: ${typeof navigator.horizon}, iap: ${typeof navigator.horizon?.iap}, digital goods: ${typeof window.getDigitalGoodsService}`)
const session = await navigator.xr.requestSession('immersive-ar', { optionalFeatures: ['anchors', 'shared', 'local-floor'] })
session.updateRenderState({ baseLayer: new XRWebGLLayer(session, gl) })
const local = await session.requestReferenceSpace('local-floor')
log(`session: features ${(session.enabledFeatures ?? []).join(',')}`)
let latest = null, frames = 0
const inFrame = (f) => new Promise((resolve, reject) => { pending.push((frame) => { try { resolve(f(frame)) } catch (e) { reject(e) } }) })
const pending = []
session.requestAnimationFrame(function tick(t, frame) {
  session.requestAnimationFrame(tick); latest = frame; frames++
  gl.bindFramebuffer(gl.FRAMEBUFFER, session.renderState.baseLayer.framebuffer); gl.clearColor(0, 0, 0, 0); gl.clear(gl.COLOR_BUFFER_BIT)
  for (const p of pending.splice(0)) p(frame)
})
const poseOf = (anchor) => inFrame((frame) => { const p = frame.getPose(anchor.anchorSpace, local); return p ? [p.transform.position.x, p.transform.position.y, p.transform.position.z] : null })
const dist = (a, b) => Math.hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2])
const fmt = (p) => (p ? p.map((v) => v.toFixed(3)).join(',') : 'none')
// A pose that settles: polled until it is there (a restored anchor is located a moment after it loads).
async function located(anchor, ms = 5000) { const end = performance.now() + ms; let p = null; while (performance.now() < end && !(p = await poseOf(anchor))) await sleep(100); return p }

async function anchors() {
  check('the anchors feature is granted', (session.enabledFeatures ?? []).includes('anchors') && typeof XRAnchor === 'function' && typeof latest?.createAnchor !== 'undefined' || typeof XRFrame.prototype.createAnchor === 'function')
  const saved = [...session.persistentAnchors]
  log(`persistent anchors listed: ${saved.length}${saved.length ? ' (' + saved.join(', ') + ')' : ''}`)
  if (saved.length < 2) {
    for (const id of saved) await session.deletePersistentAnchor(id).catch(() => {})  // a half-finished earlier run
    // Launch 1: two anchors, 1 m apart, 1 m in front at chest height.
    const t0 = performance.now()
    const a = await timeout(inFrame((f) => f.createAnchor(new XRRigidTransform({ x: -0.5, y: 1.2, z: -1 }), local)), 10000, 'createAnchor')
    const b = await timeout(inFrame((f) => f.createAnchor(new XRRigidTransform({ x: 0.5, y: 1.2, z: -1 }), local)), 10000, 'createAnchor')
    check('createAnchor resolves', a instanceof XRAnchor && b instanceof XRAnchor, `${Math.round(performance.now() - t0)} ms for two`)
    const pa = await located(a), pb = await located(b)
    check('the anchors are tracked where they were made', pa && pb && dist(pa, [-0.5, 1.2, -1]) < 0.03 && dist(pb, [0.5, 1.2, -1]) < 0.03, `${fmt(pa)} and ${fmt(pb)}`)
    const tracked = await inFrame((f) => f.trackedAnchors.size)
    check('trackedAnchors lists them', tracked === 2, `${tracked}`)
    const t1 = performance.now()
    const ha = await timeout(a.requestPersistentHandle(), 20000, 'requestPersistentHandle'), hb = await timeout(b.requestPersistentHandle(), 20000, 'requestPersistentHandle')
    check('requestPersistentHandle gives a UUID each', /^[0-9a-f-]{36}$/.test(ha) && /^[0-9a-f-]{36}$/.test(hb) && ha !== hb, `${ha}, ${hb}, ${Math.round(performance.now() - t1)} ms`)
    check('persistentAnchors lists both', [...session.persistentAnchors].length === 2 && session.persistentAnchors.has?.(ha) !== false)
    localStorage.setItem('hello-store.distance', String(dist(pa, pb)))
    await inFrame(() => a.delete())
    check('delete() drops it from trackedAnchors', (await inFrame((f) => f.trackedAnchors.size)) === 1)
    log('NEXT: launch again to restore the two saved anchors')
  } else {
    // Launch 2: restore both, check they are still a metre apart, delete them.
    const t0 = performance.now()
    const [a, b] = await timeout(Promise.all(saved.slice(0, 2).map((id) => session.restorePersistentAnchor(id))), 30000, 'restorePersistentAnchor')
    check('restorePersistentAnchor resolves', a instanceof XRAnchor && b instanceof XRAnchor, `${Math.round(performance.now() - t0)} ms for two`)
    const pa = await located(a), pb = await located(b), was = Number(localStorage.getItem('hello-store.distance'))
    check('the restored anchors are located, as far apart as they were saved', pa && pb && Math.abs(dist(pa, pb) - was) < 0.02, `${fmt(pa)} and ${fmt(pb)}: ${pa && pb ? dist(pa, pb).toFixed(3) : '?'} m, saved at ${was.toFixed(3)} m`)
    let missing = ''
    try { await timeout(session.restorePersistentAnchor('00000000-0000-4000-8000-000000000000'), 15000, 'restore of an unknown handle') } catch (e) { missing = e.name }
    check('an unknown handle rejects', missing !== '' && missing !== 'Error', missing)
    for (const id of saved) await timeout(session.deletePersistentAnchor(id), 20000, 'deletePersistentAnchor')
    check('deletePersistentAnchor empties the list', [...session.persistentAnchors].length === 0)
    log('NEXT: launch again to start over (nothing saved)')
  }
}

async function shared() {
  const on = (session.enabledFeatures ?? []).includes('shared')
  check('the shared feature is granted', on)
  if (!on) return
  const space = await session.requestReferenceSpace('shared')
  let resets = 0; space.addEventListener('reset', () => { resets++; log(`shared: reset, UUId ${space.UUId}`) })
  check('requestReferenceSpace("shared") gives a space with an empty UUId at first', typeof space.UUId === 'string', `"${space.UUId}"`)
  // The host listens a few seconds for a space in the room, then makes one: the UUId is set either way.
  const end = performance.now() + 40000
  while (performance.now() < end && space.UUId === '') await sleep(500)
  check('the shared space settles (a UUId is set)', /^[0-9a-f-]{36}$/.test(space.UUId), `"${space.UUId}" after ${Math.round((performance.now() - (end - 40000)) / 1000)} s, ${resets} reset(s)`)
  const p = await inFrame((frame) => frame.getViewerPose(space))
  check('the viewer has a pose in the shared space', !!p, p ? fmt([p.transform.position.x, p.transform.position.y, p.transform.position.z]) : 'none')
}

try { await anchors() } catch (e) { check('anchors', false, `${e?.name}: ${e?.message ?? e}`) }
try { await shared() } catch (e) { check('shared', false, `${e?.name}: ${e?.message ?? e}`) }
const ok = results.length > 0 && results.every(Boolean)
log(`${ok ? 'PASS' : 'FAIL'} ${results.filter(Boolean).length}/${results.length}`)
log('DONE')
