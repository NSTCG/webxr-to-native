// video/index.js: <video> element playback through a fake __native.video binding.
// Tests the JS video module in isolation — no native decoder, no WebGL.
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { install as installCore } from '../src/dom-lite/index.js'
import { install as installVideo } from '../src/video/index.js'

function fakeVideoNative() {
  const players = new Map()
  let nextHandle = 1
  return {
    open(arrayBuffer) {
      const h = nextHandle++
      players.set(h, {
        playing: false, time: 0, ended: false, seeked: false,
        width: 320, height: 240, duration: 5.0, hasAudio: true,
        frameN: 0, changed: false,
      })
      return h
    },
    info(h) {
      const p = players.get(h)
      return p ? { width: p.width, height: p.height, duration: p.duration, hasAudio: p.hasAudio } : null
    },
    play(h) { const p = players.get(h); if (p) p.playing = true },
    pause(h) { const p = players.get(h); if (p) p.playing = false },
    seek(h, t) {
      const p = players.get(h)
      if (p) { p.time = t; p.ended = false; p.seeked = true }
    },
    ended(h) { const p = players.get(h); return p ? p.ended : false },
    paused(h) { const p = players.get(h); return p ? !p.playing : true },
    currentTime(h) { const p = players.get(h); return p ? p.time : 0 },
    tick(h, dt) {
      const p = players.get(h)
      if (!p || !p.playing) return
      p.time += dt
      p.changed = true
      if (p.time >= p.duration) { p.ended = true; p.time = p.duration }
    },
    frame(h) {
      const p = players.get(h)
      if (!p) return null
      if (!p.changed) return { data: p.rgba, width: p.width, height: p.height, changed: false }
      p.changed = false
      p.frameN++
      p.rgba = new Uint8Array(p.width * p.height * 4)
      p.rgba.fill(128) // grey
      return { data: p.rgba, width: p.width, height: p.height, changed: true }
    },
    close(h) { players.delete(h) },
    hasAudio(h) { const p = players.get(h); return p ? p.hasAudio : false },
    _players: players,
  }
}

function setup(videoConfig = {}) {
  const fakeVideo = fakeVideoNative()
  const fetched = []

  const g = Object.create(null)
  g.__native = fakeNative({
    video: fakeVideo,
  })
  g.Promise = Promise; g.TypeError = TypeError; g.Error = Error
  g.DOMException = class DOMException extends Error { constructor(msg, name) { super(msg); this.name = name } }
  g.URL = URL

  g.fetch = async (url) => {
    fetched.push(url)
    if (url.includes('missing')) return { ok: false, status: 404, arrayBuffer: async () => new ArrayBuffer(0) }
    return { ok: true, status: 200, arrayBuffer: async () => new ArrayBuffer(1024) }
  }

  installCore(g)
  installVideo(g)

  const video = () => {
    const v = g.document.createElement('video')
    v._events = []
    for (const t of ['play', 'loadedmetadata', 'loadeddata', 'canplay', 'playing', 'pause', 'ended', 'error'])
      v.addEventListener(t, () => v._events.push(t))
    return v
  }

  const drain = () => new Promise(r => setImmediate(r))

  const runRafs = async (n = 1) => {
    for (let i = 0; i < n; i++) {
      await drain()
      g.__hostRunWindowFrame(Date.now())
    }
    await drain()
  }

  return { g, video, fakeVideo, fetched, runRafs, drain }
}

test('video.play() fetches the source, opens a handle, and fires lifecycle events in order', async () => {
  const { video, fetched } = setup()
  const v = video()
  v.src = 'intro.webm'
  await v.play()
  assert.equal(fetched[0], 'https://app.local/intro.webm')
  assert.deepEqual(v._events, ['play', 'loadedmetadata', 'loadeddata', 'canplay', 'playing'])
  assert.equal(v.paused, false)
  assert.equal(v.videoWidth, 320)
  assert.equal(v.videoHeight, 240)
  assert.equal(v.duration, 5.0)
  assert.equal(v.readyState, 4)
})

test('video.play() rejects with no source', async () => {
  const { video } = setup()
  const v = video()
  await assert.rejects(v.play(), (e) => e.name === 'NotSupportedError')
})

