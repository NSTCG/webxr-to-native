// video/index.js: <video> element playback through a fake __native.video binding.
// Tests the JS video module in isolation — no native decoder, no WebGL.
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { install as installCore } from '../src/dom-lite/index.js'
import { install as installVideo } from '../src/video/index.js'

// A fake __native.video (host/video/video_bind.cpp): one player a handle, each with its own clock; frame() hands a
// frame over once per change (open, seek and every tick that advances make one), else null.
function fakeVideoNative() {
  const players = new Map(), closed = []
  let nextHandle = 1
  const N = {
    failOpen: false, opens: 0, closed,
    open(arrayBuffer) {
      N.opens++
      if (N.failOpen) return 0
      const h = nextHandle++
      players.set(h, { playing: false, time: 0, ended: false, seeks: [], width: 320, height: 240, duration: 5.0, hasAudio: true, frameN: 0, changed: true, rgba: null })
      return h
    },
    info(h) {
      const p = players.get(h)
      return p ? { width: p.width, height: p.height, duration: p.duration, hasAudio: p.hasAudio } : null
    },
    play(h) { const p = players.get(h); if (!p) return; if (p.ended) { p.time = 0; p.ended = false; p.changed = true } p.playing = true },
    pause(h) { const p = players.get(h); if (p) p.playing = false },
    seek(h, t) {
      const p = players.get(h)
      if (p) { p.time = Math.min(t, p.duration); p.ended = false; p.changed = true; p.seeks.push(t) }
    },
    ended(h) { const p = players.get(h); return p ? p.ended : false },
    paused(h) { const p = players.get(h); return p ? !p.playing : true },
    currentTime(h) { const p = players.get(h); return p ? p.time : 0 },
    tick(h, dt) {
      const p = players.get(h)
      if (!p || !p.playing) return
      p.time += dt
      p.changed = true
      if (p.time >= p.duration) { p.ended = true; p.playing = false; p.time = p.duration }
    },
    frame(h) {
      const p = players.get(h)
      if (!p || !p.changed) return null
      p.changed = false
      p.frameN++
      p.rgba ??= new Uint8Array(p.width * p.height * 4)
      p.rgba.fill(p.frameN & 255)
      return { data: p.rgba, width: p.width, height: p.height }
    },
    close(h) { players.delete(h); closed.push(h) },
    hasAudio(h) { const p = players.get(h); return p ? p.hasAudio : false },
    _players: players,
  }
  return N
}

const EVENTS = ['play', 'loadedmetadata', 'loadeddata', 'canplay', 'canplaythrough', 'playing', 'pause', 'seeking', 'seeked', 'ended', 'emptied', 'error']

function setup({ audioCodecs } = {}) {
  const fakeVideo = fakeVideoNative()
  const fetched = []

  const g = Object.create(null)
  g.__native = fakeNative({ video: fakeVideo, ...(audioCodecs ? { audio: { codecs: audioCodecs } } : {}) })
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
    for (const t of EVENTS) v.addEventListener(t, () => v._events.push(t))
    return v
  }

  // Timers and promise jobs settle: the load that follows a `src`, the events that follow a seek.
  const settle = (ms = 5) => new Promise(r => setTimeout(r, ms))
  const drain = () => new Promise(r => setImmediate(r))
  const runRafs = async (n = 1) => {
    for (let i = 0; i < n; i++) {
      await drain()
      g.__hostRunWindowFrame(Date.now())
    }
    await drain()
  }
  const player = (h = 1) => fakeVideo._players.get(h)

  return { g, video, fakeVideo, fetched, runRafs, drain, settle, player }
}

test('video.play() fetches the source, opens a player, and fires lifecycle events in order', async () => {
  const { video, fetched } = setup()
  const v = video()
  v.src = 'intro.webm'
  await v.play()
  assert.deepEqual(fetched, ['https://app.local/intro.webm'])
  assert.deepEqual(v._events, ['play', 'loadedmetadata', 'loadeddata', 'canplay', 'canplaythrough', 'playing'])
  assert.equal(v.paused, false)
  assert.equal(v.videoWidth, 320)
  assert.equal(v.videoHeight, 240)
  assert.equal(v.duration, 5.0)
  assert.equal(v.readyState, 4)
  assert.equal(v.src, 'intro.webm')
})

test('video.play() rejects with no source', async () => {
  const { video } = setup()
  const v = video()
  await assert.rejects(v.play(), (e) => e.name === 'NotSupportedError')
  assert.equal(v.paused, true)
})

