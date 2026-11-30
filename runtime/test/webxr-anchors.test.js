// webxr-anchors.test.js — anchors over native's spatial anchors, Quest Browser's persistent anchors, and the
// room's shared reference space (runtime/src/webxr/anchors.js).
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { harness, flush, setLocal } from './webxr-fake.test.js'
import { A } from '../src/webxr/record.js'

const CAPS = { passthrough: true, scene: false, capture: false, hands: true, anchors: true, persistentAnchors: true, shared: true }
const INIT = { optionalFeatures: ['local-floor', 'anchors', 'shared'] }
const U1 = '11111111-2222-3333-4444-555555555555', U2 = 'aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee'

const near = (a, b, eps = 1e-5) => assert.ok(Math.abs(a - b) < eps, `${a} != ${b}`)
const xyz = (p) => [p.x, p.y, p.z]
const nearArr = (a, b, eps = 1e-5) => { assert.equal(a.length, b.length); for (let i = 0; i < a.length; i++) near(a[i], b[i], eps) }

function anchorHarness(caps = CAPS) {
  const h = harness({}, { capsResult: caps })
  h.open = (init = INIT, mode = 'immersive-ar') => h.g.navigator.xr.requestSession(mode, init)
  // one frame, the XRFrame handed to `fn` inside the rAF callback
  h.inFrame = (s, fn) => { let out; s.requestAnimationFrame((t, f) => { out = fn(f, t) }); h.tick(); return out }
  h.pose = (slot, pos, quat = [0, 0, 0, 1]) => { const b = slot * A.STRIDE; h.xr.anchorRec[b + A.VALID] = 1; h.xr.anchorRec.set(pos, b + A.POS); h.xr.anchorRec.set(quat, b + A.QUAT) }
  h.lose = (slot) => { h.xr.anchorRec[slot * A.STRIDE + A.VALID] = 0 }
  // an anchor made at `pos` in `space`, native answering with `slot`
  h.anchor = async (s, space, pos, slot, uuid) => {
    const made = h.inFrame(s, (f) => f.createAnchor(new h.g.XRRigidTransform({ x: pos[0], y: pos[1], z: pos[2] }), space))
    h.xr.anchorUuids[slot] = uuid ?? ''
    h.pose(slot, pos)
    h.event('anchor', h.xr.anchorOp, slot)
    return made
  }
  return h
}

test('anchors and shared are granted only where the runtime has them, in VR as in AR', async () => {
  const none = anchorHarness({ passthrough: true, hands: true })
  const s0 = await none.open()
  assert.ok(!s0.enabledFeatures.includes('anchors')); assert.ok(!s0.enabledFeatures.includes('shared'))
  const local0 = await s0.requestReferenceSpace('local')
  await assert.rejects(none.inFrame(s0, (f) => f.createAnchor(new none.g.XRRigidTransform(), local0)), { name: 'NotSupportedError' })
  await assert.rejects(s0.requestReferenceSpace('shared'), { name: 'NotSupportedError' })
  await s0.end()
  await assert.rejects(none.open({ requiredFeatures: ['anchors'] }), { name: 'NotSupportedError' })
  const h = anchorHarness()
  const ar = await h.open()
  assert.ok(ar.enabledFeatures.includes('anchors')); assert.ok(ar.enabledFeatures.includes('shared'))
  await ar.end()
  const vr = await h.open(INIT, 'immersive-vr')
  assert.ok(vr.enabledFeatures.includes('anchors')); assert.ok(vr.enabledFeatures.includes('shared'))
  assert.equal(typeof h.g.XRAnchor, 'function'); assert.equal(typeof h.g.XRSharedReferenceSpace, 'function')
})

test('createAnchor: native gets the pose in the base space; the anchor is tracked and posed from the record', async () => {
  const h = anchorHarness()
  const s = await h.open()
  setLocal(h.frame, [1, 1.2, 0.5])            // local-floor's origin: (1, 0, 0.5) in the base space
  const floor = await s.requestReferenceSpace('local-floor')
  let size0
  const made = h.inFrame(s, (f) => { size0 = f.trackedAnchors.size; return f.createAnchor(new h.g.XRRigidTransform({ x: 0.5, y: 0.8, z: -1 }), floor) })
  assert.equal(size0, 0)
  const [kind, pose] = h.xr.anchorCalls[0]
  assert.equal(kind, 'create'); nearArr(pose, [1.5, 0.8, -0.5, 0, 0, 0, 1])
  let settled = false; made.then(() => { settled = true }); await flush()
  assert.equal(settled, false)               // not before native has made it
  h.pose(3, [1.5, 0.8, -0.5]); h.event('anchor', 1, 3)
  const anchor = await made
  assert.ok(anchor instanceof h.g.XRAnchor)
  h.pose(3, [1.6, 0.8, -0.5])                 // the runtime refined where it is
  h.inFrame(s, (f) => {
    assert.deepEqual([...f.trackedAnchors], [anchor])
    const p = f.getPose(anchor.anchorSpace, floor)
    nearArr(xyz(p.transform.position), [0.6, 0.8, -1]); assert.equal(p.emulatedPosition, false)
  })
  // a recentre moves local-floor, not the anchor: in the new floor space it is somewhere else
  setLocal(h.frame, [0, 1.2, 0])
  h.inFrame(s, (f) => nearArr(xyz(f.getPose(anchor.anchorSpace, floor).transform.position), [1.6, 0.8, -0.5]))
  h.lose(3)
  h.inFrame(s, (f) => { assert.equal(f.getPose(anchor.anchorSpace, floor), null); assert.equal(f.trackedAnchors.size, 1) })
  h.pose(3, [1.6, 0.8, -0.5])
  h.inFrame(s, (f) => assert.ok(f.getPose(anchor.anchorSpace, floor)))
  anchor.delete(); anchor.delete()
  assert.deepEqual(h.xr.anchorCalls.filter((c) => c[0] === 'release'), [['release', 3]])
  assert.throws(() => anchor.anchorSpace, { name: 'InvalidStateError' })
  h.inFrame(s, (f) => assert.equal(f.trackedAnchors.size, 0))
})

