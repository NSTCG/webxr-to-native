import test from 'node:test'; import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { fakeGL, last } from './webgl-fake-gl.js'
import { install as installCore } from '../src/dom-lite/index.js'
import { install as installImages } from '../src/images/index.js'
import { install as installWebGL } from '../src/webgl/index.js'
import { install as installMedia } from '../src/media/index.js'

// A fake __native.camera (host/camera/camera_bind.cpp): two cameras as a Quest lists them, frames the test pushes.
function fakeCamera({ answer = 'granted', perm = 'prompt', hidden = false } = {}) {
  let nextId = 1, onEvent = null, watching = false
  const calls = [], tracks = new Map(), opened = new Map()  // deviceId -> { width, height, frameRate, seq, px, live }
  const list = [
    { deviceId: '50', groupId: 'gl', label: 'camera2 50, facing back (left)', facingMode: 'environment', sizes: [320, 240, 640, 480, 1280, 960, 1280, 1280], maxFrameRate: 60 },
    { deviceId: '51', groupId: 'gr', label: 'camera2 51, facing back (right)', facingMode: 'environment', sizes: [320, 240, 640, 480, 1280, 960, 1280, 1280], maxFrameRate: 60 },
  ]
  const C = {
    platform: 'test', calls, tracks, opened, answer,
    // record: the state is 'denied' on an earlier run's marker alone (native's mayAsk); a request clears that
    record: false, mayAsk: () => C.record,
    permission: () => perm,
    // answer 'dismiss': the dialog went away unanswered (the request is refused, the permission stays 'prompt')
    request: (cb) => { calls.push(['request']); setImmediate(() => { C.record = false; if (C.answer === 'dismiss') { perm = 'prompt'; return cb('denied') } perm = C.answer; cb(C.answer) }) },
    devices: () => (hidden && perm !== 'granted' ? [] : list),
    open: (deviceId, width, height, frameRate) => {
      calls.push(['open', deviceId, width, height, frameRate]); if (perm !== 'granted') return 'NotAllowedError: not granted'
      const d = list.find((x) => x.deviceId === deviceId) ?? (deviceId === '' || deviceId === 'default' ? list[0] : null)
      if (!d) return 'NotFoundError: Requested device not found'
      let o = opened.get(d.deviceId)
      if (!o) { o = { width, height, frameRate, seq: 0, px: null, live: 0, time: 0 }; opened.set(d.deviceId, o) }
      o.live++
      const id = nextId++; tracks.set(id, { dev: d.deviceId, live: true })
      return { id, deviceId: d.deviceId, groupId: d.groupId, label: d.label, facingMode: d.facingMode, width: o.width, height: o.height, frameRate: o.frameRate, muted: false }
    },
    stop: (id) => { calls.push(['stop', id]); const t = tracks.get(id); if (!t.live) return; t.live = false; const o = opened.get(t.dev); if (--o.live === 0) opened.delete(t.dev) },
    release: (id) => calls.push(['release', id]),
    seq: (id) => { const t = tracks.get(id); return t && t.live ? opened.get(t.dev).seq : 0 },
    frame: (id, dst, info) => {
      calls.push(['frame', id]); const t = tracks.get(id); info.fill(0)
      if (!t || !t.live) return false
      const o = opened.get(t.dev); info[0] = o.seq; info[1] = o.width; info[2] = o.height; info[3] = o.time
      if (!o.seq || !dst || dst.byteLength < o.width * o.height * 4) return false
      dst.set(o.px); return true
    },
    watch: (on) => { calls.push(['watch', on]); watching = on },
    onEvent: (f) => { onEvent = f },
    stats: () => ({}),
    // test side: the camera delivers a frame filled with `v` (alpha 255), its first pixel `first`
    push: (deviceId, v, first = [v, v, v]) => {
      const o = opened.get(deviceId); o.seq++; o.time += 33
      o.px = new Uint8Array(o.width * o.height * 4).fill(v); for (let i = 3; i < o.px.length; i += 4) o.px[i] = 255
      o.px.set(first, 0)
      if (watching) for (const [id, t] of tracks) if (t.live && t.dev === deviceId) onEvent('frame', id)
    },
    // the camera starts delivering at another size than it opened with
    resize: (deviceId, w, h) => { const o = opened.get(deviceId); o.width = w; o.height = h },
    emit: (...a) => onEvent(...a),
    watching: () => watching,
    setPerm: (p) => { perm = p },
  }
  return C
}
function sandbox(opts = {}, { media } = {}) {
  const g = Object.create(null)
  const C = fakeCamera(opts), gl = fakeGL()
  g.__native = fakeNative({ camera: C, gl, ...(media ? { media } : {}) }); g.Promise = Promise; g.ArrayBuffer = ArrayBuffer
  g.Float32Array = Float32Array; g.Uint8Array = Uint8Array; g.FinalizationRegistry = FinalizationRegistry; g.console = { warn() {}, log() {} }
  installCore(g); installImages(g); installWebGL(g); installMedia(g)
  return { g, C, gl }
}
const tick = (ms = 5) => new Promise((r) => setTimeout(r, ms))

test('without __native.camera a <video> is as before and getUserMedia({ video }) finds no device', async () => {
  const g = Object.create(null); g.__native = fakeNative({}); g.Promise = Promise
  installCore(g); installMedia(g)
  assert.equal(g.navigator.mediaDevices, undefined)
  const v = g.document.createElement('video')
  assert.equal(v.__frameSource, undefined)
  await assert.rejects(v.play(), (e) => e.name === 'NotSupportedError')
})

