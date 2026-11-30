// Media capture: the microphone (WP-25) over __native.media (host/media/media_bind.cpp, host.json media.microphone)
// and the camera over __native.camera (host/camera/camera_bind.cpp, host.json media.camera). Installed when the
// host has either: without both there is no navigator.mediaDevices, MediaStream or MediaStreamTrack, and
// AudioContext.createMediaStreamSource keeps throwing NotSupportedError, exactly as before. With one of them the
// other kind's getUserMedia rejects NotFoundError, as a browser on a machine without that device.
// navigator.mediaDevices { getUserMedia, enumerateDevices, getSupportedConstraints, ondevicechange }, MediaStream,
// MediaStreamTrack, MediaStreamTrackEvent, OverconstrainedError, MediaStreamAudioSourceNode (with
// AudioContext.createMediaStreamSource), navigator.permissions.query({ name: 'microphone' | 'camera' }), and a
// <video> that plays a camera's stream (video.js).
// Not here: getDisplayMedia, MediaRecorder, ImageCapture, createMediaStreamDestination. WebRTC audio tracks are
// rtc/'s (a build with network.webrtc as well): it sends these tracks and makes remote ones here
// (__hostMedia.remoteTrack), which createMediaStreamSource plays alike. Video is not sent over WebRTC.
//
// Constraints, as browsers treat them: a bare value or { ideal } is a preference, { exact } (and min / max for the
// numbers) a requirement; an unsatisfiable requirement rejects with OverconstrainedError naming it. The device is
// shared: the first live track opens it with its processing (echoCancellation, noiseSuppression,
// autoGainControl; Android maps them to an input preset, mac and Linux have no processing and report false),
// later tracks and clones get what is open. Mono; sampleRate is the device's (Web Audio resamples).
//
// Video: a camera captures at the sizes it lists and nothing is scaled (resizeMode 'none'). The device and size
// are the ones nearest the constraints by the Media Capture spec's fitness distance; with no size asked for,
// the one nearest 640x480 at 30 frames a second, a browser's default. A camera is shared too: later tracks and
// clones on an open one get its size and rate. A track's frames are top-down RGBA8, copied out of native when
// something reads them (texImage2D, drawImage, createImageBitmap of the <video>); enabled = false gives black.
// On a Quest the cameras are the passthrough cameras, the left one first ('camera2 <id>, facing back (left)').
import { installVideoElement } from './video.js'

