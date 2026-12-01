// anchors.js — the WebXR Anchors module, Quest Browser's persistent anchors and its experimental `shared`
// reference space, over native's spatial anchors (host/xr/xr_anchors.h: `__native.xr.anchor*`, `shared*`, the
// `anchorPoses()` record).
//
// IWER has the objects (XRAnchor, the session's anchor sets) but emulates what is behind them, and its host mode
// runs none of it. So the page-facing methods are defined here on IWER's classes, the way `initiateRoomCapture`
// is in index.js:
//   XRFrame.createAnchor(pose, space)                      -> native creates a spatial anchor at that pose
//   XRAnchor.delete(), XRAnchor.requestPersistentHandle()  -> the handle is the anchor's UUID
//   XRSession.persistentAnchors, restorePersistentAnchor(uuid), deletePersistentAnchor(uuid)
//   XRSession.requestReferenceSpace('shared')              -> an XRSharedReferenceSpace with a `UUId`
// An anchor's space hangs off IWER's global (base) space and is moved every frame from the pose record, before
// IWER runs the frame; a slot native cannot locate in a frame is untracked for it (getPose answers null).
//
// The shared space starts as the page's local-floor space with an empty UUId. Native then listens for a space
// in the room: joining one moves the origin onto its anchor, sets the UUId and fires `reset`; founding one keeps
// the origin, sets the UUId and fires nothing. That is Quest Browser's behaviour (github.com/cabanier/shared-spaces).
import {
  XRAnchor, XRFrame, XRSession, XRSpace, XRReferenceSpace, XRReferenceSpaceEvent,
  P_ANCHOR, P_DEVICE, P_FRAME, P_REF_SPACE, P_SESSION, P_SPACE,
} from 'iwer/lib/host.js'
import { XRSpaceUtils } from 'iwer/lib/spaces/XRSpace.js'
import { mat4FromPoseAt, mat4GetRotation } from './math.js'
import { A, F } from './record.js'

const EYE_HEIGHT = 1.6  // IWER's ASSUMED_EYE_HEIGHT: how far below LOCAL the floor is taken to be on a base without one
const FAILED = -1       // an 'anchor' event's second argument: the operation failed (else a slot, or -2 for none)

// Quest Browser's XRSharedReferenceSpace: a reference space with the id the headsets in the room have in common.
export class XRSharedReferenceSpace extends XRReferenceSpace {
  constructor(globalSpace, bridge) { super('shared', globalSpace); this._bridge = bridge }
  get UUId() { return this._bridge.sharedUuid }
}

export class AnchorBridge {
  constructor(nativeXr, log, DOMException) {
    this.nx = nativeXr
    this.log = log
    this.DOMException = DOMException
    this.poses = null
    this.session = null
    this.ops = new Map()        // native operation id -> { kind, resolve, reject, … }
    this.bySlot = new Map()     // slot -> XRAnchor
    this.slots = new Map()      // XRAnchor -> slot
    this.byUuid = new Map()     // UUID of a saved anchor that is loaded -> XRAnchor
    this.restoring = new Set()  // UUIDs being loaded
    this.scratch = new Float32Array(16)
    this.quat = new Float32Array(4)
    // the shared space
    this.sharedOn = false       // the running session enabled 'shared'
    this.sharedStarted = false  // native was told to look for a space
    this.sharedUuid = ''
    this.sharedSettled = false
    this.sharedReset = false    // a `reset` is owed to the shared spaces, after this frame's poses
    this.sharedSpaces = []      // the session's shared spaces and the offset spaces derived from them
    this.sharedMatrix = new Float32Array([1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1])  // where the shared space is, in the base space
    this.watchOffset = (space) => { this.sharedSpaces.push(space) }
  }

  has(name) { return typeof this.nx[name] === 'function' }
  error(message, name = 'OperationError') { return new this.DOMException(message, name) }

  start(session) {
    this.session = session
    const features = session[P_SESSION].enabledFeatures
    this.sharedOn = features.includes('shared')
    if (this.poses === null && this.has('anchorPoses')) {
      try { this.poses = this.nx.anchorPoses() || null } catch (e) { this.log(2, 'xr.anchorPoses failed: ' + e) }
    }
  }