test('API shape: devices before and after the permission, supported constraints, capabilities', async () => {
  const { g, C } = sandbox()
  const md = g.navigator.mediaDevices
  assert.equal(md.getSupportedConstraints().width, true); assert.equal(md.getSupportedConstraints().facingMode, true)
  assert.equal(md.getSupportedConstraints().echoCancellation, undefined, 'no microphone in this build')
  let devs = await md.enumerateDevices()
  assert.deepEqual(devs.map((d) => [d.kind, d.deviceId, d.label]), [['videoinput', '', '']], 'one nameless entry before the grant')
  const status = await g.navigator.permissions.query({ name: 'camera' }); let changes = 0; status.onchange = () => changes++
  assert.equal(status.state, 'prompt')
  const stream = await md.getUserMedia({ video: true })
  assert.equal(status.state, 'granted'); assert.equal(changes, 1)
  assert.deepEqual(C.calls.filter((c) => c[0] === 'request').length, 1)
  devs = await md.enumerateDevices()
  assert.deepEqual(devs.map((d) => [d.kind, d.deviceId, d.label]), [['videoinput', '50', 'camera2 50, facing back (left)'], ['videoinput', '51', 'camera2 51, facing back (right)']])
  assert.ok(devs[0] instanceof g.InputDeviceInfo)
  assert.deepEqual(devs[0].getCapabilities().width, { min: 320, max: 1280 }); assert.deepEqual(devs[0].getCapabilities().frameRate, { min: 1, max: 60 })
  const t = stream.getVideoTracks()[0]
  assert.equal(stream.getTracks().length, 1); assert.equal(stream.getAudioTracks().length, 0)
  assert.equal(t.kind, 'video'); assert.equal(t.readyState, 'live'); assert.equal(t.label, 'camera2 50, facing back (left)'); assert.equal(t.muted, false)
  assert.deepEqual(t.getSettings(), { deviceId: '50', groupId: 'gl', width: 640, height: 480, aspectRatio: 640 / 480, frameRate: 30, facingMode: 'environment', resizeMode: 'none' })
  assert.deepEqual(t.getCapabilities().height, { min: 240, max: 1280 }); assert.deepEqual(t.getCapabilities().facingMode, ['environment'])
  await assert.rejects(md.getUserMedia({ audio: true }), (e) => e.name === 'NotFoundError')
  await assert.rejects(md.getUserMedia({ audio: true, video: true }), (e) => e.name === 'NotFoundError')
})

test('a headset that lists no camera before the grant: one nameless videoinput all the same, and getUserMedia asks and opens', async () => {
  const { g, C } = sandbox({ hidden: true })
  // a page that looks for a camera before it offers one has to find it, or it never asks
  assert.deepEqual((await g.navigator.mediaDevices.enumerateDevices()).map((d) => [d.kind, d.deviceId, d.label, d.groupId]), [['videoinput', '', '', '']])
  const s = await g.navigator.mediaDevices.getUserMedia({ video: true })
  assert.equal(s.getVideoTracks()[0].getSettings().deviceId, '50')
  assert.equal((await g.navigator.mediaDevices.enumerateDevices()).length, 2)
  assert.equal(C.calls.filter((c) => c[0] === 'request').length, 1)
})

test('getUserMedia rejects as browsers do: a denied permission, no camera, nothing asked', async () => {
  const { g } = sandbox({ answer: 'denied' })
  const md = g.navigator.mediaDevices
  await assert.rejects(md.getUserMedia({}), TypeError)
  await assert.rejects(md.getUserMedia({ video: true }), (e) => e.name === 'NotAllowedError')
  await assert.rejects(md.getUserMedia({ video: true }), (e) => e.name === 'NotAllowedError')
  assert.equal((await g.navigator.permissions.query({ name: 'camera' })).state, 'denied')
})

test('constraints pick the camera, size and rate: the nearest size by fitness distance, 640x480 at 30 by default', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const md = g.navigator.mediaDevices
  const opened = async (video) => { const s = await md.getUserMedia({ video }); const set = s.getVideoTracks()[0].getSettings(); s.getTracks()[0].stop(); return [set.deviceId, set.width, set.height, set.frameRate] }
  assert.deepEqual(await opened(true), ['50', 640, 480, 30])
  assert.deepEqual(await opened({ width: 1280, height: 720 }), ['50', 1280, 960, 30], 'three.js\'s usual ask: the nearest the camera has')
  assert.deepEqual(await opened({ width: { ideal: 1280 }, height: { ideal: 1280 } }), ['50', 1280, 1280, 30])
  assert.deepEqual(await opened({ width: { ideal: 4096 } }), ['50', 1280, 960, 30], 'the widest; the tie goes to the size nearer 640x480')
  assert.deepEqual(await opened({ width: { min: 1000 }, aspectRatio: 1 }), ['50', 1280, 1280, 30])
  assert.deepEqual(await opened({ height: { max: 300 } }), ['50', 320, 240, 30])
  assert.deepEqual(await opened({ deviceId: '51' }), ['51', 640, 480, 30])
  assert.deepEqual(await opened({ deviceId: { exact: '51' }, frameRate: 60 }), ['51', 640, 480, 60])
  assert.deepEqual(await opened({ deviceId: { exact: 'default' } }), ['50', 640, 480, 30])
  assert.deepEqual(await opened({ facingMode: 'environment', frameRate: { max: 15 } }), ['50', 640, 480, 15])
  assert.deepEqual(await opened({ facingMode: 'user' }), ['50', 640, 480, 30], 'an ideal facing the headset lacks is only a preference')
  assert.deepEqual(await opened({ frameRate: { ideal: 240 } }), ['50', 640, 480, 60])
  const over = (video, name) => assert.rejects(md.getUserMedia({ video }), (e) => e instanceof g.OverconstrainedError && e.constraint === name)
  await over({ facingMode: { exact: 'user' } }, 'facingMode')
  await over({ width: { exact: 1920 } }, 'width')
  await over({ width: { min: 2000 } }, 'width')
  await over({ deviceId: { exact: 'elsewhere' } }, 'deviceId')
  await over({ frameRate: { min: 90 } }, 'frameRate')
  await over({ width: { exact: 1280 }, height: { exact: 480 } }, 'height')  // each is possible, not together: the one that could not be added
  assert.equal(C.opened.size, 0, 'nothing left open')
})