test('a missing file, and a file that does not decode: error fires and play() rejects', async () => {
  const { video, fakeVideo } = setup()
  const v = video()
  v.src = 'missing.webm'
  await assert.rejects(v.play(), (e) => e.name === 'NotSupportedError')
  assert.ok(v._events.includes('error'))
  assert.equal(v.paused, true)
  assert.equal(v.error.code, 4)

  fakeVideo.failOpen = true
  const w = video()
  w.src = 'broken.webm'
  await assert.rejects(w.play(), (e) => e.name === 'NotSupportedError')
  assert.ok(w._events.includes('error'))
  assert.equal(w.readyState, 0)
})

test('setting src loads the video without playing it: metadata, the first frame, paused', async () => {
  const { video, fetched, settle, player } = setup()
  const v = video()
  assert.equal(v.__frameSource(), null)
  v.src = 'poster.webm'
  await settle()
  assert.deepEqual(fetched, ['https://app.local/poster.webm'])
  assert.deepEqual(v._events, ['loadedmetadata', 'loadeddata', 'canplay', 'canplaythrough'])
  assert.equal(v.paused, true)
  assert.equal(v.readyState, 4)
  const f = v.__frameSource()
  assert.equal(f.width, 320); assert.equal(f.height, 240)
  assert.equal(f.__rgba.length, 320 * 240 * 4)
  assert.equal(player().playing, false)
})

test("preload 'none' waits for play(); src then play() in one task loads once", async () => {
  const { video, fetched, settle, fakeVideo } = setup()
  const v = video()
  v.preload = 'none'
  v.src = 'lazy.webm'
  await settle()
  assert.equal(fetched.length, 0)
  await v.play()
  assert.equal(fetched.length, 1)

  const w = video()
  w.src = 'once.webm'
  await w.play()
  await settle()
  assert.equal(fetched.length, 2)
  assert.equal(fakeVideo.opens, 2)
})

test('the animation loop advances the clock and hands out each new frame', async () => {
  const { video, runRafs, player } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()
  assert.equal(v.currentTime, 0)
  const first = v.__frameSource()
  assert.ok(first.__rgba instanceof Uint8Array)
  assert.equal(first.__rgba[0], 1)  // the frame decoded at open
  await runRafs(3)
  assert.ok(player().frameN > 1)
  assert.equal(v.__frameSource().__rgba[0], player().frameN)
  assert.ok(v.currentTime >= 0)
})

test('at the end: pause then ended, ended is true, and play() starts over', async () => {
  const { video, runRafs, player } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()
  player().time = 5.1
  await runRafs(2)
  assert.deepEqual(v._events.slice(-2), ['pause', 'ended'])
  assert.equal(v.paused, true)
  assert.equal(v.ended, true)
  const frames = player().frameN
  await runRafs(2)
  assert.equal(player().frameN, frames, 'the loop stopped')

  await v.play()
  assert.equal(v.ended, false)
  assert.equal(v.currentTime, 0)
  assert.equal(player().playing, true)
})

test('loop: the video goes around instead of ending', async () => {
  const { video, runRafs, player } = setup()
  const v = video()
  v.loop = true
  v.src = 'loop.webm'
  await v.play()
  player().time = 4.99
  // dt is real time here: push it over the end by hand
  player().time = 5.1
  await runRafs(1)
  assert.equal(v.paused, false)
  assert.ok(!v._events.includes('ended'))
  assert.ok(!v._events.includes('pause'))
  assert.ok(v.currentTime < 1, `back at the start, at ${v.currentTime}`)
  assert.equal(player().playing, true)
  const frames = player().frameN
  await runRafs(2)
  assert.ok(player().frameN > frames, 'still running')
})

test('pause() and play() again keep the one player: nothing is fetched or opened twice, load() closes it', async () => {
  const { video, fetched, fakeVideo, runRafs, player } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()
  await runRafs(1)
  v.pause()
  assert.equal(v.paused, true)
  assert.ok(v._events.includes('pause'))
  assert.equal(player().playing, false)
  const frames = player().frameN
  await runRafs(2)
  assert.equal(player().frameN, frames, 'paused: no frames')

  await v.play()
  v.pause()
  await v.play()
  assert.equal(fetched.length, 1)
  assert.equal(fakeVideo.opens, 1)
  assert.equal(fakeVideo._players.size, 1)

  v.load()
  assert.deepEqual(fakeVideo.closed, [1])
  assert.equal(v.paused, true)
  assert.equal(v.videoWidth, 0)
  assert.equal(v.readyState, 0)
  assert.ok(Number.isNaN(v.duration))
  assert.equal(v.__frameSource(), null)
})

