// video/index.js: <video> element playback through a fake __native.video binding.
// Tests the JS video module in isolation — no native decoder, no WebGL.
import { test } from 'node:test'
import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { install as installCore } from '../src/dom-lite/index.js'
import { install as installVideo } from '../src/video/index.js'

// A fake __native.video (host/video/video_bind.cpp): one player a handle, each with its own clock. open() answers
// through its callback, later; a seek moves the clock at once and is done at the next tick, which is also when its
// frame is there; frame() hands a frame over once per change, else null.
function fakeVideoNative() {
  const players = new Map(), closed = []
  let nextHandle = 1
  const N = {
    failOpen: '', hasAudio: false, opens: 0, closed,
    open(arrayBuffer, cb) {
      N.opens++
      if (N.failOpen === 'demux') return 0
      const h = nextHandle++
      players.set(h, { playing: false, time: 0, ended: false, seeking: false, seeks: [], width: 320, height: 240, duration: 5.0, hasAudio: N.hasAudio, frameN: 0, changed: true, rgba: null, loops: [] })
      const fail = N.failOpen
      setImmediate(() => { if (players.has(h)) cb(!fail, fail ? 'no decoder made a frame of it' : 'fake decoder') })
      return h
    },
    info(h) {
      const p = players.get(h)
      return p ? { width: p.width, height: p.height, duration: p.duration, hasAudio: p.hasAudio } : null
    },
    stats(h) { const p = players.get(h); return p ? { decoder: 'fake decoder', hardware: false, decoded: p.frameN, shown: p.frameN, dropped: 2 } : undefined },
    play(h) { const p = players.get(h); if (!p) return; if (p.ended) { p.time = 0; p.ended = false; p.seeking = true } p.playing = true },
    pause(h) { const p = players.get(h); if (p) p.playing = false },
    seek(h, t) {
      const p = players.get(h)
      if (p) { p.time = Math.min(t, p.duration); p.ended = false; p.seeking = true; p.seeks.push(t) }
    },
    seeking(h) { const p = players.get(h); return p ? p.seeking : false },
    ended(h) { const p = players.get(h); return p ? p.ended : false },
    paused(h) { const p = players.get(h); return p ? !p.playing : true },
    currentTime(h) { const p = players.get(h); return p ? p.time : 0 },
    tick(h, dt, loop) {
      const p = players.get(h)
      if (!p) return
      p.loops.push(loop)
      if (p.seeking) { p.seeking = false; p.changed = true; return }
      if (!p.playing) return
      p.time += dt
      p.changed = true
      if (p.time >= p.duration) { if (loop) p.time %= p.duration; else { p.ended = true; p.playing = false; p.time = p.duration } }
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

// A fake AudioContext: the time is the test's to move, and every buffer source says where it was started from.
function fakeAudio() {
  const A = { time: 0, state: 'running', started: [], stopped: 0, decoded: 0, failDecode: false, gains: [] }
  A.Context = class {
    constructor() { this.destination = {} }
    get currentTime() { return A.time }
    get state() { return A.state }
    resume() { A.state = 'running' }
    decodeAudioData(bytes) { A.decoded++; return A.failDecode ? Promise.reject(new Error('unknown codec')) : Promise.resolve({ duration: 4.0, bytes }) }
    createBufferSource() { return { buffer: null, connect() {}, disconnect() {}, start(when, offset) { A.started.push(offset) }, stop() { A.stopped++ } } }
    createGain() { const n = { gain: { value: 1 }, to: null, connect(d) { if (d.numberOfInputs === 0) throw new Error('connect: input index 0 out of range'); n.to = d }, disconnect() {} }; A.gains.push(n); return n }
    createMediaElementSource() { const e = new Error('media elements are not implemented by this host'); e.name = 'NotSupportedError'; throw e }
  }
  // the runtime's GainNode, as far as a MediaElementAudioSourceNode needs one
  A.GainNode = class { constructor(ctx) { this.context = ctx; this.gain = { value: 1 }; this.numberOfInputs = 1; this.numberOfOutputs = 1; this.connected = [] } connect(d) { this.connected.push(d); return d } disconnect() {} }
  return A
}

const fakeVideoFrames = (v) => v.__vstate.frames
const EVENTS = ['play', 'loadedmetadata', 'loadeddata', 'canplay', 'canplaythrough', 'playing', 'pause', 'seeking', 'seeked', 'ended', 'emptied', 'error']

function setup({ audioCodecs, audio } = {}) {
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
  if (audio) { g.AudioContext = audio.Context; g.GainNode = audio.GainNode }
  installVideo(g)

  const video = () => {
    const v = g.document.createElement('video')
    v._events = []
    for (const t of EVENTS) v.addEventListener(t, () => v._events.push(t))
    return v
  }

  // Timers and promise jobs settle: the load that follows a `src`, the events that follow a seek.
  const settle = (ms = 25) => new Promise(r => setTimeout(r, ms))  // generous: a loaded machine once took more than 5 ms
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

  // bytes that are not a WebM video are refused at once; a video no decoder makes a frame of, by the callback
  for (const how of ['demux', 'decode']) {
    fakeVideo.failOpen = how
    const w = video()
    w.src = `broken-${how}.webm`
    await assert.rejects(w.play(), (e) => e.name === 'NotSupportedError')
    assert.ok(w._events.includes('error'))
    assert.equal(w.readyState, 0)
    assert.equal(fakeVideo._players.size, 0, 'no player is left behind')
  }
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

  v._events.length = 0
  await v.play()
  assert.equal(v.ended, false)
  assert.equal(v.currentTime, 0)
  assert.equal(player().playing, true)
  assert.equal(v.seeking, true, 'back at the start: a seek, whose frame follows')
  await runRafs(1)
  assert.deepEqual(v._events, ['play', 'seeking', 'playing', 'seeked'])
})

test('loop: the video goes around instead of ending', async () => {
  const { video, runRafs, player } = setup()
  const v = video()
  v.loop = true
  v.src = 'loop.webm'
  await v.play()
  // dt is real time here: put the clock just before the end by hand, and let the frames run it over
  player().time = 4.9999
  await runRafs(1)
  await new Promise(r => setTimeout(r, 5))
  await runRafs(1)
  assert.equal(player().loops.at(-1), true, 'the player is told to loop')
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
  assert.ok(b.currentTime < 1)
  a.pause()
  assert.equal(b.paused, false)
  assert.equal(player(2).playing, true)
  await runRafs(1)  // a's seek is done
  const fa = player(1).frameN
  await runRafs(2)
  assert.equal(player(1).frameN, fa)
  assert.ok(player(2).frameN > 1)
  assert.notEqual(a.__frameSource().__rgba, b.__frameSource().__rgba)
  a.load()
  assert.deepEqual(fakeVideo.closed, [1])
  assert.equal(b.readyState, 4)
})

test('a seek while paused: the clock moves at once, the frame follows, seeking then seeked', async () => {
  const { video, settle, player, runRafs } = setup()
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
  assert.deepEqual(v._events, ['seeking'])
  assert.equal(v.__frameSource().__rgba[0], before, 'the old frame until the new one is decoded')
  await runRafs(1)
  assert.deepEqual(v._events, ['seeking', 'seeked'])
  assert.equal(v.seeking, false)
  assert.notEqual(v.__frameSource().__rgba[0], before, 'the frame changed, though nothing plays')
  assert.equal(called.mediaTime, 2.5)
  // seeks in a row are one seek: the last time, one seeked
  v._events.length = 0
  v.currentTime = 1; v.currentTime = 4
  await runRafs(2)
  assert.equal(v.currentTime, 4)
  assert.deepEqual(v._events, ['seeking', 'seeking', 'seeked'])
  const frames = player().frameN
  await runRafs(2)
  assert.equal(player().frameN, frames, 'and the clock stops again once the seek is done')
  // pause() during a seek still lets it finish
  await v.play(); v.currentTime = 2; v.pause()
  await runRafs(1)
  assert.equal(v.seeking, false)
  assert.equal(v._events.at(-1), 'seeked')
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
  assert.equal(v.seeking, true)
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

  // the page's way of letting go of a video: removeAttribute('src'), then load()
  v.setAttribute('src', 'three.webm')
  await settle()
  assert.equal(v.src, 'three.webm')
  assert.equal(v.readyState, 4)
  v.removeAttribute('src'); v.load()
  await settle()
  assert.deepEqual(fakeVideo.closed, [1, 2, 3])
  assert.equal(v.src, '')
  assert.equal(fetched.length, 3)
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
  const q = v.getVideoPlaybackQuality()
  assert.equal(q.droppedVideoFrames, 2)
  assert.equal(q.totalVideoFrames, fakeVideoFrames(v) + 2)
})

test('sound: decoded at the first unmuted play, started where the clock is, and the picture follows its clock', async () => {
  const audio = fakeAudio()
  const { video, fakeVideo, runRafs, drain, player } = setup({ audio })
  fakeVideo.hasAudio = true
  const v = video()
  v.src = 'talk.webm'
  await v.play(); await drain()
  assert.equal(audio.decoded, 1)
  assert.deepEqual(audio.started, [0])
  // the audio context's time is the clock now: 1.5 s of sound is 1.5 s of picture, whatever the frames took
  audio.time = 1.5
  await runRafs(1)
  assert.ok(Math.abs(v.currentTime - 1.5) < 1e-9, `the picture is at ${v.currentTime}`)
  audio.time = 1.6
  await runRafs(1)
  assert.ok(Math.abs(v.currentTime - 1.6) < 1e-9)
  // volume and muted are followed while it plays
  v.volume = 0.25; await runRafs(1); assert.equal(audio.gains.at(-1).gain.value, 0.25)
  v.muted = true; await runRafs(1); assert.equal(audio.gains.at(-1).gain.value, 0)
  v.muted = false; await runRafs(1); assert.equal(audio.gains.at(-1).gain.value, 0.25)
  // pause stops the sound; play starts it again from the picture's time, without decoding twice
  v.pause()
  assert.equal(audio.stopped, 1)
  audio.time = 9
  await v.play(); await drain()
  assert.equal(audio.started.length, 2)
  assert.ok(Math.abs(audio.started[1] - 1.6) < 1e-9)
  assert.equal(audio.decoded, 1)
  // a seek: silence until its frame is there, then the sound from the new time
  v.currentTime = 3
  assert.equal(audio.stopped, 2)
  await runRafs(1)
  assert.deepEqual(audio.started.slice(2), [3])
  audio.time = 9.5
  await runRafs(1)
  assert.ok(Math.abs(v.currentTime - 3.5) < 1e-9, `after the seek the picture is at ${v.currentTime}`)
  // the end stops it
  player().time = 5.1; audio.time = 20
  await runRafs(2)
  assert.equal(v.ended, true)
  assert.equal(audio.stopped, 3)
  // unloading lets go of it all
  v.load()
  assert.equal(v.__vstate.buffer, null)
})

test('sound: an audio clock that stands still does not hold the picture; when it moves again the sound starts over', async () => {
  const audio = fakeAudio()
  const { video, fakeVideo, runRafs, drain } = setup({ audio })
  fakeVideo.hasAudio = true
  const v = video()
  v.src = 'no-device.webm'
  await v.play(); await drain()
  assert.deepEqual(audio.started, [0])
  // the context says it runs, but its time does not move (an output device that is not there yet): the picture
  // does not wait for it
  await runRafs(1)
  await new Promise(r => setTimeout(r, 80))
  await runRafs(1)
  await new Promise(r => setTimeout(r, 80))
  await runRafs(1)
  assert.ok(v.currentTime > 0.1, `it goes on by the wall clock, at ${v.currentTime}`)
  assert.equal(audio.started.length, 1)
  // the device starts: the sound again, from where the picture is, and the picture follows it from there
  const at = v.currentTime
  audio.time = 0.05
  await runRafs(1)
  assert.equal(audio.started.length, 2)
  assert.ok(audio.started[1] >= at && Math.abs(audio.started[1] - v.currentTime) < 1e-9, `the sound restarts at ${audio.started[1]}`)
  audio.time = 0.06
  await runRafs(1)
  assert.equal(audio.started.length, 2, 'a clock that moves with the picture close by starts nothing over')
  audio.time = 0.56
  await runRafs(1)
  assert.ok(Math.abs(v.currentTime - (audio.started[1] + 0.51)) < 1e-9, `and the sound leads again: ${v.currentTime}`)
  // it stops moving in the middle (the device went away): after a quarter of a second the wall clock again
  const stuck = v.currentTime
  await runRafs(1)
  assert.ok(Math.abs(v.currentTime - stuck) < 1e-9)
  await new Promise(r => setTimeout(r, 300))
  await runRafs(1)
  await new Promise(r => setTimeout(r, 40))
  await runRafs(1)
  assert.ok(v.currentTime > stuck + 0.02, `the picture goes on: ${v.currentTime}`)
})

test('sound: a muted video decodes none until it is unmuted; a loop starts the sound over; a track that does not decode plays silent', async () => {
  const audio = fakeAudio()
  const { video, fakeVideo, runRafs, drain, player } = setup({ audio })
  fakeVideo.hasAudio = true
  const v = video()
  v.muted = true; v.loop = true
  v.src = 'ambient.webm'
  await v.play(); await drain(); await runRafs(2)
  assert.equal(audio.decoded, 0)
  assert.equal(audio.started.length, 0)
  v.muted = false
  await runRafs(1); await drain(); await runRafs(1)
  assert.equal(audio.decoded, 1)
  assert.equal(audio.started.length, 1)
  // around: the sound's clock runs past the end, the picture starts over, and the sound with it
  audio.time += 5.5 - v.currentTime
  await runRafs(1)
  assert.ok(v.currentTime < 1, `around, at ${v.currentTime}`)
  assert.equal(audio.started.length, 2)
  assert.ok(Math.abs(audio.started[1] - v.currentTime) < 1e-9)
  assert.equal(v.paused, false)

  // an audio track that does not decode: the picture plays on, on the wall clock
  audio.failDecode = true
  const w = video()
  w.src = 'odd.webm'
  await w.play(); await drain(); await runRafs(2)
  assert.equal(audio.decoded, 2)
  assert.equal(w.paused, false)
  assert.equal(w.__vstate.hasAudio, false)
  assert.equal(w.error, null)

  // a video without an audio track asks for nothing
  fakeVideo.hasAudio = false
  const x = video()
  x.src = 'silent.webm'
  await x.play(); await drain(); await runRafs(2)
  assert.equal(audio.decoded, 2)
})

test('createMediaElementSource(video): the sound goes into the page\'s graph, at the element\'s volume, and not to the output', async () => {
  const audio = fakeAudio()
  const { g, video, fakeVideo, runRafs, drain } = setup({ audio })
  fakeVideo.hasAudio = true
  const page = new g.AudioContext()
  const v = video()
  v.volume = 0.5
  v.src = 'spatial.webm'
  await v.play(); await drain()
  const direct = audio.gains.at(-1).to
  assert.notEqual(direct, undefined)

  // taken as a source while it plays: the sound starts again, into the node
  const source = page.createMediaElementSource(v)
  assert.ok(source instanceof g.MediaElementAudioSourceNode)
  assert.equal(source.mediaElement, v)
  assert.equal(source.context, page)
  assert.equal(source.numberOfInputs, 0)
  assert.equal(source.gain, undefined)
  assert.equal(audio.stopped, 1)
  assert.equal(audio.started.length, 2)
  assert.equal(audio.gains.at(-1).to, source, 'the element\'s gain feeds the source node')
  assert.equal(audio.gains.at(-1).gain.value, 0.5)
  assert.equal(audio.decoded, 1, 'the sound is not decoded again')
  const panner = { name: 'panner' }
  assert.equal(source.connect(panner), panner)
  // the picture follows the page's context now
  audio.time = 2
  await runRafs(1)
  assert.ok(Math.abs(v.currentTime - 2) < 0.05, `the picture is at ${v.currentTime}`)
  // a seek and a new src keep the route
  v.currentTime = 1
  await runRafs(1)
  assert.equal(audio.gains.at(-1).to, source)
  v.src = 'other.webm'
  await new Promise(r => setTimeout(r, 5))
  await v.play(); await drain()
  assert.equal(audio.gains.at(-1).to, source)

  // one node an element; nothing but a <video> with a file
  assert.throws(() => page.createMediaElementSource(v), (e) => e.name === 'InvalidStateError')
  assert.throws(() => page.createMediaElementSource(g.document.createElement('audio')), (e) => e.name === 'NotSupportedError')
  assert.throws(() => page.createMediaElementSource({}), (e) => e.name === 'NotSupportedError')

  // taken before it is loaded: the sound is decoded by the page's context and never reaches the output
  const w = video()
  const early = page.createMediaElementSource(w)
  w.src = 'later.webm'
  await w.play(); await drain()
  assert.equal(audio.gains.at(-1).to, early)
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
