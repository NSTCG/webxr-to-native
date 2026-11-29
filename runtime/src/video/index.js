// video/index.js — <video> element playback through the native VP9/VP8 decoder (host.json video.elements;
// without it a video element plays nothing and play() rejects, dom-lite/index.js). The whole file is fetched,
// demuxed (WebM), and decoded on demand: each frame is VP9→RGBA on the native side, exposed as __rgba for the
// WebGL wrapper (pixels.js isImageSource) so Three.js VideoTexture works unmodified.
//
// Playback clock is driven from JS via requestAnimationFrame → __native.video.tick(handle, dt) each frame.
// requestVideoFrameCallback fires per new frame for the Three.js VideoTexture pattern.
//
// Events: loadedmetadata, loadeddata, canplay, play, playing, pause, ended, error, timeupdate.
export function install(g) {
  const V = g.__native?.video
  if (!V) return

  const proto = g.HTMLVideoElement && g.HTMLVideoElement.prototype
  if (!proto) return

  const absolute = (src) => { try { return new URL(src, g.location && g.location.href).href } catch { return src } }
  const fire = (el, type) => {
    try { el.dispatchEvent(new g.Event(type)) } catch (e) { g.__native?.log?.(2, `video ${type}: ${e}`) }
  }

  // Per-element state, lazily created.
  const state = (el) => el.__vstate || (el.__vstate = {
    handle: 0, url: null, token: 0, rafId: 0, lastTime: 0,
    rvfcId: 1, rvfcCallbacks: new Map(), rgba: null
  })

  // The decode cache: URL → { handle, info, refCount }.
  const cache = new Map()

  async function openVideo(url) {
    let entry = cache.get(url)
    if (entry) { entry.refCount++; return entry }
    const resp = await g.fetch(url)
    if (!resp.ok) throw new Error(`${url}: ${resp.status}`)
    const bytes = await resp.arrayBuffer()
    const handle = V.open(bytes)
    if (!handle) throw new Error(`${url}: failed to open video`)
    const info = V.info(handle)
    entry = { handle, info, refCount: 1 }
    cache.set(url, entry)
    return entry
  }

  function releaseVideo(url) {
    const entry = cache.get(url)
    if (!entry) return
    if (--entry.refCount <= 0) {
      V.close(entry.handle)
      cache.delete(url)
    }
  }

  // Animation loop: advances playback and fires requestVideoFrameCallback.
  function loop(el) {
    const s = state(el)
    if (!s.handle || el.paused) return
    const now = performance.now() / 1000
    const dt = s.lastTime > 0 ? Math.min(now - s.lastTime, 0.1) : 0  // cap at 100ms to avoid jumps
    s.lastTime = now
    V.tick(s.handle, dt)

    // Update the RGBA buffer for WebGL texture upload.
    const f = V.frame(s.handle)
    if (f && f.changed) {
      s.rgba = f.data
      el.videoWidth = f.width
      el.videoHeight = f.height
      // Fire requestVideoFrameCallback handlers.
      const cbs = s.rvfcCallbacks
      if (cbs.size) {
        const entries = [...cbs]
        cbs.clear()
        const metadata = { presentationTime: now * 1000, expectedDisplayTime: now * 1000, width: f.width, height: f.height, presentedFrames: 0 }
        for (const [, cb] of entries) {
          try { cb(now * 1000, metadata) } catch (e) { g.__native?.log?.(2, `rvfc: ${e}`) }
        }
      }
    }

    // Update element state.
    el.currentTime = V.currentTime(s.handle)
    if (V.ended(s.handle)) {
      el.paused = true
      s.lastTime = 0
      fire(el, 'pause')
      fire(el, 'ended')
      return
    }

    s.rafId = g.requestAnimationFrame(() => loop(el))
  }

  // __rgba getter: the WebGL wrapper's isImageSource() checks for this.
  Object.defineProperty(proto, '__rgba', {
    configurable: true, enumerable: false,
    get() { return state(this).rgba }
  })

  Object.defineProperty(proto, 'currentTime', {
    configurable: true, enumerable: true,
    get() {
      const s = state(this)
      return s.handle ? V.currentTime(s.handle) : 0
    },
    set(v) {
      const s = state(this)
      if (s.handle) V.seek(s.handle, Number(v) || 0)
    }
  })

  Object.defineProperty(proto, 'duration', {
    configurable: true, enumerable: true,
    get() {
      const s = state(this)
      if (!s.handle) return NaN
      const info = V.info(s.handle)
      return info ? info.duration : NaN
    }
  })

  Object.defineProperty(proto, 'readyState', {
    configurable: true, enumerable: true,
    get() {
      const s = state(this)
      return s.handle ? 4 : 0  // HAVE_ENOUGH_DATA or HAVE_NOTHING
    },
    set() {} // absorb writes from dom-lite constructor
  })

  proto.requestVideoFrameCallback = function(callback) {
    const s = state(this)
    const id = s.rvfcId++
    s.rvfcCallbacks.set(id, callback)
    return id
  }

  proto.cancelVideoFrameCallback = function(handle) {
    state(this).rvfcCallbacks.delete(handle)
  }

  proto.play = function play() {
    const s = state(this)
    const src = this.src || (typeof this.getAttribute === 'function' ? this.getAttribute('src') : '') || ''
    if (!src) return Promise.reject(new g.DOMException('The element has no supported sources.', 'NotSupportedError'))

    const url = absolute(src)
    // Already playing this source.
    if (!this.paused && s.handle && url === s.url) return Promise.resolve()

    const token = ++s.token
    // Stop previous playback.
    if (s.rafId) { g.cancelAnimationFrame(s.rafId); s.rafId = 0 }
    if (s.url && s.url !== url && s.handle) { releaseVideo(s.url); s.handle = 0; s.url = null; s.rgba = null }

    this.paused = false
    fire(this, 'play')

    return openVideo(url).then((entry) => {
      if (s.token !== token || this.paused) { releaseVideo(url); return }
      s.handle = entry.handle
      s.url = url
      this.videoWidth = entry.info.width
      this.videoHeight = entry.info.height
      this.width = entry.info.width
      this.height = entry.info.height
      fire(this, 'loadedmetadata')
      fire(this, 'loadeddata')
      fire(this, 'canplay')

      V.play(s.handle)
      s.lastTime = 0
      fire(this, 'playing')
      s.rafId = g.requestAnimationFrame(() => loop(this))
    }, (e) => {
      if (s.token !== token) return
      this.paused = true
      this.error = { code: 4, message: String(e && e.message || e) }
      fire(this, 'error')
      throw new g.DOMException(`${url}: ${this.error.message}`, 'NotSupportedError')
    })
  }

  proto.pause = function pause() {
    const s = state(this)
    s.token++
    if (s.handle) V.pause(s.handle)
    if (s.rafId) { g.cancelAnimationFrame(s.rafId); s.rafId = 0 }
    s.lastTime = 0
    if (!this.paused) { this.paused = true; fire(this, 'pause') }
  }

  proto.load = function load() {
    const s = state(this)
    s.token++
    if (s.rafId) { g.cancelAnimationFrame(s.rafId); s.rafId = 0 }
    if (s.handle && s.url) { releaseVideo(s.url) }
    s.handle = 0; s.url = null; s.rgba = null; s.lastTime = 0
    this.paused = true
    this.videoWidth = 0; this.videoHeight = 0
  }
}