  end() {
    const ended = this.error('XRSession has ended.', 'InvalidStateError')
    for (const op of this.ops.values()) op.reject(ended)
    this.ops.clear(); this.bySlot.clear(); this.slots.clear(); this.byUuid.clear(); this.restoring.clear()
    if (this.sharedStarted && this.has('sharedStop')) { try { this.nx.sharedStop() } catch (e) { this.log(2, 'xr.sharedStop failed: ' + e) } }
    this.sharedOn = this.sharedStarted = this.sharedSettled = this.sharedReset = false
    this.sharedUuid = ''
    this.sharedSpaces.length = 0
    if (this.session !== null && this.has('anchorsEnd')) { try { this.nx.anchorsEnd() } catch (e) { this.log(2, 'xr.anchorsEnd failed: ' + e) } }
    this.session = null
  }

  // --- anchors ----------------------------------------------------------------------------------------------
  create(frame, pose, space) {
    const session = frame[P_FRAME].session
    if (!session[P_SESSION].enabledFeatures.includes('anchors') || !this.has('anchorCreate')) return Promise.reject(this.error('The anchors feature is not enabled for this session.', 'NotSupportedError'))
    if (!pose || !pose.matrix || !space || !space[P_SPACE]) return Promise.reject(new TypeError('createAnchor needs an XRRigidTransform and an XRSpace'))
    // the pose in the base space: where native creates the anchor
    const m = this.scratch
    if (!XRSpaceUtils.calculateTrackedGlobalOffsetMatrix(new XRSpace(space, pose.matrix), m)) return Promise.reject(this.error('The space cannot be located in this frame.', 'InvalidStateError'))
    const q = mat4GetRotation(this.quat, m)
    let op = 0
    try { op = this.nx.anchorCreate(m[12], m[13], m[14], q[0], q[1], q[2], q[3]) } catch (e) { this.log(2, 'xr.anchorCreate failed: ' + e) }
    if (!op) return Promise.reject(this.error('The anchor could not be created.'))
    const matrix = Float32Array.from(m)
    return new Promise((resolve, reject) => { this.ops.set(op, { kind: 'create', matrix, resolve, reject }) })
  }

  // The anchor native finished making or loading: its space, placed for this frame.
  adopt(slot, matrix) {
    const session = this.session
    const space = new XRSpace(session[P_SESSION].device[P_DEVICE].globalSpace, matrix || undefined)
    space[P_SPACE].emulated = false
    const anchor = new XRAnchor(space, session)  // joins the session's trackedAnchors
    session[P_SESSION].frameTrackedAnchors.add(anchor)
    this.bySlot.set(slot, anchor); this.slots.set(anchor, slot)
    this.place(slot, anchor)
    return anchor
  }

  released(anchor) {
    const slot = this.slots.get(anchor)
    if (slot === undefined) return
    this.slots.delete(anchor); this.bySlot.delete(slot)
    for (const [uuid, a] of this.byUuid) if (a === anchor) this.byUuid.delete(uuid)
    try { this.nx.anchorRelease(slot) } catch (e) { this.log(2, 'xr.anchorRelease failed: ' + e) }
  }

  persist(anchor) {
    const slot = this.slots.get(anchor)
    if (slot === undefined || !this.has('anchorPersist')) return Promise.reject(this.error('Persistent anchors are not supported.', 'NotSupportedError'))
    for (const [uuid, a] of this.byUuid) if (a === anchor) return Promise.resolve(uuid)
    let op = 0, uuid = ''
    try { uuid = this.nx.anchorUuid(slot); op = this.nx.anchorPersist(slot) } catch (e) { this.log(2, 'xr.anchorPersist failed: ' + e) }
    if (!op) return Promise.reject(this.error('The anchor could not be saved.'))
    return new Promise((resolve, reject) => { this.ops.set(op, { kind: 'persist', anchor, uuid, resolve, reject }) })
  }

  persisted() {
    try { return this.has('anchorsPersisted') ? this.nx.anchorsPersisted() || [] : [] } catch (e) { this.log(2, 'xr.anchorsPersisted failed: ' + e); return [] }
  }

  restore(uuid) {
    uuid = String(uuid).toLowerCase()
    if (!this.persisted().includes(uuid)) return Promise.reject(this.error('Persistent anchor with uuid ' + uuid + ' not found.', 'InvalidStateError'))
    const loaded = this.byUuid.get(uuid)
    if (loaded !== undefined) return Promise.resolve(loaded)
    if (this.restoring.has(uuid)) return Promise.reject(this.error('Multiple concurrent attempts detected to restore the anchor with UUID: ' + uuid + '.', 'InvalidStateError'))
    let op = 0
    try { op = this.nx.anchorRestore(uuid) } catch (e) { this.log(2, 'xr.anchorRestore failed: ' + e) }
    if (!op) return Promise.reject(this.error('The anchor could not be restored.'))
    this.restoring.add(uuid)
    return new Promise((resolve, reject) => { this.ops.set(op, { kind: 'restore', uuid, resolve, reject }) })
  }

