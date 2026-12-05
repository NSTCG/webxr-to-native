// video/index.js — a <video> that plays a file (host.json video.elements): WebM with VP9 or VP8, decoded in the
// host (__native.video) by the platform's hardware decoder where there is one (a Quest's, through MediaCodec) and by
// libvpx otherwise, on a thread of the player's own. Without the switch a video with a file `src` keeps rejecting
// play() (dom-lite).
//
// The whole file is fetched and handed to a native player, one per element: two elements with the same src are
// two playbacks, each with its own clock. The element has no picture of its own here (the host draws no document);
// a page reads its frames, as it does a camera's (media/video.js):
//   gl.texImage2D / texSubImage2D(…, video), ctx.drawImage(video, …), createImageBitmap(video)
// all take `video.__frameSource()`, the current frame as an image source (webgl/pixels.js frameSource), so a
// Three.js VideoTexture works unmodified.
//
// Loading starts when `src` is set (unless preload is 'none'), at load() or at play(), and is done when the
// player has decoded the first frame. The clock runs off the host's own frame queue (dom-lite), which also runs in an
// XR session, where the page's window rAF waits: each tick advances the native player and takes the frames that have
// come due; nothing is decoded on the page's thread. A seek is answered a frame or two later: `seeking` is true until then, and `seeked` follows.
//
// Sound: the file's audio track (Vorbis or Opus) is decoded whole by decodeAudioData and played through the Web
// Audio graph, at the element's volume. While it plays, the picture follows the sound's clock, so the two stay
// together. It is decoded the first time the element plays unmuted: a muted video never pays for it.
// audioContext.createMediaElementSource(video) takes the sound into the page's own graph instead, as in a browser:
// through a PannerNode at the place the video is shown, an analyser, a mix (Three.js's PositionalAudio does this
// with setMediaElementSource). The element's volume and muted still apply, and nothing of it plays that the page
// did not connect.
//
// A stream (`srcObject`, a camera) stays media/video.js's: everything here steps aside for an element playing one.
// Events: loadedmetadata, loadeddata, canplay, canplaythrough, play, playing, pause, seeking, seeked, timeupdate,
// ended, emptied, error.
export function install(g) {
  const V = g.__native?.video
  if (!V) return

  const proto = g.HTMLVideoElement && g.HTMLVideoElement.prototype
  if (!proto) return

  const absolute = (src) => { try { return new URL(src, g.location && g.location.href).href } catch { return src } }
  const now = () => g.performance.now()
  const fire = (el, type) => {
    try { el.dispatchEvent(new g.Event(type)) } catch (e) { g.__native?.log?.(2, `video ${type}: ${e}`) }
  }
  const report = (e) => { if (typeof g.reportError === 'function') g.reportError(e); else g.__native?.log?.(3, `video frame callback: ${e?.stack ?? e}`) }
  const err = (name, message) => new g.DOMException(message, name)
  const stale = () => err('AbortError', 'The play() request was interrupted by a new load request.')

  // Per-element state, lazily created. `handle` is the native player (0: none; `opening`: one that has not decoded
  // its first frame yet); `url` the source it plays, or is loading (then `loading` is the promise); `gen` counts
  // loads, so a load that was overtaken gives up. `dirty`: src was set since the last load began, so the next load
  // starts over even with the same URL. Sound: `bytes` the file while its audio is still to decode, `buffer` the
  // decoded audio, `sound` what is playing of it.
  const state = (el) => el.__vstate || (el.__vstate = {
    src: '', dirty: false, handle: 0, opening: 0, abort: null, url: null, loading: null, gen: 0, playing: false, rafId: 0, lastTime: null, lastUpdate: 0,
    frame: null, callbacks: new Map(), nextCb: 0, seekTo: null, cell: null, decoder: '',
    hasAudio: false, bytes: null, buffer: null, decoding: false, sound: null, route: null,
  })
  // An element playing a camera (media/video.js keeps its track in __video).
  const isStream = (el) => !!(el.__video && el.__video.track)
  const sourceOf = (el) => state(el).src || (typeof el.getAttribute === 'function' ? el.getAttribute('src') : '') || ''

  // A player the page dropped without unloading is closed when its element is collected. A playing element is
  // held by its animation frame callback, as a playing video is in a browser.
  const registry = typeof g.FinalizationRegistry === 'function' ? new g.FinalizationRegistry((cell) => { if (cell.handle) { V.close(cell.handle); cell.handle = 0 } }) : null

  // ---- sound ---------------------------------------------------------------------------------------------------------
  const AudioContext = g.AudioContext || g.webkitAudioContext
  let ctx = null
  const context = () => {
    if (!ctx || ctx.state === 'closed') ctx = new AudioContext()
    if (ctx.state === 'suspended' && typeof ctx.resume === 'function') ctx.resume()
    return ctx
  }
  const level = (el) => (el.muted ? 0 : Math.max(0, Math.min(1, Number(el.volume ?? 1) || 0)))
  function audioStop(s) {
    const a = s.sound
    s.sound = null
    if (!a) return
    try { a.node.stop() } catch {} try { a.node.disconnect() } catch {} try { a.gain.disconnect() } catch {}
  }
  // The graph the element's sound plays in: the page's, where it took the element as a source (`route`, the
  // MediaElementAudioSourceNode), else one of this module's own, straight to the output.
  const contextOf = (s) => (s.route ? s.route.context : context())
  // The video's sound, from where its clock is. Called when playing starts, after a seek and when a loop goes around.
  function audioStart(el) {
    const s = state(el)
    audioStop(s)
    if (!s.hasAudio || !AudioContext || !s.playing || !s.handle) return
    if (!s.buffer) {
      if (el.muted || s.decoding || !s.bytes) return
      const handle = s.handle, bytes = s.bytes
      s.bytes = null; s.decoding = true
      Promise.resolve().then(() => contextOf(s).decodeAudioData(bytes)).then((buffer) => {
        if (s.handle !== handle) return
        s.decoding = false; s.buffer = buffer
        if (s.playing && !el.paused && !V.seeking(handle)) { try { audioStart(el) } catch (e) { g.__native?.log?.(3, `video: ${s.url}: its sound did not start (${e?.message ?? e})`) } }
      }, (e) => {
        if (s.handle !== handle) return
        s.decoding = false; s.hasAudio = false
        g.__native?.log?.(2, `video: ${s.url}: its audio track does not decode (${e?.message ?? e}); it plays without sound`)
      })
      return
    }
    const c = contextOf(s), t = V.currentTime(s.handle)
    if (c.state === 'closed' || t >= s.buffer.duration) return  // the page closed its graph; the picture is past the end of the sound
    const node = c.createBufferSource(), gain = c.createGain(), l = level(el)
    node.buffer = s.buffer; gain.gain.value = l
    node.connect(gain)
    if (s.route) {
      // The source node has no input for the page to connect to; this is the one connection into it.
      s.route.numberOfInputs = 1
      try { gain.connect(s.route) } finally { s.route.numberOfInputs = 0 }
    } else gain.connect(c.destination)
    node.start(0, t)
    s.sound = { node, gain, level: l, ctx: c, ctxStart: c.currentTime, mediaStart: t, seen: c.currentTime, seenAt: now() / 1000, stalled: true }
  }
  // Where the sound is, when it is what the picture follows; null when the wall clock is: no sound, an audio
  // context that is not running, or one whose clock stands still (`stalled`). A sound starts that way, until its
  // context's time is seen to move: an output device can take its time to start, or not be there, and the picture
  // does not wait for it. A clock that stops for a quarter of a second is stalled again. `t` is now and `picture`
  // the player's time, in seconds. `moved`.again is set when a stalled clock moves and the picture has gone on
  // without it by more than a frame or two: the sound is then started over, from where the picture is.
  function audioClock(s, t, picture, moved) {
    const a = s.sound
    if (!a || a.ctx.state !== 'running') return null
    const ct = a.ctx.currentTime
    if (ct !== a.seen) {
      a.seen = ct; a.seenAt = t
      if (a.stalled) { a.stalled = false; if (picture - (a.mediaStart + (ct - a.ctxStart)) > 0.05) moved.again = true }
    } else if (!a.stalled && t - a.seenAt > 0.25) a.stalled = true
    return a.stalled ? null : a.mediaStart + (ct - a.ctxStart)
  }
  // volume and muted are plain properties: followed while the element plays. Unmuting a video whose sound was
  // never decoded starts it.
  function audioLevel(el) {
    const s = state(el), l = level(el)
    if (s.sound) { if (s.sound.level !== l) { s.sound.level = l; s.sound.gain.gain.value = l } }
    else if (l > 0 && s.hasAudio && !s.buffer && !s.decoding && s.bytes) audioStart(el)
  }

  // createMediaElementSource(video): the element's sound comes out of this node from then on, into whatever the
  // page connects it to. One node an element, as in a browser; other elements (an <audio>, a <video> playing a
  // stream) are refused as they were.
  if (AudioContext && typeof g.GainNode === 'function') {
    const refuse = AudioContext.prototype.createMediaElementSource
    class MediaElementAudioSourceNode extends g.GainNode {
      constructor(context_, opts) {
        if (!(context_ instanceof AudioContext)) throw new TypeError("MediaElementAudioSourceNode: parameter 1 is not of type 'AudioContext'")
        const el = opts?.mediaElement
        if (!(el instanceof g.HTMLVideoElement) || isStream(el)) { if (typeof refuse === 'function') refuse.call(context_, el); throw err('NotSupportedError', 'only a <video> playing a file can be an audio source here') }
        if (state(el).route) throw err('InvalidStateError', 'the media element is already the source of a MediaElementAudioSourceNode')
        if (context_.state === 'closed') throw err('InvalidStateError', 'the AudioContext is closed')
        super(context_)  // a unity gain: the point the element's sound enters the page's graph at
        delete this.gain
        this.numberOfInputs = 0
        this._element = el
        const s = state(el)
        s.route = this
        // sound already playing moves over; sound decoded for another graph plays in this one as it is
        if (s.playing && !el.paused && s.handle && !V.seeking(s.handle)) audioStart(el); else audioStop(s)
      }
      get mediaElement() { return this._element }
    }
    AudioContext.prototype.createMediaElementSource = function createMediaElementSource(mediaElement) { return new MediaElementAudioSourceNode(this, { mediaElement }) }
    g.MediaElementAudioSourceNode = MediaElementAudioSourceNode
  }

  // ---- loading -------------------------------------------------------------------------------------------------------
  function stopClock(s) {
    if (s.rafId) { (g.__hostCancelAnimationFrame ?? g.cancelAnimationFrame)(s.rafId); s.rafId = 0 }
    s.playing = false; s.lastTime = null
  }
  // The element lets go of what it plays or is loading: its player is closed, and a load under way gives up
  // (which refuses the plays waiting on it). True if it had a player.
  function unload(el) {
    const s = state(el), had = !!s.handle
    s.gen++; stopClock(s); audioStop(s)
    if (s.handle) { V.close(s.handle); s.cell.handle = 0; if (registry) registry.unregister(s.cell) }
    if (s.opening) { V.close(s.opening); s.opening = 0; const abort = s.abort; s.abort = null; if (abort) abort(stale()) }
    s.handle = 0; s.url = null; s.loading = null; s.frame = null; s.cell = null; s.decoder = ''
    s.hasAudio = false; s.bytes = null; s.buffer = null; s.decoding = false
    el.readyState = 0; el.videoWidth = 0; el.videoHeight = 0; el.duration = NaN; el.ended = false; el.seeking = false
    return had
  }
  // The load algorithm's start: paused, nothing loaded.
  function reset(el) {
    const was = !el.paused
    el.paused = true
    const had = unload(el)
    if (was) fire(el, 'pause')
    if (had) fire(el, 'emptied')
  }

  // Takes the player's new frame, if it has one, and runs the frame callbacks for it.
  function present(el) {
    const s = state(el), f = V.frame(s.handle)
    if (!f) return
    // opaque, so straight and premultiplied alpha are the same pixels: an upload need not multiply
    s.frame = { width: f.width, height: f.height, __rgba: f.data, __premultiplied: true }
    if (f.width !== el.videoWidth || f.height !== el.videoHeight) { const first = !el.videoWidth; el.videoWidth = f.width; el.videoHeight = f.height; if (!first) fire(el, 'resize') }
    s.frames = (s.frames || 0) + 1
    if (!s.callbacks.size) return
    const cbs = s.callbacks; s.callbacks = new Map()
    const ts = now(), meta = { presentationTime: ts, expectedDisplayTime: ts, width: f.width, height: f.height, mediaTime: V.currentTime(s.handle), presentedFrames: s.frames }
    for (const cb of cbs.values()) { try { cb(ts, meta) } catch (e) { report(e) } }
  }

  // Loads the element's current source: resolves once its player has decoded the first frame. The source it
  // already has, or is loading, is kept unless src was set again since.
  function open(el) {
    const s = state(el), url = absolute(sourceOf(el))
    if (!s.dirty && s.url === url) { if (s.handle) return Promise.resolve(); if (s.loading) return s.loading }
    s.dirty = false
    if (unload(el)) fire(el, 'emptied')
    const gen = s.gen
    s.url = url; el.error = null
    const p = s.loading = g.fetch(url).then((resp) => {
      if (!resp.ok) throw new Error(`HTTP ${resp.status}`)
      return resp.arrayBuffer()
    }).then((bytes) => new Promise((resolve, reject) => {
      if (s.gen !== gen) return reject(stale())
      // The player answers from its decode thread's side: the first frame is there, or no decoder made one.
      const handle = V.open(bytes, (ok, message) => {
        if (s.opening !== handle) return  // let go of meanwhile
        s.abort = null
        if (ok) resolve({ handle, bytes, decoder: message }); else reject(new Error(message))
      })
      if (!handle) return reject(new Error('not a WebM video with VP9 or VP8'))
      s.opening = handle; s.abort = reject
    })).then(({ handle, bytes, decoder }) => {
      const info = V.info(handle)
      s.opening = 0; s.handle = handle; s.loading = null; s.decoder = decoder
      s.cell = { handle }; if (registry) registry.register(el, s.cell, s.cell)
      s.hasAudio = !!info.hasAudio && !!AudioContext; s.bytes = s.hasAudio ? bytes : null
      el.videoWidth = info.width; el.videoHeight = info.height; el.duration = info.duration; el.readyState = 4
      fire(el, 'loadedmetadata')
      if (s.handle === handle) { V.tick(handle, 0, false); present(el) }  // the first frame
      // a time set before there was anything to seek in
      if (s.seekTo !== null && s.handle === handle) { const t = s.seekTo; s.seekTo = null; seek(el, t) }
      fire(el, 'loadeddata'); fire(el, 'canplay'); fire(el, 'canplaythrough')
      if (s.handle !== handle) throw stale()  // a listener unloaded it
    }).catch((e) => {
      if (s.gen !== gen) throw e && e.name === 'AbortError' ? e : stale()
      if (s.opening) { V.close(s.opening); s.opening = 0; s.abort = null }
      s.loading = null; s.url = null
      el.error = { code: 4, message: `${url}: ${String(e && e.message || e)}` }  // MEDIA_ERR_SRC_NOT_SUPPORTED
      fire(el, 'error')
      throw err('NotSupportedError', el.error.message)
    })
    return p
  }

  // ---- the clock -----------------------------------------------------------------------------------------------------
  function startClock(el) {
    const s = state(el)
    if (!s.rafId) s.rafId = (g.__hostRequestAnimationFrame ?? g.requestAnimationFrame)(() => step(el))  // every frame, XR ones too
  }
  // One animation frame of an element that plays or waits for a seek's frame.
  function step(el) {
    const s = state(el)
    s.rafId = 0
    if (isStream(el)) { unload(el); return }  // given a camera since
    if (!s.handle) { s.playing = false; return }
    const playing = s.playing && !el.paused, t = now() / 1000
    let dt = 0
    const moved = { again: false }
    if (playing && !V.seeking(s.handle)) {
      // the sound's clock while there is sound, else the time since the last frame (a stall longer than 100 ms is
      // not caught up on)
      const a = audioClock(s, t, V.currentTime(s.handle), moved)
      dt = a !== null && !moved.again ? Math.max(0, a - V.currentTime(s.handle)) : s.lastTime !== null ? Math.min(t - s.lastTime, 0.1) : 0
    }
    s.lastTime = playing ? t : null
    const before = V.currentTime(s.handle)
    V.tick(s.handle, dt, !!el.loop)
    present(el)
    if (el.seeking && s.handle && !V.seeking(s.handle)) {
      el.seeking = false
      fire(el, 'timeupdate'); fire(el, 'seeked')
      if (s.playing && !el.paused) audioStart(el)
    }
    if (s.handle && s.playing && !el.paused) {
      // a loop went around, or the sound's clock is moving again after standing still: the sound from where the picture is
      if ((el.loop && dt > 0 && before + dt >= el.duration && !V.ended(s.handle)) || moved.again) audioStart(el)
      audioLevel(el)
      if (t - s.lastUpdate >= 0.25) { s.lastUpdate = t; fire(el, 'timeupdate') }
      if (s.handle && V.ended(s.handle)) {
        s.playing = false; s.lastTime = null; audioStop(s)
        el.paused = true; el.ended = true
        fire(el, 'timeupdate'); fire(el, 'pause'); fire(el, 'ended')
      }
    }
    if (s.handle && ((s.playing && !el.paused) || el.seeking)) startClock(el)
  }

  // The player's clock moves at once; its frame follows from the decode thread, and the clock above sees it in.
  function seek(el, t) {
    const s = state(el)
    V.seek(s.handle, t)
    audioStop(s)
    el.ended = false; el.seeking = true
    fire(el, 'seeking')
    if (s.handle) startClock(el)
  }

  // `src` starts a load, as in a browser (preload 'none' waits for play() or load()). Off this call: a page that
  // sets src and calls play() in the same task loads once.
  Object.defineProperty(proto, 'src', {
    configurable: true, enumerable: true,
    get() { return state(this).src },
    set(v) {
      const s = state(this), src = v == null ? '' : String(v)
      if (!src && !s.src && !s.url) { s.src = ''; return }  // the constructor's '': nothing to do
      s.src = src; s.dirty = true
      g.setTimeout(() => {
        // not if src was set again, a play() or load() took this one already, or the element plays a camera
        if (s.src !== src || !s.dirty || isStream(this)) return
        reset(this)
        if (!src) { s.dirty = false; return }
        if (this.autoplay) this.play().catch(() => {})
        else if (this.preload !== 'none') open(this).catch(() => {})
      }, 0)
    },
  })

  // removeAttribute('src') then load() is how a page lets go of a video.
  const removeAttribute0 = proto.removeAttribute
  proto.removeAttribute = function removeAttribute(k) {
    removeAttribute0.call(this, k)
    if (String(k).toLowerCase() !== 'src' || isStream(this)) return
    const s = state(this)
    if (s.src) { s.src = ''; s.dirty = true }
  }

  // The time: the player's while there is one, else the time a load will start from. Setting it seeks.
  Object.defineProperty(proto, 'currentTime', {
    configurable: true, enumerable: true,
    get() {
      const s = state(this)
      return s.handle ? V.currentTime(s.handle) : s.seekTo ?? 0
    },
    set(v) {
      const s = state(this), t = Math.max(0, Number(v) || 0)
      if (isStream(this)) return
      if (!s.handle) { s.seekTo = t || null; return }
      seek(this, t)
    },
  })

  const frameSource0 = proto.__frameSource
  proto.__frameSource = function __frameSource() {
    const s = this.__vstate
    if (s && s.handle && !isStream(this)) return s.frame
    return frameSource0 ? frameSource0.call(this) : null
  }
  // A camera's stream takes the element over: the file it played is let go of first.
  const srcObject0 = Object.getOwnPropertyDescriptor(proto, 'srcObject')
  if (srcObject0 && srcObject0.set) Object.defineProperty(proto, 'srcObject', {
    configurable: true, enumerable: true,
    get() { return srcObject0.get.call(this) },
    set(v) {
      const s = this.__vstate
      if (v && s && (s.handle || s.loading)) reset(this)
      srcObject0.set.call(this, v)
    },
  })

  const requestFrame0 = proto.requestVideoFrameCallback, cancelFrame0 = proto.cancelVideoFrameCallback
  proto.requestVideoFrameCallback = function requestVideoFrameCallback(cb) {
    if (isStream(this)) return requestFrame0.call(this, cb)
    if (typeof cb !== 'function') throw new TypeError('requestVideoFrameCallback: the callback is not a function')
    const s = state(this); s.callbacks.set(++s.nextCb, cb); return s.nextCb
  }
  proto.cancelVideoFrameCallback = function cancelVideoFrameCallback(id) {
    if (isStream(this)) return cancelFrame0.call(this, id)
    state(this).callbacks.delete(id)
  }
  // Frames the decoder put out and the clock was already past are the dropped ones.
  const quality0 = proto.getVideoPlaybackQuality
  proto.getVideoPlaybackQuality = function getVideoPlaybackQuality() {
    const s = state(this)
    if (isStream(this) || !s.handle) return quality0.call(this)
    const st = V.stats(s.handle) || {}
    return { creationTime: now(), droppedVideoFrames: st.dropped || 0, totalVideoFrames: (st.shown || 0) + (st.dropped || 0), corruptedVideoFrames: 0 }
  }

  const play0 = proto.play, pause0 = proto.pause, load0 = proto.load
  proto.play = function play() {
    if (isStream(this)) return play0.call(this)
    const s = state(this)
    if (!sourceOf(this)) return Promise.reject(err('NotSupportedError', 'The element has no supported sources.'))
    if (this.paused) { this.paused = false; fire(this, 'play') }
    return open(this).then(() => {
      // paused, or given another source, while it loaded
      if (this.paused || !s.handle) throw err('AbortError', 'The play() request was interrupted by a call to pause().')
      if (s.playing) return
      this.ended = false
      V.play(s.handle)  // at the end it starts over: a seek to 0, whose frame follows
      if (V.seeking(s.handle) && !this.seeking) { this.seeking = true; fire(this, 'seeking') }
      s.playing = true; s.lastTime = null; s.lastUpdate = 0
      fire(this, 'playing')
      if (!V.seeking(s.handle)) audioStart(this)
      startClock(this)
    }, (e) => {
      if (e && e.name !== 'AbortError') this.paused = true
      throw e
    })
  }

  proto.pause = function pause() {
    if (isStream(this)) return pause0.call(this)
    const s = state(this)
    if (s.handle) V.pause(s.handle)
    stopClock(s); audioStop(s)
    if (this.seeking && s.handle) startClock(this)  // a seek under way still has its frame to come
    if (this.paused) return
    this.paused = true
    fire(this, 'timeupdate'); fire(this, 'pause')
  }

  // load(): the element starts over with its current src, paused, at time 0.
  proto.load = function load() {
    if (isStream(this)) return load0.call(this)
    const s = state(this)
    reset(this)
    s.seekTo = null; s.dirty = false
    if (!sourceOf(this)) return
    if (this.autoplay) this.play().catch(() => {})
    else open(this).catch(() => {})
  }
}