export function install(g) {
  const N = (g.__native && g.__native.media) || null   // the microphone
  const C = (g.__native && g.__native.camera) || null  // the camera
  if (!N && !C) return
  const A = g.__native.audio
  const { EventTarget, Event, DOMException } = g
  const HANDLERS = Symbol.for('webxr-host.handlers')  // dom-lite/events.js: on<event> handlers, called from dispatch
  const handlers = (C, names) => { for (const n of names) Object.defineProperty(C.prototype, 'on' + n, { get() { return this[HANDLERS][n] ?? null }, set(v) { this[HANDLERS][n] = typeof v === 'function' ? v : null }, configurable: true, enumerable: true }) }
  const err = (name, msg) => new DOMException(msg, name)
  const fromNative = (s) => { const i = s.indexOf(': '); return i > 0 ? err(s.slice(0, i), s.slice(i + 2)) : err('NotReadableError', s) }
  const TOKEN = Symbol('media')
  const live = new Set()        // live tracks, kept from GC while they capture (a meter's stream may be held by nothing but the graph)
  const byId = new Map()        // native audio track id -> track (device events)
  const byIdV = new Map()       // native video track id -> track (the two natives number their own)
  // an ended track the page let go of: its native id is forgotten ('v' + id for a camera's)
  const reg = g.FinalizationRegistry ? new g.FinalizationRegistry((k) => { if (typeof k === 'string') C.release(+k.slice(1)); else N.release(k) }) : null
  const later = (f) => g.setTimeout(f, 0)

  class OverconstrainedError extends DOMException {
    constructor(constraint, message = '') { super(message, 'OverconstrainedError'); this.constraint = constraint }
  }
  class MediaStreamTrackEvent extends Event {
    constructor(type, init = {}) { super(type, init); if (!init.track) throw new TypeError('MediaStreamTrackEvent: track is required'); this.track = init.track }
  }

  // ------------------------------------------------------------------------------------------------- constraints
  const SUPPORTED = ['deviceId', 'groupId', ...(N ? ['sampleRate', 'sampleSize', 'channelCount', 'echoCancellation', 'autoGainControl', 'noiseSuppression'] : []),
    ...(C ? ['width', 'height', 'aspectRatio', 'frameRate', 'facingMode', 'resizeMode'] : [])]
  const PROCESSING = ['echoCancellation', 'noiseSuppression', 'autoGainControl']
  // A constraint value as { exact, ideal, min, max } (undefined where absent).
  const parse = (v) => (v !== null && typeof v === 'object' && !Array.isArray(v)) ? { exact: v.exact, ideal: v.ideal, min: v.min, max: v.max } : { ideal: v }
  const capsNow = () => {
    const c = N.capabilities(), d = N.devices()[0] ?? { deviceId: 'default', groupId: '' }
    return { deviceId: d.deviceId, groupId: d.groupId, channelCount: { min: 1, max: 1 }, sampleSize: { min: 16, max: 16 }, ...c }
  }
  // The requirements that the device cannot meet whatever it opens with: the first one's name, or null.
  function unmet(c, caps, settings) {
    for (const k of ['channelCount', 'sampleSize', 'sampleRate']) {
      if (c[k] === undefined) continue
      const p = parse(c[k]), r = k === 'sampleRate' ? (settings ? { min: settings.sampleRate, max: settings.sampleRate } : null) : caps[k]
      if (!r) continue  // the rate is known once the device is open (getUserMedia checks it then)
      if (p.exact !== undefined && (p.exact < r.min || p.exact > r.max)) return k
      if (p.min !== undefined && p.min > r.max) return k
      if (p.max !== undefined && p.max < r.min) return k
    }
    for (const k of ['deviceId', 'groupId']) {
      if (c[k] === undefined) continue
      const p = parse(c[k]); if (p.exact === undefined) continue
      const want = [].concat(p.exact).map(String), have = k === 'deviceId' ? ['default', caps.deviceId] : [caps.groupId]
      if (!want.some((w) => have.includes(w))) return k
    }
    for (const k of PROCESSING) {
      if (c[k] === undefined) continue
      const p = parse(c[k]); if (p.exact === undefined) continue
      if (!(settings ? [settings[k]] : caps[k]).includes(!!p.exact)) return k
    }
    return null
  }
  // The processing to open with: what is asked for (exact, ideal, a bare value; true by default, as in browsers)
  // where the device can, else what it can.
  function processing(c, caps) {
    const out = {}
    for (const k of PROCESSING) {
      const p = c[k] === undefined ? {} : parse(c[k]), v = p.exact ?? p.ideal
      const want = v === undefined ? true : !!v
      out[k] = caps[k].includes(want) ? want : caps[k][0]
    }
    return out
  }

  // ------------------------------------------------------------------------------------------------- video constraints
  const VIDEO_DEFAULT = { width: 640, height: 480, frameRate: 30 }
  const list = (v) => (v === undefined ? [] : [].concat(v))
  // The cameras, each with its sizes as [w, h] pairs.
  const cameras = () => C.devices().map((d) => { const sizes = []; for (let i = 0; i + 1 < d.sizes.length; i += 2) sizes.push([d.sizes[i], d.sizes[i + 1]]); return { ...d, sizes } })
  // The cameras as getUserMedia can have them now: one that is open (a live track on it) has the one size and rate it
  // runs at, whatever it lists, so a requirement it cannot meet goes to another camera that can.
  const camerasNow = () => {
    const open = new Map()
    for (const t of byIdV.values()) if (t._state === 'live') open.set(t._info.deviceId, t._info)
    return cameras().map((d) => { const o = open.get(d.deviceId); return o ? { ...d, sizes: [[o.width, o.height]], openRate: o.frameRate } : d })
  }
  // What one setting (a camera at one of its sizes) has for each constraint. frameRate: any rate up to the camera's.
  const videoValue = (k, d, w, h) => (k === 'width' ? w : k === 'height' ? h : k === 'aspectRatio' ? w / h : k === 'facingMode' ? d.facingMode : k === 'resizeMode' ? 'none' : d[k])
  // Does the setting meet constraint k's requirement (exact, min, max)?
  function videoMeets(k, c, d, w, h) {
    const p = parse(c)
    if (k === 'frameRate') {
      if (d.openRate !== undefined) return !((p.exact !== undefined && wholeRate(p.exact) !== d.openRate) || (p.min !== undefined && wholeRate(p.min) > d.openRate) || (p.max !== undefined && wholeRate(p.max) < d.openRate))
      return !((p.exact !== undefined && (p.exact > d.maxFrameRate || p.exact <= 0)) || (p.min !== undefined && p.min > d.maxFrameRate) || (p.max !== undefined && p.max <= 0))
    }
    const v = videoValue(k, d, w, h)
    if (k === 'deviceId' || k === 'groupId' || k === 'facingMode' || k === 'resizeMode') {
      if (p.exact === undefined) return true
      const want = list(p.exact).map(String)
      return want.includes(String(v)) || (k === 'deviceId' && want.includes('default') && d.first)
    }
    const eps = k === 'aspectRatio' ? 1e-3 : 0
    return !((p.exact !== undefined && Math.abs(v - p.exact) > eps) || (p.min !== undefined && v < p.min - eps) || (p.max !== undefined && v > p.max + eps))
  }
  // A camera runs at a whole number of frames a second (NTSC's 29.97 is 30 here).
  const wholeRate = (r) => Math.round(Number(r))
  const VIDEO_KEYS = ['deviceId', 'groupId', 'facingMode', 'resizeMode', 'width', 'height', 'aspectRatio', 'frameRate']
  // The spec's fitness distance of a setting from the ideal values: 0 is a perfect fit.
  function videoDistance(c, d, w, h) {
    let dist = 0
    for (const k of VIDEO_KEYS) {
      if (c[k] === undefined || k === 'frameRate') continue
      const p = parse(c[k]), ideal = p.ideal
      if (ideal === undefined || ideal === null) continue
      const v = videoValue(k, d, w, h)
      if (typeof v === 'number') { const i = Number(ideal); if (Number.isFinite(i) && i !== v) dist += Math.abs(v - i) / Math.max(Math.abs(v), Math.abs(i)) }
      else if (!list(ideal).map(String).includes(String(v))) dist += 1
    }
    return dist
  }
  // The camera, size and rate for a getUserMedia video constraint set: { device, width, height, frameRate }, or
  // { unmet: name } for the first requirement no camera meets at any size.
  function videoPlan(c, devices) {
    devices.forEach((d, i) => { d.first = i === 0; d.index = i })
    const all = []
    for (const d of devices) for (const [w, h] of d.sizes) all.push({ d, w, h })
    if (!all.length) return { none: true }
    const required = VIDEO_KEYS.filter((k) => c[k] !== undefined)
    const ok = all.filter((s) => required.every((k) => videoMeets(k, c[k], s.d, s.w, s.h)))
    if (!ok.length) {
      // The requirement to name: the first that, with those before it, leaves no camera and size (a camera asked
      // for by id that is open at another size than the one required fails on the size, not on the id).
      let left = all
      for (const k of required) { left = left.filter((s) => videoMeets(k, c[k], s.d, s.w, s.h)); if (!left.length) return { unmet: k } }
      return { unmet: required[0] ?? 'width' }
    }
    // How far a size is from a browser's default: what decides among settings that fit the constraints equally.
    const near = (s) => Math.abs(s.w - VIDEO_DEFAULT.width) / Math.max(s.w, VIDEO_DEFAULT.width) + Math.abs(s.h - VIDEO_DEFAULT.height) / Math.max(s.h, VIDEO_DEFAULT.height)
    // The best fit; among equals the first camera (the default device: an open one is shared before another is
    // opened), and of its sizes the one nearest the default.
    let best = null, bestD = Infinity, bestN = Infinity
    for (const s of ok) {
      const dist = videoDistance(c, s.d, s.w, s.h), n = near(s), tied = Math.abs(dist - bestD) <= 1e-9
      if (dist < bestD - 1e-9 || (tied && (s.d.index < best.d.index || (s.d.index === best.d.index && n < bestN - 1e-9)))) { best = s; bestD = dist; bestN = n }
    }
    const p = c.frameRate === undefined ? {} : parse(c.frameRate)
    let rate = Number(p.exact ?? p.ideal ?? VIDEO_DEFAULT.frameRate)
    if (!(rate > 0)) rate = VIDEO_DEFAULT.frameRate
    if (p.max !== undefined && rate > p.max) rate = p.max
    if (p.min !== undefined && rate < p.min) rate = p.min
    return { device: best.d, width: best.w, height: best.h, frameRate: best.d.openRate ?? Math.max(1, Math.min(wholeRate(rate), best.d.maxFrameRate)) }
  }
  // An open camera keeps its size and rate: the first requirement of `c` that what is open does not meet, or null.
  function videoUnmet(c, info) {
    const d = { deviceId: info.deviceId, groupId: info.groupId, facingMode: info.facingMode, maxFrameRate: info.frameRate, first: true }
    for (const k of VIDEO_KEYS) {
      if (c[k] === undefined) continue
      // against the whole rate the camera runs at, each bound rounded as videoPlan rounds what it opens with
      // ({ exact: 29.97 } is a camera at 30)
      if (k === 'frameRate') { const p = parse(c[k]); if ((p.exact !== undefined && wholeRate(p.exact) !== info.frameRate) || (p.min !== undefined && wholeRate(p.min) > info.frameRate) || (p.max !== undefined && wholeRate(p.max) < info.frameRate)) return k; continue }
      if (!videoMeets(k, c[k], d, info.width, info.height)) return k
    }
    return null
  }

  // ------------------------------------------------------------------------------------------------- permission
  // One per kind of device: its state, the PermissionStatus objects that follow it, the request in flight.
  class PermissionStatus extends EventTarget {
    constructor(p) { super(); this[HANDLERS] = Object.create(null); this.name = p.name; this._p = p }
    get state() { return this._p.state }
  }
  handlers(PermissionStatus, ['change'])
  const permission = (name, native) => {
    const p = { name, native, state: native.permission(), statuses: new Set(), asking: null }
    p.set = (s) => {
      if (s === p.state) return
      p.state = s
      for (const st of p.statuses) st.dispatchEvent(new Event('change'))
    }
    // Was this request granted? Not the permission's state: a dialog that was dismissed leaves that 'prompt'.
    p.ask = () => p.asking ?? (p.asking = new Promise((resolve) => native.request((s) => { p.asking = null; resolve(s === 'granted') })))
    return p
  }
  const micPermission = N ? permission('microphone', N) : null, camPermission = C ? permission('camera', C) : null
  const perms = g.navigator.permissions, query0 = perms?.query?.bind(perms)
  if (perms) perms.query = (d) => {
    const p = d?.name === 'microphone' ? micPermission : d?.name === 'camera' ? camPermission : null
    if (!p) return query0(d)
    p.set(p.native.permission())  // the person may have changed it in the system's settings meanwhile
    const s = new PermissionStatus(p); p.statuses.add(s)
    return Promise.resolve(s)
  }

  // ------------------------------------------------------------------------------------------------- tracks
  const INFO = new Float64Array(4)  // __native.camera.frame's [seq, width, height, timeMs]
  let watching = 0                  // <video> elements playing a camera: 'frame' events only while there are some
  // A track knows its elements weakly (a WeakRef each, kept on the element): a <video> the page dropped with its
  // srcObject still set is collected, and stops counting as one that wants frame events.
  const refOf = (el) => el.__videoRef ?? Object.defineProperty(el, '__videoRef', { value: typeof WeakRef === 'function' ? new WeakRef(el) : { deref: () => el } }).__videoRef
  const unwatch = () => { if (--watching === 0) C.watch(false) }
  const dropped = g.FinalizationRegistry ? new g.FinalizationRegistry(({ track, ref }) => { if (track._elements.delete(ref)) unwatch() }) : null
  class MediaStreamTrack extends EventTarget {
    constructor(key, info, constraints, kind = 'audio') {
      if (key !== TOKEN) throw new TypeError('Illegal constructor')
      super(); this[HANDLERS] = Object.create(null)
      this.kind = kind; this.id = g.crypto.randomUUID(); this.label = info.label ?? ''; this.contentHint = ''
      this._info = info; this._nid = info.id; this._constraints = constraints ? { ...constraints } : {}
      this._video = kind === 'video'
      if (this._video) {
        this._enabled = true; this._state = info.id ? 'live' : 'ended'; this._streams = new Set(); this._remote = false
        this._muted = !!info.muted; this._seq = 0; this._buf = null; this._frameNow = null; this._black = null; this._elements = new Set()
        if (this._nid) { byIdV.set(this._nid, this); if (this._state === 'live') live.add(this) }
        return
      }
      // A remote track (an RTCRtpReceiver's, rtc/): live from the start, its native id given once the transceiver
      // has one (_setNative); the rtc binding owns it, so stop() and enabled touch no capture.
      this._remote = !!info.remote
      this._enabled = true; this._state = info.id || this._remote ? 'live' : 'ended'; this._streams = new Set()
      if (this._nid && !this._remote) { byId.set(this._nid, this); if (this._state === 'live') live.add(this) }
    }
    _setNative(nid) { this._nid = nid; if (!this._enabled) this._remoteEnabled() }
    _remoteEnabled() { if (this._nid) g.__native.rtc?.audioRemoteEnabled?.(this._nid, this._enabled) }
    get enabled() { return this._enabled }
    set enabled(v) { this._enabled = !!v; if (this._video) return; if (this._remote) this._remoteEnabled(); else if (this._nid && this._state === 'live') N.setEnabled(this._nid, this._enabled) }
    get muted() { return this._video ? this._muted : false }
    get readyState() { return this._state }
    stop() { this._end(false) }
    // The track ends: by stop() (no event, as the spec says), or because its device went away ('ended').
    _end(fire) {
      if (this._state === 'ended') return
      // A <video> showing a camera keeps the last frame: taken now, while the track can still be read.
      if (this._video && this._elements.size) this._frame()
      this._state = 'ended'; live.delete(this)
      // Out of the id map: nothing native speaks of an ended track again, and the map would otherwise hold it, and a
      // camera track's frame buffer (4.9 MB at 1280x960), for as long as the page runs. Once the page lets go of
      // it too, the registry forgets its native id.
      if (this._video) { if (this._nid) { C.stop(this._nid); byIdV.delete(this._nid); if (reg) reg.register(this, 'v' + this._nid) } }
      else if (this._nid && !this._remote) { N.stop(this._nid); byId.delete(this._nid); if (reg) reg.register(this, this._nid) }
      // Its <video> elements keep its last frame, but no frame event is owed them any more (the last one gone,
      // native stops sending them).
      // Each element hears of the last frame, if it has not yet, and one still waiting for a first frame is told
      // there will be none (video.js: its play() is refused).
      if (this._video) for (const el of this._shown()) { el.__videoFrame(); this._detach(el); el.__videoEnded() }
      if (fire) this.dispatchEvent(new Event('ended'))
      for (const s of this._streams) s._trackEnded()
    }
    // ---- video: frames ----
    // Has the camera delivered a frame (a <video> is ready from then on)?
    _hasFrame() { return this._frameNow !== null || (this._state === 'live' && C.seq(this._nid) > 0) }
    // The newest frame's number, without reading its pixels (a <video> tells a new frame from one it has presented).
    _seqNow() { return this._state === 'live' ? C.seq(this._nid) : this._frameNow !== null ? this._frameNow.seq : 0 }
    // The current frame as an image source, { width, height, __rgba, __premultiplied, seq, time }, or null before
    // the first. Copied out of native only when its number moved; the object and its buffer are reused, so a
    // caller that keeps pixels copies them. A disabled track is black; an ended or muted one keeps its last frame.
    _frame() {
      if (this._state === 'live') {
        const s = C.seq(this._nid)
        if (s && s !== this._seq) {
          let buf = this._buf ?? (this._buf = new Uint8Array(this._info.width * this._info.height * 4))
          let copied = C.frame(this._nid, buf, INFO)
          // Not the size it opened with, smaller (the copy fitted, into a buffer too large to be an image of that
          // size) or larger (it did not): a buffer of the frame's size, and the track's size follows the camera.
          if (INFO[0] && INFO[1] * INFO[2] * 4 !== buf.byteLength) {
            buf = this._buf = new Uint8Array(INFO[1] * INFO[2] * 4)
            copied = C.frame(this._nid, buf, INFO)
            this._info = { ...this._info, width: INFO[1], height: INFO[2] }
          }
          if (copied && INFO[0] && buf.byteLength === INFO[1] * INFO[2] * 4) {
            this._seq = INFO[0]
            const f = this._frameNow ?? (this._frameNow = { width: 0, height: 0, __rgba: null, __premultiplied: true, seq: 0, time: 0 })
            f.width = INFO[1]; f.height = INFO[2]; f.__rgba = buf; f.seq = INFO[0]; f.time = INFO[3]
          }
        }
      }
      const f = this._frameNow
      if (f === null || this._enabled) return f
      let b = this._black
      if (!b || b.width !== f.width || b.height !== f.height) {
        const px = new Uint8Array(f.width * f.height * 4); for (let i = 3; i < px.length; i += 4) px[i] = 255
        b = this._black = { width: f.width, height: f.height, __rgba: px, __premultiplied: true, seq: 0, time: 0 }
      }
      b.seq = f.seq; b.time = f.time
      return b
    }
    // A <video> shows this track (video.js): it hears of each new frame while it does.
    _attach(el) {
      const ref = refOf(el)
      if (this._state !== 'live' || this._elements.has(ref)) return
      this._elements.add(ref); if (dropped) dropped.register(el, { track: this, ref }, ref)
      if (++watching === 1) C.watch(true)
    }
    _detach(el) {
      const ref = refOf(el)
      if (!this._elements.delete(ref)) return
      if (dropped) dropped.unregister(ref)
      unwatch()
    }
    // The elements showing this track that are still there.
    _shown() { const out = []; for (const ref of this._elements) { const el = ref.deref(); if (el) out.push(el) } return out }
    _setMuted(m) { if (this._muted === m || this._state !== 'live') return; this._muted = m; this.dispatchEvent(new Event(m ? 'mute' : 'unmute')) }
    clone() {
      if (this._video) {
        if (this._state === 'ended') return new MediaStreamTrack(TOKEN, { ...this._info, id: 0 }, this._constraints, 'video')
        const i = this._info, r = C.open(i.deviceId, i.width, i.height, i.frameRate)
        const t = new MediaStreamTrack(TOKEN, typeof r === 'string' ? { ...i, id: 0 } : r, this._constraints, 'video')
        t.enabled = this._enabled
        return t
      }
      if (this._remote) { const t = new MediaStreamTrack(TOKEN, { ...this._info, id: this._nid, remote: true }, {}); if (this._state === 'ended') t._state = 'ended'; return t }
      if (this._state === 'ended') return new MediaStreamTrack(TOKEN, { ...this._info, id: 0 }, this._constraints)
      const r = N.open(processing(this._constraints, capsNow()))
      const t = new MediaStreamTrack(TOKEN, typeof r === 'string' ? { ...this._info, id: 0 } : r, this._constraints)
      t.enabled = this._enabled
      return t
    }
    getSettings() {
      const i = this._info
      if (this._video) return { deviceId: i.deviceId, groupId: i.groupId, width: i.width, height: i.height, aspectRatio: i.width / i.height, frameRate: i.frameRate, facingMode: i.facingMode || undefined, resizeMode: 'none' }
      return { deviceId: i.deviceId, groupId: i.groupId, sampleRate: i.sampleRate, sampleSize: 16, channelCount: 1, echoCancellation: i.echoCancellation, autoGainControl: i.autoGainControl, noiseSuppression: i.noiseSuppression }
    }
    getConstraints() { return { ...this._constraints } }
    getCapabilities() {
      if (this._video) return videoCapabilities(cameras().find((d) => d.deviceId === this._info.deviceId) ?? { ...this._info, sizes: [[this._info.width, this._info.height]], maxFrameRate: this._info.frameRate })
      const c = capsNow(), r = this._info.sampleRate
      return { deviceId: this._info.deviceId, groupId: this._info.groupId, sampleRate: { min: r, max: r }, sampleSize: c.sampleSize, channelCount: c.channelCount, echoCancellation: c.echoCancellation, autoGainControl: c.autoGainControl, noiseSuppression: c.noiseSuppression }
    }
    // The device is shared and keeps the processing it opened with: a requirement it does not meet now fails.
    applyConstraints(c = {}) {
      if (c === null || typeof c !== 'object') return Promise.reject(new TypeError('applyConstraints: constraints must be an object'))
      const bad = this._state !== 'live' ? null : this._video ? videoUnmet(c, this._info) : unmet(c, capsNow(), this._info)
      if (bad) return Promise.reject(new OverconstrainedError(bad, `${bad} cannot be satisfied by the open device`))
      this._constraints = { ...c }
      return Promise.resolve()
    }
  }
  handlers(MediaStreamTrack, ['ended', 'mute', 'unmute'])
  const videoCapabilities = (d) => {
    const ws = d.sizes.map((s) => s[0]), hs = d.sizes.map((s) => s[1]), rs = d.sizes.map((s) => s[0] / s[1])
    return { deviceId: d.deviceId, groupId: d.groupId, facingMode: d.facingMode ? [d.facingMode] : [], width: { min: Math.min(...ws), max: Math.max(...ws) }, height: { min: Math.min(...hs), max: Math.max(...hs) },
      aspectRatio: { min: Math.min(...rs), max: Math.max(...rs) }, frameRate: { min: 1, max: d.maxFrameRate }, resizeMode: ['none'] }
  }
  if (N) N.onEvent((kind, id) => {
    if (kind === 'ended') byId.get(id)?._end(true)
    else if (kind === 'devicechange') devices.dispatchEvent(new Event('devicechange'))
  })
  if (C) C.onEvent((kind, id) => {
    const t = byIdV.get(id); if (!t) return
    if (kind === 'frame') { for (const el of t._shown()) el.__videoFrame() }
    else if (kind === 'ended') t._end(true)
    else if (kind === 'mute') t._setMuted(true)
    else if (kind === 'unmute') t._setMuted(false)
  })

  // ------------------------------------------------------------------------------------------------- streams
  class MediaStream extends EventTarget {
    constructor(arg) {
      super(); this[HANDLERS] = Object.create(null)
      this.id = g.crypto.randomUUID(); this._tracks = []; this._active = false
      const tracks = arg instanceof MediaStream ? arg.getTracks() : arg === undefined ? [] : Array.isArray(arg) ? arg : null
      if (!tracks) throw new TypeError('MediaStream: expected a MediaStream or an array of MediaStreamTracks')
      for (const t of tracks) { if (!(t instanceof MediaStreamTrack)) throw new TypeError('MediaStream: not a MediaStreamTrack'); this._add(t) }
      this._active = this.active
    }
    get active() { return this._tracks.some((t) => t.readyState === 'live') }
    getTracks() { return this._tracks.slice() }
    getAudioTracks() { return this._tracks.filter((t) => t.kind === 'audio') }
    getVideoTracks() { return this._tracks.filter((t) => t.kind === 'video') }
    getTrackById(id) { return this._tracks.find((t) => t.id === id) ?? null }
    addTrack(t) { if (!(t instanceof MediaStreamTrack)) throw new TypeError('addTrack: not a MediaStreamTrack'); this._add(t); this._active = this.active }
    removeTrack(t) {
      if (!(t instanceof MediaStreamTrack)) throw new TypeError('removeTrack: not a MediaStreamTrack')
      const i = this._tracks.indexOf(t); if (i < 0) return
      this._tracks.splice(i, 1); t._streams.delete(this); this._trackEnded()
    }
    clone() { return new MediaStream(this._tracks.map((t) => t.clone())) }
    _add(t) { if (this._tracks.includes(t)) return; this._tracks.push(t); t._streams.add(this) }
    // Chrome's 'inactive' (the spec's former oninactive): once no track is live, after the task that ended the last.
    _trackEnded() { if (!this._active || this.active) return; this._active = false; later(() => this.dispatchEvent(new Event('inactive'))) }
  }
  handlers(MediaStream, ['addtrack', 'removetrack', 'active', 'inactive'])

  // ------------------------------------------------------------------------------------------------- devices
  class MediaDeviceInfo {
    constructor(key, d) { if (key !== TOKEN) throw new TypeError('Illegal constructor'); this.deviceId = d.deviceId; this.kind = d.kind; this.label = d.label; this.groupId = d.groupId }
    toJSON() { return { deviceId: this.deviceId, kind: this.kind, label: this.label, groupId: this.groupId } }
  }
  class InputDeviceInfo extends MediaDeviceInfo {
    getCapabilities() { if (!this.deviceId) return {}; if (this.kind === 'videoinput') { const d = cameras().find((x) => x.deviceId === this.deviceId); return d ? videoCapabilities(d) : {} } const c = capsNow(); return { deviceId: this.deviceId, groupId: this.groupId, channelCount: c.channelCount, sampleSize: c.sampleSize, echoCancellation: c.echoCancellation, autoGainControl: c.autoGainControl, noiseSuppression: c.noiseSuppression } }
  }
  class MediaDevices extends EventTarget {
    constructor(key) { if (key !== TOKEN) throw new TypeError('Illegal constructor'); super(); this[HANDLERS] = Object.create(null) }
    getSupportedConstraints() { return Object.fromEntries(SUPPORTED.map((k) => [k, true])) }
    // Until the page has the permission, browsers list each kind of device once with no id and no label.
    enumerateDevices() {
      const out = []
      if (N) {
        const granted = N.permission() === 'granted'
        for (const d of N.devices()) out.push(new InputDeviceInfo(TOKEN, granted ? { kind: 'audioinput', ...d } : { kind: 'audioinput', deviceId: '', groupId: '', label: '' }))
      }
      if (C) {
        // Before the grant one nameless camera, whatever native lists: a headset shows its cameras only once the
        // permission is there, and a page that looks for a videoinput before it offers its camera would never ask.
        if (C.permission() === 'granted') for (const d of cameras()) out.push(new InputDeviceInfo(TOKEN, { kind: 'videoinput', deviceId: d.deviceId, groupId: d.groupId, label: d.label }))
        else out.push(new InputDeviceInfo(TOKEN, { kind: 'videoinput', deviceId: '', groupId: '', label: '' }))
      }
      return Promise.resolve(out)
    }
    async getUserMedia(c) {
      if (c === null || typeof c !== 'object') throw new TypeError("getUserMedia: constraints must be an object")
      if (!c.audio && !c.video) throw new TypeError('getUserMedia: at least one of audio and video must be requested')
      // A kind this host was not built with has no device, and neither has a headset whose cameras stay hidden.
      if ((c.video && !C) || (c.audio && !N)) throw err('NotFoundError', 'Requested device not found')
      const ac = typeof c.audio === 'object' ? c.audio : {}, vc = typeof c.video === 'object' ? c.video : {}
      let caps = null
      if (c.audio) {
        if (!N.devices().length) throw err('NotFoundError', 'Requested device not found')
        caps = capsNow()
        const bad = unmet(ac, caps, null)
        if (bad) throw new OverconstrainedError(bad, `${bad} cannot be satisfied`)
      }
      // The permissions first, each asked for where it is still 'prompt'; nothing opens until both are granted.
      for (const [wanted, p] of [[c.audio, micPermission], [c.video, camPermission]]) {
        if (!wanted) continue
        let state = p.native.permission(), dismissed = false
        // 'denied' on an earlier run's record alone is asked about once more (native's mayAsk): the permission may
        // have been reset since, in the system's settings or by Android's auto-reset of an unused app, and only a
        // request finds that out. Where it is still refused the answer comes at once, and settles it for this run.
        if (state === 'prompt' || (state === 'denied' && typeof p.native.mayAsk === 'function' && p.native.mayAsk() === true)) {
          const ok = await p.ask()
          state = ok ? 'granted' : p.native.permission()
          dismissed = state === 'prompt'  // not answered: the next call asks again, as after a dismissed prompt in a browser
        }
        p.set(state)
        if (state !== 'granted') throw err('NotAllowedError', dismissed ? 'Permission dismissed' : 'Permission denied')
      }
      const tracks = [], fail = (e) => { for (const t of tracks) t.stop(); throw e }
      if (c.video) {
        // The cameras are listed once the permission is there (a headset shows none before).
        const plan = videoPlan(vc, camerasNow())
        if (plan.none) fail(err('NotFoundError', 'Requested device not found'))
        if (plan.unmet) fail(new OverconstrainedError(plan.unmet, `${plan.unmet} cannot be satisfied`))
        const r = C.open(plan.device.deviceId, plan.width, plan.height, plan.frameRate)
        if (typeof r === 'string') fail(fromNative(r))
        const track = new MediaStreamTrack(TOKEN, r, vc, 'video'); tracks.push(track)
        const late = videoUnmet(vc, r)  // a camera that was open already keeps the size and rate it has
        if (late) fail(new OverconstrainedError(late, `${late} cannot be satisfied by the open camera`))
      }
      if (c.audio) {
        const r = N.open(processing(ac, caps))
        if (typeof r === 'string') fail(fromNative(r))
        const track = new MediaStreamTrack(TOKEN, r, ac); tracks.unshift(track)
        const late = unmet(ac, caps, r)  // the rate, now that the device is open
        if (late) fail(new OverconstrainedError(late, `${late} cannot be satisfied`))
      }
      return new MediaStream(tracks)
    }
  }
  handlers(MediaDevices, ['devicechange'])
  const devices = new MediaDevices(TOKEN)
  Object.defineProperty(g.navigator, 'mediaDevices', { value: devices, enumerable: true, configurable: true })

  // ------------------------------------------------------------------------------------------------- Web Audio
  // MediaStreamAudioSourceNode: the stream's first audio track by id (as the spec picks it), read by a native graph
  // node at the context's rate. AudioContext only: an OfflineAudioContext has no createMediaStreamSource and the
  // constructor refuses it, as in browsers.
  let MediaStreamAudioSourceNode
  if (A && typeof A.setInput === 'function' && typeof g.AudioNode === 'function' && typeof g.AudioContext === 'function') {
    MediaStreamAudioSourceNode = class MediaStreamAudioSourceNode extends g.AudioNode {
      constructor(ctx, opts) {
        if (!(ctx instanceof g.AudioContext)) throw new TypeError("MediaStreamAudioSourceNode: parameter 1 is not of type 'AudioContext'")
        const stream = opts?.mediaStream
        if (!(stream instanceof MediaStream)) throw new TypeError("MediaStreamAudioSourceNode: member mediaStream is not a MediaStream")
        const tracks = stream.getAudioTracks()
        if (!tracks.length) throw err('InvalidStateError', 'MediaStream has no audio track')
        if (ctx.state === 'closed') throw err('InvalidStateError', 'the AudioContext is closed')
        const track = tracks.slice().sort((a, b) => (a.id < b.id ? -1 : a.id > b.id ? 1 : 0))[0]
        super(ctx, A.createNode(ctx._id, 'mediaStream'), 0, 1)
        this._stream = stream; this._track = track
        if (track.readyState === 'live' && this._h) A.setInput(this._h, track._nid)
      }
      get mediaStream() { return this._stream }
    }
    g.AudioContext.prototype.createMediaStreamSource = function createMediaStreamSource(stream) { return new MediaStreamAudioSourceNode(this, { mediaStream: stream }) }
  }

  // For rtc/ (RTCRtpReceiver.track): a live remote audio track, its native id set when its transceiver has one.
  Object.defineProperty(g, '__hostMedia', { value: Object.freeze({ remoteTrack: (label = 'remote audio') => new MediaStreamTrack(TOKEN, { id: 0, remote: true, label }, {}) }), configurable: true })

  Object.assign(g, { MediaStream, MediaStreamTrack, MediaStreamTrackEvent, MediaDevices, MediaDeviceInfo, InputDeviceInfo, OverconstrainedError })
  g.webkitMediaStream = MediaStream  // webaudio/'s stub set it to its inert class (adapter.js reads it)
  if (MediaStreamAudioSourceNode) g.MediaStreamAudioSourceNode = MediaStreamAudioSourceNode
  // A <video> plays a camera's stream (srcObject); its frames reach WebGL and canvas through __frameSource.
  if (C) installVideoElement(g, { isCameraTrack: (t) => t instanceof MediaStreamTrack && t._video })
  if (N) g.__native.log?.(1, `media: navigator.mediaDevices (microphone, ${N.platform}), permission ${micPermission.state}`)
  if (C) g.__native.log?.(1, `media: navigator.mediaDevices (camera, ${C.platform}), permission ${camPermission.state}`)
}