  erase(uuid) {
    uuid = String(uuid).toLowerCase()
    if (!this.persisted().includes(uuid)) return Promise.reject(this.error('Persistent anchor with uuid ' + uuid + ' not found.', 'InvalidStateError'))
    let op = 0
    try { op = this.nx.anchorErase(uuid) } catch (e) { this.log(2, 'xr.anchorErase failed: ' + e) }
    if (!op) return Promise.reject(this.error('The anchor could not be deleted.'))
    return new Promise((resolve, reject) => { this.ops.set(op, { kind: 'erase', uuid, resolve, reject }) })
  }

  // native's 'anchor' event: one per operation
  onAnchor(id, slot) {
    const op = this.ops.get(id)
    if (op === undefined) return
    this.ops.delete(id)
    if (op.kind === 'restore') this.restoring.delete(op.uuid)
    if (slot === FAILED) { op.reject(this.error(op.kind === 'restore' ? 'The anchor could not be found in this place.' : 'The anchor operation failed.')); return }
    if (op.kind === 'create') op.resolve(this.adopt(slot, op.matrix))
    else if (op.kind === 'restore') {
      // The same anchor twice from native (it was already loaded): the page gets the object it has.
      const anchor = this.bySlot.get(slot) || this.adopt(slot, null)
      this.byUuid.set(op.uuid, anchor); op.resolve(anchor)
    } else if (op.kind === 'persist') {
      if (!op.anchor[P_ANCHOR].deleted) this.byUuid.set(op.uuid, op.anchor)
      op.resolve(op.uuid)
    } else if (op.kind === 'erase') {
      const anchor = this.byUuid.get(op.uuid)
      if (anchor !== undefined) anchor.delete()  // as IWER: deleting the saved anchor deletes the one it is loaded as
      op.resolve(undefined)
    }
  }

  place(slot, anchor) {
    const p = this.poses
    const st = anchor[P_ANCHOR].anchorSpace[P_SPACE]
    if (p === null) return
    const b = slot * A.STRIDE
    if (p[b + A.VALID] < 0.5) { st.tracked = false; return }
    mat4FromPoseAt(st.offsetMatrix, p, b + A.POS, b + A.QUAT)
    st.tracked = true
  }

  // --- the shared space -------------------------------------------------------------------------------------
  sharedSpace() {
    const space = new XRSharedReferenceSpace(this.session[P_SESSION].device[P_DEVICE].globalSpace, this)
    space[P_REF_SPACE].onOffsetSpace = this.watchOffset
    space[P_SPACE].offsetMatrix.set(this.sharedMatrix)  // asked for inside a frame: placed for it at once
    this.sharedSpaces.push(space)
    return space
  }

  onShared(moved) {
    try { this.sharedUuid = this.nx.sharedUuid() || '' } catch (e) { this.log(2, 'xr.sharedUuid failed: ' + e) }
    this.sharedSettled = this.sharedUuid !== ''
    if (moved > 0.5) this.sharedReset = true
  }

  // --- the frame: every anchor and the shared space placed before IWER runs it ------------------------------------
  frame(f) {
    for (const [slot, anchor] of this.bySlot) this.place(slot, anchor)
    if (!this.sharedOn) return
    // The page's local-floor origin in the base space, as IWER places local-floor: LOCAL's position and heading on
    // the floor.
    const m = this.scratch
    mat4FromPoseAt(m, f, F.LOCAL_POS, F.LOCAL_QUAT)
    m[13] = f[F.BASE_KIND] > 0.5 ? 0 : m[13] - EYE_HEIGHT
    if (!this.sharedStarted && this.has('sharedStart')) {
      this.sharedStarted = true
      const q = mat4GetRotation(this.quat, m)
      let ok = false
      try { ok = !!this.nx.sharedStart(m[12], m[13], m[14], q[0], q[1], q[2], q[3]) } catch (e) { this.log(2, 'xr.sharedStart failed: ' + e) }
      if (!ok) this.log(2, 'xr: the shared space could not be started; it stays this headset\'s own')
    }
    // Until it has settled the space is the page's own floor origin; then the room's anchor, where it could be
    // located this frame (else where it last was).
    const p = this.poses, b = A.SHARED * A.STRIDE, sm = this.sharedMatrix
    const anchored = this.sharedSettled && p !== null
    const located = anchored && p[b + A.VALID] > 0.5
    if (!anchored) sm.set(m)
    else if (located) mat4FromPoseAt(sm, p, b + A.POS, b + A.QUAT)
    const spaces = this.sharedSpaces
    for (let i = 0; i < spaces.length; i++) {
      const space = spaces[i]
      if (space instanceof XRSharedReferenceSpace) space[P_SPACE].offsetMatrix.set(sm)
    }
    // the `reset` of a headset that joined a space: once the spaces stand on its anchor
    if (this.sharedReset && located) {
      this.sharedReset = false
      for (let i = 0; i < spaces.length; i++) spaces[i].dispatchEvent(new XRReferenceSpaceEvent('reset', { referenceSpace: spaces[i] }))
    }
  }
}