test('a camera is shared: a second getUserMedia and a clone get what is open; the last stop closes it', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const md = g.navigator.mediaDevices
  const a = (await md.getUserMedia({ video: { width: 1280, height: 960 } })).getVideoTracks()[0]
  const b = (await md.getUserMedia({ video: true })).getVideoTracks()[0]
  assert.equal(b.getSettings().width, 1280, 'the open camera keeps its size')
  await assert.rejects(md.getUserMedia({ video: { deviceId: { exact: '50' }, width: { exact: 640 } } }), (e) => e.name === 'OverconstrainedError' && e.constraint === 'width')
  assert.equal(C.opened.get('50').live, 2); assert.equal(C.calls.filter((c) => c[0] === 'open').length, 2, 'refused before anything was opened')
  const c = a.clone()
  assert.equal(c.kind, 'video'); assert.equal(c.readyState, 'live'); assert.notEqual(c.id, a.id); assert.equal(C.opened.get('50').live, 3)
  await assert.rejects(a.applyConstraints({ width: { exact: 640 } }), (e) => e.constraint === 'width')
  await a.applyConstraints({ width: { min: 1000 }, frameRate: 30 })
  const other = (await md.getUserMedia({ video: { deviceId: { exact: '51' } } })).getVideoTracks()[0]
  assert.equal(C.opened.size, 2, 'the two cameras run side by side')
  a.stop(); b.stop(); other.stop()
  assert.equal(C.opened.size, 1); c.stop(); assert.equal(C.opened.size, 0)
  assert.equal(a.clone().readyState, 'ended')
})

test('<video>: ready with the first frame, play() settles then, events in order, frame callbacks per frame', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const stream = await g.navigator.mediaDevices.getUserMedia({ video: true })
  const v = g.document.createElement('video'), events = []
  for (const e of ['loadedmetadata', 'loadeddata', 'resize', 'canplay', 'canplaythrough', 'play', 'playing', 'pause', 'emptied']) v.addEventListener(e, () => events.push(e))
  assert.equal(v.srcObject, null)
  v.srcObject = stream
  assert.equal(v.srcObject, stream); assert.equal(C.watching(), true); assert.equal(v.readyState, 0); assert.equal(v.videoWidth, 0)
  assert.equal(v.__frameSource(), null, 'no frame yet')
  let played = false; const p = v.play().then(() => { played = true })
  await tick(); assert.equal(played, false, 'play() waits for the camera'); assert.deepEqual(events, ['play'])
  let calls = 0, meta = null; const cb = (t, m) => { calls++; meta = m; v.requestVideoFrameCallback(cb) }
  const first = v.requestVideoFrameCallback(cb); assert.equal(typeof first, 'number')
  C.push('50', 10); await p
  assert.deepEqual(events, ['play', 'loadedmetadata', 'loadeddata', 'resize', 'canplay', 'canplaythrough', 'playing'])
  assert.equal(v.videoWidth, 640); assert.equal(v.videoHeight, 480); assert.equal(v.readyState, 4); assert.equal(v.paused, false)
  assert.equal(calls, 1); assert.equal(meta.width, 640); assert.equal(meta.height, 480); assert.equal(meta.presentedFrames, 1)
  C.push('50', 20); C.push('50', 30)
  assert.equal(calls, 3); assert.equal(meta.presentedFrames, 3)
  assert.equal(C.calls.filter((c) => c[0] === 'frame').length, 0, 'nothing read the pixels: nothing was copied')
  const cancelled = v.requestVideoFrameCallback(() => assert.fail('cancelled')); v.cancelVideoFrameCallback(cancelled)
  C.push('50', 40); assert.equal(calls, 4)
  assert.equal(v.getVideoPlaybackQuality().totalVideoFrames, 4)
  await tick(20); assert.ok(v.currentTime > 0)
  // paused: no callbacks, the picture holds
  v.pause(); assert.equal(v.paused, true); assert.equal(events.at(-1), 'pause')
  const held = v.__frameSource(); assert.equal(held.__rgba[4], 40)
  C.push('50', 50); assert.equal(calls, 4); assert.equal(v.__frameSource().__rgba[4], 40)
  await v.play(); assert.equal(events.at(-1), 'playing'); assert.equal(v.__frameSource().__rgba[4], 50)
  // a second element on the running track is ready without a new frame
  const w = g.document.createElement('video'); w.autoplay = true; let ready = 0; w.onloadedmetadata = () => ready++
  w.srcObject = stream; await tick()
  assert.equal(ready, 1); assert.equal(w.videoWidth, 640); assert.equal(w.paused, false)
  // taken off: no more frame events once no element shows a camera
  v.srcObject = null; assert.equal(events.at(-1), 'emptied'); assert.equal(v.videoWidth, 0); assert.equal(C.watching(), true)
  w.srcObject = null; assert.equal(C.watching(), false)
  await assert.rejects(v.play(), (e) => e.name === 'NotSupportedError', 'without a stream it is a file <video> again')
})

test('play() is interrupted by pause() and by a new srcObject', async () => {
  const { g } = sandbox({ perm: 'granted' })
  const stream = await g.navigator.mediaDevices.getUserMedia({ video: true })
  const v = g.document.createElement('video'); v.srcObject = stream
  const a = v.play(); v.pause(); await assert.rejects(a, (e) => e.name === 'AbortError')
  const b = v.play(); v.srcObject = null; await assert.rejects(b, (e) => e.name === 'AbortError')
})

