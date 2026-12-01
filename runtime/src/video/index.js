// video/index.js — a <video> that plays a file (host.json video.elements): WebM with VP9 or VP8, decoded by libvpx
// in the host (__native.video). Without the switch a video with a file `src` keeps rejecting play() (dom-lite).
//
// The whole file is fetched and handed to a native player, one per element: two elements with the same src are
// two playbacks, each with its own clock. The element has no picture of its own here (the host draws no document);
// a page reads its frames, as it does a camera's (media/video.js):
//   gl.texImage2D / texSubImage2D(…, video), ctx.drawImage(video, …), createImageBitmap(video)
// all take `video.__frameSource()`, the current frame as an image source (webgl/pixels.js frameSource), so a
// Three.js VideoTexture works unmodified.
//
// Loading starts when `src` is set (unless preload is 'none'), at load() or at play(). The clock runs off
// requestAnimationFrame, which the host also runs inside an XR session: each tick advances the native player by
// the time since the last one and decodes up to the frame that is due. A decode runs on the page's thread.
//
// A stream (`srcObject`, a camera) stays media/video.js's: everything here steps aside for an element playing one.
// The video's audio track is not played.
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

  // Per-element state, lazily created. `handle` is the native player (0: none); `url` the source it plays, or is
  // loading (then `loading` is the promise); `gen` counts loads, so a load that was overtaken gives up. `dirty`:
  // src was set since the last load began, so the next load starts over even with the same URL.
  const state = (el) => el.__vstate || (el.__vstate = {
    src: '', dirty: false, handle: 0, url: null, loading: null, gen: 0, playing: false, rafId: 0, lastTime: 0, lastUpdate: 0,
    frame: null, frames: 0, callbacks: new Map(), nextCb: 0, seekTo: null, seeks: 0, cell: null,
  })
  // An element playing a camera (media/video.js keeps its track in __video).
  const isStream = (el) => !!(el.__video && el.__video.track)
  const sourceOf = (el) => state(el).src || (typeof el.getAttribute === 'function' ? el.getAttribute('src') : '') || ''

  // A player the page dropped without unloading is closed when its element is collected. A playing element is
  // held by its animation frame callback, as a playing video is in a browser.
  const registry = typeof g.FinalizationRegistry === 'function' ? new g.FinalizationRegistry((cell) => { if (cell.handle) { V.close(cell.handle); cell.handle = 0 } }) : null

  function stopClock(s) {
    if (s.rafId) { g.cancelAnimationFrame(s.rafId); s.rafId = 0 }
    s.playing = false; s.lastTime = 0
  }
  // The element lets go of what it plays or is loading: its player is closed, and a load under way gives up when
  // it comes back (which refuses the plays waiting on it). True if it had a player.
  function unload(el) {
    const s = state(el), had = !!s.handle
    s.gen++; stopClock(s)
    if (s.handle) { V.close(s.handle); s.cell.handle = 0; if (registry) registry.unregister(s.cell) }
    s.handle = 0; s.url = null; s.loading = null; s.frame = null; s.cell = null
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
    s.frames++
    if (!s.callbacks.size) return
    const cbs = s.callbacks; s.callbacks = new Map()
    const ts = now(), meta = { presentationTime: ts, expectedDisplayTime: ts, width: f.width, height: f.height, mediaTime: V.currentTime(s.handle), presentedFrames: s.frames }
    for (const cb of cbs.values()) { try { cb(ts, meta) } catch (e) { report(e) } }
  }

  // Loads the element's current source: resolves once its player is open and its first frame decoded. The source
  // it already has, or is loading, is kept unless src was set again since.
  function open(el) {
    const s = state(el), url = absolute(sourceOf(el))
    if (!s.dirty && s.url === url) { if (s.handle) return Promise.resolve(); if (s.loading) return s.loading }
    s.dirty = false
    if (unload(el)) fire(el, 'emptied')
    const gen = s.gen
    s.url = url; el.error = null
    const stale = () => err('AbortError', 'The play() request was interrupted by a new load request.')
    const p = s.loading = g.fetch(url).then((resp) => {
      if (!resp.ok) throw new Error(`HTTP ${resp.status}`)
      return resp.arrayBuffer()
    }).then((bytes) => {
      if (s.gen !== gen) throw stale()
      const handle = V.open(bytes)
      if (!handle) throw new Error('not a WebM video this build decodes (VP9 or VP8)')
      const info = V.info(handle)
      s.handle = handle; s.loading = null
      s.cell = { handle }; if (registry) registry.register(el, s.cell, s.cell)
      el.videoWidth = info.width; el.videoHeight = info.height; el.duration = info.duration; el.readyState = 4
      fire(el, 'loadedmetadata')
      // a time set before there was anything to seek in
      if (s.seekTo !== null && s.handle === handle) { V.seek(handle, s.seekTo); s.seekTo = null }
      if (s.handle === handle) present(el)
      fire(el, 'loadeddata'); fire(el, 'canplay'); fire(el, 'canplaythrough')
      if (s.handle !== handle) throw stale()  // a listener unloaded it
    }).catch((e) => {
      if (s.gen !== gen) throw e && e.name === 'AbortError' ? e : stale()
      s.loading = null; s.url = null
      el.error = { code: 4, message: `${url}: ${String(e && e.message || e)}` }  // MEDIA_ERR_SRC_NOT_SUPPORTED
      fire(el, 'error')
      throw err('NotSupportedError', el.error.message)
    })
    return p
  }

  function startClock(el) {
    const s = state(el)
    if (!s.rafId) s.rafId = g.requestAnimationFrame(() => step(el))
  }
  // One animation frame of a playing element.
  function step(el) {
    const s = state(el)
    s.rafId = 0
    if (isStream(el)) { unload(el); return }  // given a camera since
    if (!s.handle || el.paused) { s.playing = false; return }
    const t = now() / 1000
    const dt = s.lastTime > 0 ? Math.min(t - s.lastTime, 0.1) : 0  // a stall longer than 100 ms is not caught up on
    s.lastTime = t
    V.tick(s.handle, dt)
    present(el)
    if (t - s.lastUpdate >= 0.25) { s.lastUpdate = t; fire(el, 'timeupdate') }
    if (V.ended(s.handle)) {
      if (el.loop) {
        // around again: back to the first frame, still playing
        V.seek(s.handle, 0); V.play(s.handle)
        fire(el, 'timeupdate')
      } else {
        s.playing = false; s.lastTime = 0
        el.paused = true; el.ended = true
        fire(el, 'timeupdate'); fire(el, 'pause'); fire(el, 'ended')
        return
      }
    }
    if (s.handle && !el.paused) startClock(el)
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

  // The time: the player's while there is one, else the time a load will start from. Setting it seeks: the frame
  // at that time is decoded at once, playing or paused, and 'seeking' then 'seeked' follow as tasks.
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
      V.seek(s.handle, t)
      this.ended = false; this.seeking = true
      present(this)
      const n = ++s.seeks, handle = s.handle
      fire(this, 'seeking')
      g.setTimeout(() => {
        if (s.seeks !== n || s.handle !== handle) return  // a later seek, or another source: its events count
        this.seeking = false
        fire(this, 'timeupdate'); fire(this, 'seeked')
      }, 0)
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
  const quality0 = proto.getVideoPlaybackQuality
  proto.getVideoPlaybackQuality = function getVideoPlaybackQuality() {
    if (isStream(this) || !state(this).handle) return quality0.call(this)
    return { creationTime: now(), droppedVideoFrames: 0, totalVideoFrames: state(this).frames, corruptedVideoFrames: 0 }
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
      if (V.ended(s.handle)) { V.seek(s.handle, 0); present(this) }  // play() at the end starts over
      this.ended = false
      V.play(s.handle)
      s.playing = true; s.lastTime = 0; s.lastUpdate = 0
      fire(this, 'playing')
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
    stopClock(s)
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