// The page-facing methods, on IWER's classes. Each finds the bridge of its own session (the host backend carries
// it), so a session of a device without one answers as IWER did.
export function installAnchors(DOMException) {
  const bridgeOf = (session) => { const host = session && session[P_SESSION] && session[P_SESSION].host; return (host && host.backend && host.backend.anchors) || null }
  const define = (proto, name, value) => Object.defineProperty(proto, name, { configurable: true, writable: true, enumerable: false, value })

  define(XRFrame.prototype, 'createAnchor', function createAnchor(pose, space) {
    if (!this[P_FRAME].active) return Promise.reject(new DOMException('XRFrame access outside the callback that produced it is invalid.', 'InvalidStateError'))
    const bridge = bridgeOf(this[P_FRAME].session)
    if (!bridge) return Promise.reject(new DOMException('The anchors feature is not supported.', 'NotSupportedError'))
    return bridge.create(this, pose, space)
  })

  const iwerDelete = XRAnchor.prototype.delete
  define(XRAnchor.prototype, 'delete', function () {
    const st = this[P_ANCHOR]
    if (st.deleted) return
    const session = st.session
    iwerDelete.call(this)
    session[P_SESSION].frameTrackedAnchors.delete(this)
    const bridge = bridgeOf(session)
    if (bridge) bridge.released(this)
  })
  define(XRAnchor.prototype, 'requestPersistentHandle', function requestPersistentHandle() {
    const st = this[P_ANCHOR]
    if (st.deleted) return Promise.reject(new DOMException('XRAnchor has already been deleted.', 'InvalidStateError'))
    const bridge = bridgeOf(st.session)
    if (!bridge) return Promise.reject(new DOMException('Persistent anchors are not supported.', 'NotSupportedError'))
    return bridge.persist(this)
  })

  Object.defineProperty(XRSession.prototype, 'persistentAnchors', {
    configurable: true, enumerable: true,
    get() { const bridge = bridgeOf(this); return Object.freeze(bridge && !this[P_SESSION].ended ? bridge.persisted() : []) },
  })
  define(XRSession.prototype, 'restorePersistentAnchor', function restorePersistentAnchor(uuid) {
    if (this[P_SESSION].ended) return Promise.reject(new DOMException('XRSession has already ended.', 'InvalidStateError'))
    const bridge = bridgeOf(this)
    if (!bridge) return Promise.reject(new DOMException('Persistent anchors are not supported.', 'NotSupportedError'))
    return bridge.restore(uuid)
  })
  define(XRSession.prototype, 'deletePersistentAnchor', function deletePersistentAnchor(uuid) {
    if (this[P_SESSION].ended) return Promise.reject(new DOMException('XRSession has already ended.', 'InvalidStateError'))
    const bridge = bridgeOf(this)
    if (!bridge) return Promise.reject(new DOMException('Persistent anchors are not supported.', 'NotSupportedError'))
    return bridge.erase(uuid)
  })

  const iwerReferenceSpace = XRSession.prototype.requestReferenceSpace
  define(XRSession.prototype, 'requestReferenceSpace', function requestReferenceSpace(type) {
    if (type !== 'shared') return iwerReferenceSpace.call(this, type)
    const s = this[P_SESSION], bridge = bridgeOf(this)
    if (s.ended || !bridge || !bridge.sharedOn || bridge.session !== this) return Promise.reject(new DOMException('The requested reference space type is not supported.', 'NotSupportedError'))
    return Promise.resolve(bridge.sharedSpace())
  })
}