test('frames reach WebGL, the 2D canvas and createImageBitmap; a copy only when the frame is new', async () => {
  const { g, C, gl } = sandbox({ perm: 'granted' })
  const stream = await g.navigator.mediaDevices.getUserMedia({ video: { width: 320, height: 240 } })
  const track = stream.getVideoTracks()[0]
  const v = g.document.createElement('video'); v.srcObject = stream; v.play()
  const ctx = g.__hostCreateWebGLContext({ width: 8, height: 8 }, {})
  const frames = () => C.calls.filter((c) => c[0] === 'frame').length
  // before the first frame: nothing uploaded, nothing drawn, no bitmap
  const before = gl.calls.length
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, ctx.RGBA, ctx.UNSIGNED_BYTE, v)
  assert.equal(gl.calls.slice(before).filter((c) => c[0] === 'texImage2D').length, 0)
  await assert.rejects(g.createImageBitmap(v), (e) => e.name === 'InvalidStateError')
  C.push('50', 77, [1, 2, 3]); await tick()
  // texImage2D(video): the frame's size (not the element's width/height attributes), its pixels, no premultiply pass
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, ctx.RGBA, ctx.UNSIGNED_BYTE, v)
  let c = last(gl, 'texImage2D')
  assert.deepEqual(c.slice(4, 6), [320, 240]); assert.equal(c[9].byteLength, 320 * 240 * 4); assert.deepEqual(Array.from(c[9].subarray(0, 8)), [1, 2, 3, 255, 77, 77, 77, 255])
  assert.equal(frames(), 1)
  ctx.texSubImage2D(ctx.TEXTURE_2D, 0, 0, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, v)
  c = last(gl, 'texSubImage2D'); assert.deepEqual(c.slice(5, 7), [320, 240])
  assert.equal(frames(), 1, 'the same frame is not copied out again')
  // flipY (three.js's VideoTexture): the first pixel ends in the last row
  ctx.pixelStorei(ctx.UNPACK_FLIP_Y_WEBGL, true)
  ctx.texImage2D(ctx.TEXTURE_2D, 0, ctx.RGBA, 320, 240, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, v)
  c = last(gl, 'texImage2D'); assert.deepEqual(Array.from(c[9].subarray(239 * 320 * 4, 239 * 320 * 4 + 4)), [1, 2, 3, 255])
  ctx.pixelStorei(ctx.UNPACK_FLIP_Y_WEBGL, false)
  // drawImage(video) into a 2D canvas at the frame's own size, and scaled
  const canvas = new g.OffscreenCanvas(320, 240), c2 = canvas.getContext('2d')
  c2.drawImage(v, 0, 0)
  assert.deepEqual(Array.from(c2.getImageData(0, 0, 2, 1).data), [1, 2, 3, 255, 77, 77, 77, 255])
  assert.deepEqual(Array.from(c2.getImageData(319, 239, 1, 1).data), [77, 77, 77, 255])
  const small = new g.OffscreenCanvas(32, 24).getContext('2d'); small.drawImage(v, 0, 0, 32, 24)
  assert.deepEqual(Array.from(small.getImageData(31, 23, 1, 1).data), [77, 77, 77, 255])
  // createImageBitmap(video): a copy that the next frame does not touch
  const bmp = await g.createImageBitmap(v)
  assert.equal(bmp.width, 320); assert.equal(bmp.height, 240)
  C.push('50', 99); await tick()
  c2.drawImage(v, 0, 0); assert.deepEqual(Array.from(c2.getImageData(5, 5, 1, 1).data), [99, 99, 99, 255])
  assert.equal(frames(), 2)
  c2.drawImage(bmp, 0, 0); assert.deepEqual(Array.from(c2.getImageData(5, 5, 1, 1).data), [77, 77, 77, 255])
  // enabled = false: black, opaque; back on: the picture
  track.enabled = false
  c2.drawImage(v, 0, 0); assert.deepEqual(Array.from(c2.getImageData(5, 5, 1, 1).data), [0, 0, 0, 255])
  track.enabled = true
  c2.drawImage(v, 0, 0); assert.deepEqual(Array.from(c2.getImageData(5, 5, 1, 1).data), [99, 99, 99, 255])
  // stopped: the last frame stays on the element
  track.stop(); assert.equal(stream.active, false)
  c2.clearRect(0, 0, 320, 240); c2.drawImage(v, 0, 0); assert.deepEqual(Array.from(c2.getImageData(5, 5, 1, 1).data), [99, 99, 99, 255])
})

test('device events: mute and unmute (the app left the foreground), ended (the camera is gone)', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const stream = await g.navigator.mediaDevices.getUserMedia({ video: true })
  const t = stream.getVideoTracks()[0], seen = []
  t.onmute = () => seen.push('mute'); t.onunmute = () => seen.push('unmute'); t.onended = () => seen.push('ended'); stream.oninactive = () => seen.push('inactive')
  const nid = [...C.tracks.keys()][0]
  C.emit('mute', nid); assert.equal(t.muted, true); C.emit('mute', nid)
  C.emit('unmute', nid); assert.equal(t.muted, false)
  assert.deepEqual(seen, ['mute', 'unmute'])
  C.emit('ended', nid); assert.equal(t.readyState, 'ended')
  await tick()
  assert.deepEqual(seen, ['mute', 'unmute', 'ended', 'inactive'])
  assert.deepEqual(C.calls.filter((c) => c[0] === 'stop'), [['stop', nid]])
  C.emit('frame', 999)  // an id nobody has: ignored
})