test('createAnchor: outside a frame, a failed creation and a session that ends first all reject', async () => {
  const h = anchorHarness()
  const s = await h.open()
  const local = await s.requestReferenceSpace('local')
  let frame
  h.inFrame(s, (f) => { frame = f })
  await assert.rejects(frame.createAnchor(new h.g.XRRigidTransform(), local), { name: 'InvalidStateError' })
  const failed = h.inFrame(s, (f) => f.createAnchor(new h.g.XRRigidTransform(), local))
  h.event('anchor', h.xr.anchorOp, -1)
  await assert.rejects(failed, { name: 'OperationError' })
  const pending = h.inFrame(s, (f) => f.createAnchor(new h.g.XRRigidTransform(), local))
  const refused = h.inFrame(s, (f) => { h.xr.anchorCreate = () => 0; return f.createAnchor(new h.g.XRRigidTransform(), local) })
  await assert.rejects(refused, { name: 'OperationError' })
  await s.end()
  await assert.rejects(pending, { name: 'InvalidStateError' })
  assert.equal(h.xr.anchorsEnded, 1)
  h.event('anchor', h.xr.anchorOp, 5)        // an answer for the ended session: nothing happens
})

test('persistent anchors: the handle is the UUID, listed for the next session, which loads the anchor by it', async () => {
  const h = anchorHarness()
  const s = await h.open()
  const local = await s.requestReferenceSpace('local')
  assert.deepEqual(s.persistentAnchors, []); assert.ok(Object.isFrozen(s.persistentAnchors))
  const anchor = await h.anchor(s, local, [0, 0, -1], 0, U1)
  const handle = anchor.requestPersistentHandle()
  assert.deepEqual(h.xr.anchorCalls.at(-1), ['persist', 0])
  h.xr.anchorsSaved.push(U1); h.event('anchor', h.xr.anchorOp, 0)
  assert.equal(await handle, U1)
  assert.equal(await anchor.requestPersistentHandle(), U1)                     // known: no second save
  assert.equal(h.xr.anchorCalls.filter((c) => c[0] === 'persist').length, 1)
  assert.deepEqual(s.persistentAnchors, [U1])
  assert.equal(await s.restorePersistentAnchor(U1.toUpperCase()), anchor)      // loaded already: the same object
  await s.end()

  // the next session (the next launch): nothing loaded, the list still there
  const s2 = await h.open()
  const local2 = await s2.requestReferenceSpace('local')
  assert.deepEqual(s2.persistentAnchors, [U1])
  await assert.rejects(s2.restorePersistentAnchor(U2), { name: 'InvalidStateError' })
  const restoring = s2.restorePersistentAnchor(U1)
  assert.deepEqual(h.xr.anchorCalls.at(-1), ['restore', U1])
  await assert.rejects(s2.restorePersistentAnchor(U1), { name: 'InvalidStateError' })  // one at a time
  h.xr.anchorUuids[2] = U1; h.pose(2, [0.2, 1, -1]); h.event('anchor', h.xr.anchorOp, 2)
  const restored = await restoring
  assert.ok(restored instanceof h.g.XRAnchor)
  h.inFrame(s2, (f) => { assert.ok(f.trackedAnchors.has(restored)); nearArr(xyz(f.getPose(restored.anchorSpace, local2).transform.position), [0.2, 1, -1]) })
  assert.equal(await restored.requestPersistentHandle(), U1)

  // deleting the saved anchor erases it and deletes the anchor it is loaded as
  const erased = s2.deletePersistentAnchor(U1)
  assert.deepEqual(h.xr.anchorCalls.at(-1), ['erase', U1])
  h.xr.anchorsSaved.length = 0; h.event('anchor', h.xr.anchorOp, -2)
  assert.equal(await erased, undefined)
  assert.deepEqual(s2.persistentAnchors, [])
  assert.throws(() => restored.anchorSpace, { name: 'InvalidStateError' })
  assert.deepEqual(h.xr.anchorCalls.at(-1), ['release', 2])
  await assert.rejects(s2.deletePersistentAnchor(U1), { name: 'InvalidStateError' })
})