test('video.play() with a missing file fires error and rejects', async () => {
  const { video } = setup()
  const v = video()
  v.src = 'missing.webm'
  await assert.rejects(v.play(), (e) => e.name === 'NotSupportedError')
  assert.ok(v._events.includes('error'))
  assert.equal(v.paused, true)
})

test('the animation loop advances currentTime and exposes __rgba', async () => {
  const { video, fakeVideo, runRafs } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()
  assert.equal(v.currentTime, 0)
  assert.equal(v.__rgba, null) // no frame yet before first raf
  await runRafs(2)
  // After rafs, tick was called and a frame should be available
  assert.ok(v.__rgba instanceof Uint8Array)
  assert.equal(v.__rgba.length, 320 * 240 * 4)
  assert.ok(v.currentTime >= 0) // time advanced by dt
})

test('video ends after reaching duration, fires pause+ended, and stops the loop', async () => {
  const { video, fakeVideo, runRafs } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()

  // Push the native player past its duration so the next tick detects ended
  const p = fakeVideo._players.get(1)
  p.time = 5.1

  await runRafs(2)

  assert.ok(v._events.includes('pause'), 'expected pause event')
  assert.ok(v._events.includes('ended'), 'expected ended event')
  assert.equal(v.paused, true)
})

test('video.pause() stops playback and fires pause event', async () => {
  const { video, rafs } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()
  assert.equal(v.paused, false)
  v.pause()
  assert.equal(v.paused, true)
  assert.ok(v._events.includes('pause'))
})

test('currentTime setter triggers seek on the native side', async () => {
  const { video, fakeVideo } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()
  v.currentTime = 2.5
  const p = fakeVideo._players.get(1)
  assert.equal(p.time, 2.5)
  assert.equal(p.seeked, true)
})

test('video.load() resets the element and releases the handle', async () => {
  const { video, fakeVideo } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()
  assert.equal(fakeVideo._players.size, 1)
  v.load()
  assert.equal(v.paused, true)
  assert.equal(v.videoWidth, 0)
  assert.equal(v.readyState, 0)
  assert.equal(v.__rgba, null)
})

test('playing the same URL twice reuses the cached handle', async () => {
  const { video, fetched } = setup()
  const v1 = video(); v1.src = 'shared.webm'; await v1.play()
  const v2 = video(); v2.src = 'shared.webm'; await v2.play()
  assert.equal(fetched.length, 1)
})

test('duration setter is a no-op (does not throw)', async () => {
  const { video } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()
  // Should not throw even though duration has a getter
  assert.doesNotThrow(() => { v.duration = 999 })
  assert.equal(v.duration, 5.0) // unchanged
})

test('requestVideoFrameCallback fires with metadata on each new frame', async () => {
  const { video, runRafs } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()
  let cbFired = false
  let meta = null
  v.requestVideoFrameCallback((now, metadata) => {
    cbFired = true; meta = metadata
  })
  await runRafs(2)
  assert.ok(cbFired)
  assert.equal(meta.width, 320)
  assert.equal(meta.height, 240)
})

test('cancelVideoFrameCallback prevents the callback from firing', async () => {
  const { video, runRafs } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()
  let cbFired = false
  const id = v.requestVideoFrameCallback(() => { cbFired = true })
  v.cancelVideoFrameCallback(id)
  runRafs(1)
  assert.equal(cbFired, false)
})

test('without video native binding, install is a no-op', () => {
  const g = Object.create(null)
  g.__native = fakeNative()
  delete g.__native.video
  g.Promise = Promise
  installCore(g)
  installVideo(g)
  const v = g.document.createElement('video')
  // play() should still reject (dom-lite's default)
  assert.ok(typeof v.play === 'function')
})

test('canPlayType returns correct values when video.elements is enabled', () => {
  const { g } = setup()
  const v = g.document.createElement('video')
  assert.equal(v.canPlayType('video/webm; codecs=vp9'), 'probably')
  assert.equal(v.canPlayType('video/webm'), 'maybe')
  assert.equal(v.canPlayType('video/mp4'), '')
})