test('with the microphone too: one getUserMedia for both, audio track first; a refused camera stops the microphone', async () => {
  const mic = (() => {
    let perm = 'granted', next = 1; const calls = []
    return { platform: 'test', calls, permission: () => perm, request: (cb) => cb(perm), devices: () => [{ deviceId: 'default', groupId: 'g', label: 'Mic' }],
      capabilities: () => ({ echoCancellation: [true, false], noiseSuppression: [true, false], autoGainControl: [true, false] }),
      open: (p) => { const id = next++; calls.push(['open', id]); return { id, label: 'Mic', deviceId: 'default', groupId: 'g', sampleRate: 48000, preset: 'x', ...p } },
      stop: (id) => calls.push(['stop', id]), release() {}, setEnabled: () => true, onEvent() {}, stats: () => ({}) }
  })()
  const { g, C } = sandbox({ perm: 'granted' }, { media: mic })
  const md = g.navigator.mediaDevices
  assert.equal(md.getSupportedConstraints().echoCancellation, true)
  const s = await md.getUserMedia({ audio: true, video: { width: 1280 } })
  assert.deepEqual(s.getTracks().map((t) => t.kind), ['audio', 'video'])
  assert.equal(s.getVideoTracks()[0].getSettings().width, 1280)
  assert.deepEqual((await md.enumerateDevices()).map((d) => d.kind), ['audioinput', 'videoinput', 'videoinput'])
  // the camera is open at 1280: an exact 640 fails, and the microphone track made for that call is not left running
  const opens = mic.calls.filter((c) => c[0] === 'open').length
  await assert.rejects(md.getUserMedia({ audio: true, video: { deviceId: { exact: '50' }, width: { exact: 640 } } }), (e) => e.name === 'OverconstrainedError')
  assert.equal(mic.calls.filter((c) => c[0] === 'open').length, opens, 'the camera is tried first: no microphone was opened')
  assert.equal(C.opened.get('50').live, 1)
  // an audio-only call never touches the camera
  const before = C.calls.length; await md.getUserMedia({ audio: true }); assert.equal(C.calls.length, before)
})

test('readyState constants are on HTMLMediaElement and its elements', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  assert.deepEqual([g.HTMLMediaElement.HAVE_NOTHING, g.HTMLMediaElement.HAVE_METADATA, g.HTMLMediaElement.HAVE_CURRENT_DATA, g.HTMLMediaElement.HAVE_FUTURE_DATA, g.HTMLMediaElement.HAVE_ENOUGH_DATA], [0, 1, 2, 3, 4])
  const v = g.document.createElement('video'), a = g.document.createElement('audio')
  assert.equal(v.HAVE_CURRENT_DATA, 2); assert.equal(a.HAVE_ENOUGH_DATA, 4); assert.equal(g.HTMLVideoElement.HAVE_CURRENT_DATA, 2)
  // the check pages make before drawing a frame
  assert.equal(v.readyState >= v.HAVE_CURRENT_DATA, false)
  v.srcObject = await g.navigator.mediaDevices.getUserMedia({ video: true }); v.play(); C.push('50', 1); await tick()
  assert.equal(v.readyState >= v.HAVE_CURRENT_DATA, true)
})

test('a paused <video> given another stream does not keep the first one\'s frame', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const md = g.navigator.mediaDevices
  const left = await md.getUserMedia({ video: { deviceId: { exact: '50' } } }), right = await md.getUserMedia({ video: { deviceId: { exact: '51' } } })
  const v = g.document.createElement('video'); v.srcObject = left; v.play(); C.push('50', 11); await tick()
  v.pause(); assert.equal(v.__frameSource().__rgba[4], 11)
  v.srcObject = right
  assert.equal(v.__frameSource(), null, 'the other camera has delivered nothing yet')
  await assert.rejects(g.createImageBitmap(v), (e) => e.name === 'InvalidStateError')
  C.push('51', 22); await tick()
  assert.equal(v.paused, true); assert.equal(v.__frameSource().__rgba[4], 22)
})

test('fractional frame rates: a camera runs at the whole rate nearest, and the requirement is held against that', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const md = g.navigator.mediaDevices
  const rate = async (frameRate) => { const s = await md.getUserMedia({ video: { frameRate } }); const r = s.getVideoTracks()[0].getSettings().frameRate; s.getTracks()[0].stop(); return r }
  assert.equal(await rate({ exact: 29.97 }), 30)
  assert.equal(await rate({ max: 29.97 }), 30)
  assert.equal(await rate({ min: 29.97 }), 30)
  assert.equal(await rate({ exact: 23.976 }), 24)
  assert.equal(await rate({ max: 14.4 }), 14)
  assert.equal(await rate(59.94), 60)
  // an open camera at 30 meets { exact: 29.97 } too, and a track's applyConstraints agrees
  const first = (await md.getUserMedia({ video: true })).getVideoTracks()[0]
  const second = (await md.getUserMedia({ video: { frameRate: { exact: 29.97 } } })).getVideoTracks()[0]
  assert.equal(second.getSettings().frameRate, 30)
  await first.applyConstraints({ frameRate: { exact: 29.97 } })
  await assert.rejects(first.applyConstraints({ frameRate: { exact: 25 } }), (e) => e.constraint === 'frameRate')
  await assert.rejects(md.getUserMedia({ video: { deviceId: { exact: '50' }, frameRate: { min: 30.6 } } }), (e) => e.name === 'OverconstrainedError' && e.constraint === 'frameRate')
  await assert.rejects(md.getUserMedia({ video: { frameRate: { min: 60.6 } } }), (e) => e.name === 'OverconstrainedError' && e.constraint === 'frameRate')
  first.stop(); second.stop(); assert.equal(C.opened.size, 0)
})