test('two elements with the same src are two playbacks: own clock, own pause, own frames', async () => {
  const { video, fakeVideo, runRafs, player } = setup()
  const a = video(); a.src = 'shared.webm'; await a.play()
  const b = video(); b.src = 'shared.webm'; await b.play()
  assert.equal(fakeVideo._players.size, 2)
  a.currentTime = 3
  assert.equal(a.currentTime, 3)
  assert.equal(b.currentTime, 0)
  a.pause()
  assert.equal(b.paused, false)
  assert.equal(player(2).playing, true)
  const fa = player(1).frameN
  await runRafs(2)
  assert.equal(player(1).frameN, fa)
  assert.ok(player(2).frameN > 1)
  assert.notEqual(a.__frameSource().__rgba, b.__frameSource().__rgba)
  a.load()
  assert.deepEqual(fakeVideo.closed, [1])
  assert.equal(b.readyState, 4)
})

test('seeking while paused shows the frame at the new time and fires seeking then seeked', async () => {
  const { video, settle, player } = setup()
  const v = video()
  v.src = 'test.webm'
  await settle()
  assert.equal(v.paused, true)
  const before = v.__frameSource().__rgba[0]
  let called = null
  v.requestVideoFrameCallback((t, meta) => { called = meta })
  v._events.length = 0
  v.currentTime = 2.5
  assert.equal(v.seeking, true)
  assert.deepEqual(player().seeks, [2.5])
  assert.equal(v.currentTime, 2.5)
  assert.notEqual(v.__frameSource().__rgba[0], before, 'the frame changed without a tick')
  assert.equal(called.mediaTime, 2.5)
  const seeked = new Promise(r => v.addEventListener('seeked', r, { once: true }))
  await seeked
  assert.deepEqual(v._events, ['seeking', 'seeked'])
  assert.equal(v.seeking, false)
})

test('a time set before the video is loaded is where it starts', async () => {
  const { video, player } = setup()
  const v = video()
  v.src = 'test.webm'
  v.currentTime = 3
  assert.equal(v.currentTime, 3)
  await v.play()
  assert.deepEqual(player().seeks, [3])
  assert.equal(v.currentTime, 3)
})

test('another src closes the first player and loads the new file', async () => {
  const { video, fetched, fakeVideo, settle } = setup()
  const v = video()
  v.src = 'one.webm'
  await v.play()
  v.src = 'two.webm'
  await settle()
  assert.deepEqual(fakeVideo.closed, [1])
  assert.deepEqual(fetched, ['https://app.local/one.webm', 'https://app.local/two.webm'])
  assert.equal(v.paused, true)
  assert.ok(v._events.includes('emptied'))
  assert.equal(v.readyState, 4)
  assert.equal(fakeVideo._players.size, 1)

  v.src = ''
  await settle()
  assert.deepEqual(fakeVideo.closed, [1, 2])
  assert.equal(v.readyState, 0)
})

test('play() is interrupted by pause() while the file loads', async () => {
  const { video, settle, player } = setup()
  const v = video()
  v.src = 'test.webm'
  const p = v.play()
  v.pause()
  await assert.rejects(p, (e) => e.name === 'AbortError')
  await settle()
  assert.equal(v.paused, true)
  assert.equal(v.readyState, 4, 'the load itself went through')
  assert.equal(player().playing, false)
})

test('requestVideoFrameCallback runs once for the next new frame; a cancelled one does not', async () => {
  const { video, runRafs } = setup()
  const v = video()
  v.src = 'test.webm'
  await v.play()
  let calls = 0, meta = null, cancelled = false
  v.requestVideoFrameCallback((now, metadata) => { calls++; meta = metadata })
  const id = v.requestVideoFrameCallback(() => { cancelled = true })
  v.cancelVideoFrameCallback(id)
  await runRafs(3)
  assert.equal(calls, 1)
  assert.equal(cancelled, false)
  assert.equal(meta.width, 320)
  assert.equal(meta.height, 240)
  assert.ok(meta.presentedFrames >= 1)
  assert.throws(() => v.requestVideoFrameCallback(null), TypeError)
})