test('persistent anchors: a saved anchor the room no longer has rejects; a failed save rejects', async () => {
  const h = anchorHarness()
  h.xr.anchorsSaved.push(U2)
  const s = await h.open()
  const gone = s.restorePersistentAnchor(U2)
  h.event('anchor', h.xr.anchorOp, -1)
  await assert.rejects(gone, { name: 'OperationError' })
  const again = s.restorePersistentAnchor(U2)                                   // free to try again
  h.xr.anchorUuids[0] = U2; h.pose(0, [0, 0, 0]); h.event('anchor', h.xr.anchorOp, 0)
  assert.ok(await again)
  const local = await s.requestReferenceSpace('local')
  const anchor = await h.anchor(s, local, [0, 0, -1], 1, U1)
  const handle = anchor.requestPersistentHandle()
  h.event('anchor', h.xr.anchorOp, -1)
  await assert.rejects(handle, { name: 'OperationError' })
  anchor.delete()
  await assert.rejects(anchor.requestPersistentHandle(), { name: 'InvalidStateError' })
})

test('shared space: this headset\'s floor origin with an empty UUId until the room\'s space settles', async () => {
  const h = anchorHarness()
  const vrOnly = await h.open({ optionalFeatures: ['local-floor'] })
  await assert.rejects(vrOnly.requestReferenceSpace('shared'), { name: 'NotSupportedError' })  // not asked for
  await vrOnly.end()
  const s = await h.open()
  setLocal(h.frame, [1, 1.2, 0.5])
  const shared = await s.requestReferenceSpace('shared')
  const floor = await s.requestReferenceSpace('local-floor')
  assert.ok(shared instanceof h.g.XRSharedReferenceSpace); assert.ok(shared instanceof h.g.XRReferenceSpace)
  assert.equal(shared.UUId, '')
  let resets = 0; shared.addEventListener('reset', () => { resets++ })
  h.inFrame(s, (f) => nearArr(xyz(f.getPose(shared, floor).transform.position), [0, 0, 0]))
  // native was told once, with the floor origin in the base space
  h.tick()
  assert.equal(h.xr.sharedCalls.length, 1); nearArr(h.xr.sharedCalls[0][1], [1, 0, 0.5, 0, 0, 0, 1])

  // founded here: the UUId appears, the origin stays, no reset
  h.xr.sharedId = U1; h.pose(A.SHARED, [1, 0, 0.5]); h.event('shared', 0)
  h.inFrame(s, (f) => nearArr(xyz(f.getPose(shared, floor).transform.position), [0, 0, 0]))
  assert.equal(shared.UUId, U1); assert.equal(resets, 0)
  // the anchor holds the space where it is when this headset recentres
  setLocal(h.frame, [0, 1.2, 0])
  h.inFrame(s, (f) => nearArr(xyz(f.getPose(shared, floor).transform.position), [1, 0, 0.5]))
  await s.end()
  assert.deepEqual(h.xr.sharedCalls.at(-1), ['stop'])
})

test('shared space: joining the room\'s space moves the origin onto its anchor, sets the UUId and fires reset', async () => {
  const h = anchorHarness()
  const s = await h.open()
  const shared = await s.requestReferenceSpace('shared')
  const floor = await s.requestReferenceSpace('local-floor')
  const offset = shared.getOffsetReferenceSpace(new h.g.XRRigidTransform({ x: 0, y: 0, z: -1 }))
  const events = []
  shared.onreset = (e) => events.push(['shared', e.referenceSpace === shared, shared.UUId])
  offset.addEventListener('reset', () => events.push(['offset']))
  h.tick()
  const half = Math.SQRT1_2
  h.xr.sharedId = U2; h.pose(A.SHARED, [2, 0, -3], [0, half, 0, half]); h.event('shared', 1)
  assert.equal(shared.UUId, U2)
  h.inFrame(s, (f) => {
    assert.deepEqual(events, [['shared', true, U2], ['offset']])              // before the frame's callbacks
    nearArr(xyz(f.getPose(shared, floor).transform.position), [2, 0, -3])
    // a point 1 m ahead in the shared space, which is turned a quarter left: 1 m along -x of the floor space
    nearArr(xyz(f.getPose(offset, floor).transform.position), [1, 0, -3])
  })
  h.tick(); assert.equal(events.length, 2)
  // a frame the anchor cannot be located in: the space stays where it was
  h.lose(A.SHARED)
  h.inFrame(s, (f) => nearArr(xyz(f.getPose(shared, floor).transform.position), [2, 0, -3]))
  // the next session starts over
  await s.end()
  const s2 = await h.open()
  assert.equal((await s2.requestReferenceSpace('shared')).UUId, '')
})