test('texImage3D and texSubImage3D take a <video>\'s frame', async () => {
  const { g, C, gl } = sandbox({ perm: 'granted' })
  const v = g.document.createElement('video'); v.srcObject = await g.navigator.mediaDevices.getUserMedia({ video: { width: 320, height: 240 } }); v.play()
  const ctx = g.__hostCreateWebGLContext({ width: 8, height: 8 }, {})
  const count = (name) => gl.calls.filter((c) => c[0] === name).length
  // no frame yet: nothing uploaded, nothing thrown
  ctx.texImage3D(ctx.TEXTURE_2D_ARRAY, 0, ctx.RGBA8, 320, 240, 1, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, v)
  ctx.texSubImage3D(ctx.TEXTURE_2D_ARRAY, 0, 0, 0, 0, 320, 240, 1, ctx.RGBA, ctx.UNSIGNED_BYTE, v)
  assert.equal(count('texImage3D'), 0); assert.equal(count('texSubImage3D'), 0)
  C.push('50', 55, [9, 8, 7]); await tick()
  ctx.texImage3D(ctx.TEXTURE_2D_ARRAY, 0, ctx.RGBA8, 320, 240, 1, 0, ctx.RGBA, ctx.UNSIGNED_BYTE, v)
  let c = last(gl, 'texImage3D'); const data = c.find((a) => a instanceof Uint8Array)
  assert.equal(data.byteLength, 320 * 240 * 4); assert.deepEqual(Array.from(data.subarray(0, 8)), [9, 8, 7, 255, 55, 55, 55, 255])
  ctx.texSubImage3D(ctx.TEXTURE_2D_ARRAY, 0, 0, 0, 0, 320, 240, 1, ctx.RGBA, ctx.UNSIGNED_BYTE, v)
  c = last(gl, 'texSubImage3D'); assert.deepEqual(Array.from(c.find((a) => a instanceof Uint8Array).subarray(0, 4)), [9, 8, 7, 255])
})

test('a stopped camera track is let go: once the page drops it, its native id is released', async () => {
  const v8 = await import('node:v8'), vm = await import('node:vm')
  v8.setFlagsFromString('--expose-gc'); const gc = vm.runInNewContext('gc')
  const { g, C } = sandbox({ perm: 'granted' })
  // On and off, as a page with a camera toggle does. In a function of its own, so that nothing of a cycle (the
  // stream, the track, the element) is left in this test's frame; it returns the track's native id.
  const cycle = async (i) => {
    const s = await g.navigator.mediaDevices.getUserMedia({ video: { width: 1280, height: 960 } })
    const v = g.document.createElement('video'); v.srcObject = s; v.play(); C.push('50', i); await tick(1)
    assert.equal(v.__frameSource().__rgba.byteLength, 1280 * 960 * 4)  // the track holds a 4.9 MB frame buffer now
    const id = [...C.tracks.keys()].at(-1)
    s.getTracks()[0].stop(); v.srcObject = null
    return id
  }
  const ids = []
  for (let i = 0; i < 4; i++) ids.push(await cycle(i))
  const released = () => C.calls.filter((c) => c[0] === 'release').map((c) => c[1])
  for (let i = 0; i < 40 && released().length < ids.length; i++) { gc(); await tick(25) }
  assert.deepEqual(released().sort(), ids.slice().sort(), 'every ended track was collected and its id forgotten')
  // a live track is not collected: it captures whether or not the page holds it
  const liveId = await (async () => { await g.navigator.mediaDevices.getUserMedia({ video: true }); return [...C.tracks.keys()].at(-1) })()
  for (let i = 0; i < 4; i++) { gc(); await tick(25) }
  assert.equal(released().includes(liveId), false); assert.equal(C.opened.size, 1)
})

test('a permission dialog nobody answered: this call is refused, the state stays prompt, the next call asks again', async () => {
  const { g, C } = sandbox({ answer: 'dismiss' })
  const md = g.navigator.mediaDevices
  const status = await g.navigator.permissions.query({ name: 'camera' }); let changes = 0; status.onchange = () => changes++
  await assert.rejects(md.getUserMedia({ video: true }), (e) => e.name === 'NotAllowedError' && /dismissed/.test(e.message))
  assert.equal(status.state, 'prompt'); assert.equal(changes, 0)
  await assert.rejects(md.getUserMedia({ video: true }), (e) => e.name === 'NotAllowedError')
  assert.equal(C.calls.filter((c) => c[0] === 'request').length, 2, 'asked again')
  C.answer = 'granted'
  const s = await md.getUserMedia({ video: true })
  assert.equal(s.getVideoTracks()[0].readyState, 'live'); assert.equal(status.state, 'granted'); assert.equal(changes, 1)
  // a real refusal is 'denied', and is not asked again
  const b = sandbox({ answer: 'denied' })
  await assert.rejects(b.g.navigator.mediaDevices.getUserMedia({ video: true }), (e) => e.name === 'NotAllowedError' && /denied/.test(e.message))
  await assert.rejects(b.g.navigator.mediaDevices.getUserMedia({ video: true }), (e) => e.name === 'NotAllowedError')
  assert.equal(b.C.calls.filter((c) => c[0] === 'request').length, 1)
})

test('an ended track stops the frame events its <video> elements asked for', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const md = g.navigator.mediaDevices
  const s = await md.getUserMedia({ video: true }), t = s.getVideoTracks()[0]
  const v = g.document.createElement('video'), w = g.document.createElement('video'); v.srcObject = s; w.srcObject = s; v.play(); w.play()
  C.push('50', 5); await tick(); assert.equal(C.watching(), true)
  t.stop()
  assert.equal(C.watching(), false, 'nothing plays a live camera any more')
  assert.equal(v.__frameSource().__rgba[4], 5, 'the last frame stays')
  v.srcObject = null; w.srcObject = null; assert.equal(C.watching(), false)
  assert.deepEqual(C.calls.filter((c) => c[0] === 'watch').map((c) => c[1]), [true, false], 'counted once each way')
  // the same when the camera goes away under the page, and an element given the dead track asks for nothing
  const s2 = await md.getUserMedia({ video: true }); v.srcObject = s2; assert.equal(C.watching(), true)
  C.emit('ended', [...C.tracks.keys()].at(-1)); assert.equal(C.watching(), false)
  w.srcObject = s2; assert.equal(C.watching(), false)
  // and a live one after that is watched again
  const s3 = await md.getUserMedia({ video: true }); w.srcObject = s3; assert.equal(C.watching(), true)
  let called = 0; w.requestVideoFrameCallback(() => called++); w.play(); C.push('50', 6); await tick(); assert.equal(called, 1)
})