test('an element playing a stream is left to the stream\'s implementation', async () => {
  // Stand-ins for media/video.js, installed before video/index.js as in the runtime: it keeps the element's track
  // in __video and owns play, pause, load, the frame callbacks and __frameSource for it.
  const fakeVideo = fakeVideoNative(), calls = []
  const g = Object.create(null)
  g.__native = fakeNative({ video: fakeVideo })
  g.Promise = Promise; g.DOMException = class DOMException extends Error { constructor(msg, name) { super(msg); this.name = name } }; g.URL = URL
  g.fetch = async () => ({ ok: true, status: 200, arrayBuffer: async () => new ArrayBuffer(8) })
  installCore(g)
  const proto = g.HTMLVideoElement.prototype, frame = { width: 2, height: 2, __rgba: new Uint8Array(16) }
  proto.play = function () { calls.push('play'); return Promise.resolve('stream') }
  proto.pause = function () { calls.push('pause') }
  proto.load = function () { calls.push('load') }
  proto.requestVideoFrameCallback = function () { calls.push('rvfc'); return 77 }
  proto.cancelVideoFrameCallback = function () { calls.push('cancel') }
  proto.__frameSource = function () { return this.__video && this.__video.track ? frame : null }
  Object.defineProperty(proto, 'srcObject', { configurable: true, get() { return this.__video?.stream ?? null }, set(v) { this.__video = { stream: v, track: v ? {} : null }; this.readyState = v ? 4 : 0 } })
  installVideo(g)

  // a file is playing, then the element is given a stream
  const v = g.document.createElement('video')
  v.src = 'file.webm'
  await v.play()
  assert.equal(fakeVideo._players.size, 1)
  v.srcObject = { id: 'camera' }
  assert.deepEqual(fakeVideo.closed, [1], 'the file is let go of')
  assert.equal(v.readyState, 4, 'the stream\'s readyState is not written over')
  assert.equal(await v.play(), 'stream')
  v.pause(); v.load()
  assert.equal(v.requestVideoFrameCallback(() => {}), 77)
  v.cancelVideoFrameCallback(77)
  assert.deepEqual(calls, ['play', 'pause', 'load', 'rvfc', 'cancel'])
  assert.equal(v.__frameSource(), frame)
  assert.equal(fakeVideo.opens, 1, 'nothing more was opened')
})

test('without the native binding nothing is installed and video/webm is not playable', () => {
  // (The element classes are the module's, shared by every sandbox of this file, so what play() does without the
  // binding cannot be asked here: an earlier test's install is still on the prototype. media-camera.test.js has it.)
  const g = Object.create(null)
  g.__native = fakeNative()
  delete g.__native.video
  g.Promise = Promise
  installCore(g)
  const play = g.HTMLVideoElement.prototype.play
  installVideo(g)
  assert.equal(g.HTMLVideoElement.prototype.play, play, 'the prototype is untouched')
  const v = g.document.createElement('video')
  assert.equal(v.canPlayType('video/webm'), '')
  assert.equal(v.canPlayType('video/webm; codecs="vp9"'), '')
  assert.equal(v.canPlayType('audio/webm; codecs="vorbis"'), 'probably')
})

test('canPlayType: WebM with VP9 or VP8 in the forms pages probe with, an audio codec beside it, nothing else', () => {
  const { g } = setup({ audioCodecs: 'wav vorbis opus mp3' })
  const v = g.document.createElement('video')
  assert.equal(v.canPlayType('video/webm'), 'maybe')
  assert.equal(v.canPlayType('video/webm; codecs=vp9'), 'probably')
  assert.equal(v.canPlayType('video/webm; codecs="vp8"'), 'probably')
  assert.equal(v.canPlayType('video/webm; codecs="vp8, vorbis"'), 'probably')
  assert.equal(v.canPlayType('video/webm; codecs="vp9, opus"'), 'probably')
  assert.equal(v.canPlayType('video/webm; codecs="vp09.00.10.08"'), 'probably')
  assert.equal(v.canPlayType('video/webm; codecs="vp8.0, vorbis"'), 'probably')
  assert.equal(v.canPlayType('video/webm; codecs="av01.0.05M.08"'), '')
  assert.equal(v.canPlayType('video/mp4'), '')
  assert.equal(v.canPlayType('video/mp4; codecs="avc1.42E01E, mp4a.40.2"'), '')
  assert.equal(v.canPlayType('audio/webm; codecs="vp9"'), '')
})