test('a camera that delivers another size than it opened with: the frame is shown at its own size', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const s = await g.navigator.mediaDevices.getUserMedia({ video: { width: 640, height: 480 } }), t = s.getVideoTracks()[0]
  const v = g.document.createElement('video'); let resized = 0; v.addEventListener('resize', () => resized++)
  v.srcObject = s; v.play(); C.push('50', 1); await tick()
  assert.deepEqual([v.videoWidth, v.videoHeight, resized], [640, 480, 1]); assert.equal(v.__frameSource().width, 640)
  // smaller: the copy fits the old buffer, which is no image of that size
  C.resize('50', 320, 240); C.push('50', 2, [7, 7, 7])
  let f = v.__frameSource()
  assert.deepEqual([f.width, f.height, f.__rgba.byteLength], [320, 240, 320 * 240 * 4]); assert.deepEqual(Array.from(f.__rgba.subarray(0, 8)), [7, 7, 7, 255, 2, 2, 2, 255])
  assert.equal(t.getSettings().width, 320)
  C.push('50', 3); assert.deepEqual([v.videoWidth, v.videoHeight, resized], [320, 240, 2], 'the element follows with the next frame')
  // larger: the copy does not fit
  C.resize('50', 1280, 960); C.push('50', 4, [9, 9, 9])
  f = v.__frameSource()
  assert.deepEqual([f.width, f.height, f.__rgba.byteLength], [1280, 960, 1280 * 960 * 4]); assert.deepEqual(Array.from(f.__rgba.subarray(0, 4)), [9, 9, 9, 255])
  const canvas = new g.OffscreenCanvas(1280, 960).getContext('2d'); canvas.drawImage(v, 0, 0)
  assert.deepEqual(Array.from(canvas.getImageData(1279, 959, 1, 1).data), [4, 4, 4, 255])
})

test("'denied' on an earlier run's record alone is asked about once more: a reset permission prompts again", async () => {
  // still refused: one request, answered at once, and that settles it for this run
  const a = sandbox({ perm: 'denied', answer: 'denied' }); a.C.record = true
  const status = await a.g.navigator.permissions.query({ name: 'camera' }); assert.equal(status.state, 'denied')
  await assert.rejects(a.g.navigator.mediaDevices.getUserMedia({ video: true }), (e) => e.name === 'NotAllowedError' && /denied/.test(e.message))
  await assert.rejects(a.g.navigator.mediaDevices.getUserMedia({ video: true }), (e) => e.name === 'NotAllowedError')
  assert.equal(a.C.calls.filter((c) => c[0] === 'request').length, 1); assert.equal(status.state, 'denied')
  // reset since (the system's settings, Android's auto-reset): the dialog shows and its answer counts
  const b = sandbox({ perm: 'denied', answer: 'granted' }); b.C.record = true
  const st = await b.g.navigator.permissions.query({ name: 'camera' }); let changes = 0; st.onchange = () => changes++
  const s = await b.g.navigator.mediaDevices.getUserMedia({ video: true })
  assert.equal(s.getVideoTracks()[0].readyState, 'live'); assert.equal(st.state, 'granted'); assert.equal(changes, 1)
  // reset, and the dialog then dismissed: back to 'prompt', asked again next time
  const c = sandbox({ perm: 'denied', answer: 'dismiss' }); c.C.record = true
  await assert.rejects(c.g.navigator.mediaDevices.getUserMedia({ video: true }), (e) => /dismissed/.test(e.message))
  assert.equal((await c.g.navigator.permissions.query({ name: 'camera' })).state, 'prompt')
  // refused in this run: never asked again
  const d = sandbox({ perm: 'denied' })
  await assert.rejects(d.g.navigator.mediaDevices.getUserMedia({ video: true }), (e) => e.name === 'NotAllowedError')
  assert.equal(d.C.calls.filter((c) => c[0] === 'request').length, 0)
})

test('one camera frame runs a <video>\'s frame callbacks once, whichever way the element hears of it', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const s = await g.navigator.mediaDevices.getUserMedia({ video: true })
  const first = g.document.createElement('video'); first.srcObject = s; first.play(); C.push('50', 1); await tick()  // the camera is running
  // a second element: its srcObject setter looks at the track off a timer, and a frame event lands before that
  const v = g.document.createElement('video'); let calls = 0; const cb = () => { calls++; v.requestVideoFrameCallback(cb) }
  v.srcObject = s; v.play(); v.requestVideoFrameCallback(cb)
  C.push('50', 2)                      // the frame event: frame 2 is presented
  assert.equal(calls, 1)
  await tick()                         // the setter's timer: the same frame, nothing new to present
  assert.equal(calls, 1); assert.equal(v.getVideoPlaybackQuality().totalVideoFrames, 1)
  C.push('50', 3); assert.equal(calls, 2); assert.equal(v.getVideoPlaybackQuality().totalVideoFrames, 2)
  // paused: nothing presented; playing again, the next frame is
  v.pause(); C.push('50', 4); assert.equal(calls, 2)
  await v.play(); C.push('50', 5); assert.equal(calls, 3); assert.equal(v.getVideoPlaybackQuality().totalVideoFrames, 3)
})

test('a camera that is open counts as what it runs at: a requirement it cannot meet goes to the other camera', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const md = g.navigator.mediaDevices
  const settings = async (video) => { const s = (await md.getUserMedia({ video })).getVideoTracks()[0].getSettings(); return [s.deviceId, s.width, s.height, s.frameRate] }
  assert.deepEqual(await settings({ width: 1280, height: 960 }), ['50', 1280, 960, 30])  // the left camera, running from here on
  // no requirement, or one the open camera meets: it is shared, no second camera opened
  assert.deepEqual(await settings(true), ['50', 1280, 960, 30])
  assert.deepEqual(await settings({ width: { min: 1000 } }), ['50', 1280, 960, 30])
  assert.deepEqual(await settings({ frameRate: { exact: 29.97 } }), ['50', 1280, 960, 30])
  assert.equal(C.opened.size, 1)
  // a size it cannot have while it runs: the other camera can
  assert.deepEqual(await settings({ width: { exact: 640 } }), ['51', 640, 480, 30])
  assert.equal(C.opened.size, 2)
  // both running now, at 1280x960 and 640x480, both at 30: a rate or a size neither has is refused before anything opens
  const opens = C.calls.filter((c) => c[0] === 'open').length
  await assert.rejects(md.getUserMedia({ video: { frameRate: { exact: 60 } } }), (e) => e.name === 'OverconstrainedError' && e.constraint === 'frameRate')
  await assert.rejects(md.getUserMedia({ video: { width: { exact: 320 } } }), (e) => e.name === 'OverconstrainedError' && e.constraint === 'width')
  assert.equal(C.calls.filter((c) => c[0] === 'open').length, opens)
  // an ideal picks the running camera that fits it better
  assert.deepEqual(await settings({ width: 640 }), ['51', 640, 480, 30])
  assert.deepEqual(await settings({ width: 1280 }), ['50', 1280, 960, 30])
})

test('play() on a track that ends before its first frame is refused, not left waiting', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const s = await g.navigator.mediaDevices.getUserMedia({ video: true }), t = s.getVideoTracks()[0]
  const v = g.document.createElement('video'); v.srcObject = s
  const p = v.play(); t.stop()
  await assert.rejects(p, (e) => e.name === 'NotSupportedError')
  assert.equal(v.readyState, 0)
  // the camera going away under the page does the same
  const s2 = await g.navigator.mediaDevices.getUserMedia({ video: true }); v.srcObject = s2
  const p2 = v.play(); C.emit('ended', [...C.tracks.keys()].at(-1))
  await assert.rejects(p2, (e) => e.name === 'NotSupportedError')
  // one that got its frame just before the end plays it: the element is ready with the last frame
  const s3 = await g.navigator.mediaDevices.getUserMedia({ video: true }); const w = g.document.createElement('video'); w.srcObject = s3
  const p3 = w.play(); C.opened.get('50').seq++; C.opened.get('50').px = new Uint8Array(640 * 480 * 4).fill(3)  // a frame, its event not yet delivered
  s3.getVideoTracks()[0].stop(); await p3
  assert.equal(w.readyState, 4); assert.equal(w.__frameSource().__rgba[0], 3)
})

test('currentTime is the time this stream has played on the element', async () => {
  const { g, C } = sandbox({ perm: 'granted' })
  const md = g.navigator.mediaDevices
  const a = await md.getUserMedia({ video: { deviceId: { exact: '50' } } }), b = await md.getUserMedia({ video: { deviceId: { exact: '51' } } })
  const v = g.document.createElement('video'); assert.equal(v.currentTime, 0)
  v.srcObject = a; v.play(); await tick(15); assert.equal(v.currentTime, 0, 'nothing played before the first frame')
  C.push('50', 1); await tick(30); const played = v.currentTime; assert.ok(played >= 0.02)
  // another stream on the playing element: its time starts over, and with its own first frame
  v.srcObject = b; assert.equal(v.currentTime, 0)
  await tick(30); assert.equal(v.currentTime, 0)
  C.push('51', 2); await tick(20); assert.ok(v.currentTime > 0 && v.currentTime < played + 0.02)
  // taken off: it stops
  v.srcObject = null; assert.equal(v.currentTime, 0); await tick(15); assert.equal(v.currentTime, 0)
})

test('a <video> the page dropped with its srcObject still set stops counting as one that wants frames', async () => {
  const v8 = await import('node:v8'), vm = await import('node:vm')
  v8.setFlagsFromString('--expose-gc'); const gc = vm.runInNewContext('gc')
  const { g, C } = sandbox({ perm: 'granted' })
  const s = await g.navigator.mediaDevices.getUserMedia({ video: true }), t = s.getVideoTracks()[0]
  let calls = 0
  // three elements made, played and let go of without clearing srcObject (in a function of their own: nothing of them stays in this frame)
  await (async () => {
    for (let i = 0; i < 3; i++) { const v = g.document.createElement('video'); v.srcObject = s; v.play(); v.requestVideoFrameCallback(() => calls++) }
    C.push('50', 1); await tick()
  })()
  assert.equal(calls, 3); assert.equal(C.watching(), true); assert.equal(t._elements.size, 3)
  for (let i = 0; i < 40 && t._elements.size; i++) { gc(); await tick(25) }
  assert.equal(t._elements.size, 0, 'collected'); assert.equal(C.watching(), false, 'no frame events for nobody')
  assert.equal(t.readyState, 'live')
  // an element that is kept still gets its frames, and taking it off balances the count
  const keep = g.document.createElement('video'); keep.srcObject = s; keep.play(); keep.requestVideoFrameCallback(() => calls++)
  assert.equal(C.watching(), true); C.push('50', 2); assert.equal(calls, 4)
  for (let i = 0; i < 4; i++) { gc(); await tick(25) }
  assert.equal(t._elements.size, 1); keep.srcObject = null; assert.equal(C.watching(), false)
  assert.deepEqual(C.calls.filter((c) => c[0] === 'watch').map((c) => c[1]), [true, false, true, false])
})
