// video.js — a <video> that plays a camera (host.json media.camera): srcObject = a MediaStream with a camera's
// video track. The element has no picture of its own here (the host draws no document); what a page does with such
// a video is read its frames, and those come from the track:
//   gl.texImage2D / texSubImage2D(…, video), ctx.drawImage(video, …), createImageBitmap(video)
// all take `video.__frameSource()`, the track's current frame as an image source (webgl/pixels.js frameSource).
// videoWidth / videoHeight, readyState, the load events and requestVideoFrameCallback follow the track: the element
// is ready with the camera's first frame, and each later frame runs the frame callbacks (as a task of its own, in
// and out of an XR session, since the camera's rate is not the display's).
//
// Only streams: a <video> with a file `src` keeps rejecting play() (dom-lite), and a stream's audio tracks are not
// played by a <video> (an <audio> element plays them, webaudio/media-elements.js).
// Events: loadedmetadata, loadeddata, canplay, canplaythrough, resize, play, playing, pause, emptied.
export function installVideoElement(g, { isCameraTrack }) {
  const proto = g.HTMLVideoElement && g.HTMLVideoElement.prototype
  if (!proto) return
  const now = () => g.performance.now()
  const fire = (el, type) => { try { el.dispatchEvent(new g.Event(type)) } catch (e) { g.__native?.log?.(2, `video ${type}: ${e}`) } }
  const report = (e) => { if (typeof g.reportError === 'function') g.reportError(e); else g.__native?.log?.(3, `video frame callback: ${e?.stack ?? e}`) }
  const abort = () => new g.DOMException('The play() request was interrupted by a new load request.', 'AbortError')
  const state = (el) => el.__video || (el.__video = { stream: null, track: null, ready: false, seq: 0, frames: 0, t0: 0, time: 0, waiting: [], callbacks: new Map(), nextCb: 0, held: null })
  const play0 = proto.play, pause0 = proto.pause, load0 = proto.load

  Object.defineProperty(proto, 'srcObject', {
    configurable: true, enumerable: true,
    get() { return state(this).stream },
    set(v) {
      const s = state(this), had = s.track
      if (had) had._detach(this)
      for (const w of s.waiting.splice(0)) w.reject(abort())
      s.stream = v ?? null; s.track = null; s.ready = false; s.seq = 0; s.time = 0; s.t0 = now()
      s.held = null  // the frame a paused element held was the stream's before
      this.readyState = 0; this.videoWidth = 0; this.videoHeight = 0
      if (had) fire(this, 'emptied')
      const track = v && typeof v.getVideoTracks === 'function' ? v.getVideoTracks()[0] : null
      if (!track || !isCameraTrack(track)) return
      s.track = track; track._attach(this)
      // currentTime runs while it plays this stream (the constructor made it a plain 0): from its first frame, and
      // not at all once the stream is taken off again
      Object.defineProperty(this, 'currentTime', { configurable: true, enumerable: true, get: () => (this.paused || !s.ready ? s.time : s.time + (now() - s.t0) / 1000), set() {} })
      // A camera that is already delivering (a second element on a running track) makes it ready without waiting
      // for the next frame; either way off this call, as a browser's load is.
      g.setTimeout(() => { if (s.track === track) this.__videoFrame() }, 0)
      if (this.autoplay && this.paused) this.play().catch(() => {})
    },
  })

  // The track has a new frame (media/index.js, from native's 'frame' event), or the element was just given a track.
  proto.__videoFrame = function __videoFrame() {
    const s = state(this), t = s.track
    if (!t || !t._hasFrame()) return
    const w = t._info.width, h = t._info.height
    if (!s.ready) {
      s.ready = true
      this.videoWidth = w; this.videoHeight = h; this.readyState = 4
      fire(this, 'loadedmetadata'); fire(this, 'loadeddata'); fire(this, 'resize'); fire(this, 'canplay'); fire(this, 'canplaythrough')
      if (!this.paused) { s.t0 = now(); fire(this, 'playing'); for (const w of s.waiting.splice(0)) w.resolve() }
    }
    else if (w !== this.videoWidth || h !== this.videoHeight) { this.videoWidth = w; this.videoHeight = h; fire(this, 'resize') }  // the camera changed its size
    // A frame is presented once: this runs for each of native's frame events and once off the srcObject setter,
    // and the two can be about the same frame.
    const n = t._seqNow()
    if (this.paused || n === s.seq) return
    s.seq = n; s.frames++
    if (!s.callbacks.size) return
    const cbs = s.callbacks; s.callbacks = new Map()
    const ts = now(), meta = { presentationTime: ts, expectedDisplayTime: ts, width: w, height: h, mediaTime: this.currentTime, presentedFrames: s.frames, captureTime: ts }
    for (const cb of cbs.values()) { try { cb(ts, meta) } catch (e) { report(e) } }
  }
  // The track ended (media/index.js). An element that never got a frame will not get one: a play() still waiting for
  // it is refused, as a browser refuses one whose source turns out to have nothing to play.
  proto.__videoEnded = function __videoEnded() {
    const s = state(this)
    if (s.ready) return
    for (const w of s.waiting.splice(0)) w.reject(new g.DOMException('The camera ended before its first frame.', 'NotSupportedError'))
  }
  // The current frame for texImage2D / drawImage / createImageBitmap; null before the first one. A paused element
  // keeps the frame it was paused on.
  proto.__frameSource = function __frameSource() {
    const s = this.__video
    if (!s || !s.track) return null
    if (this.paused && s.held) return s.held
    return s.track._frame()
  }

  proto.play = function play() {
    const s = state(this)
    if (!s.track) return play0.call(this)
    if (this.paused) { this.paused = false; s.held = null; s.t0 = now(); fire(this, 'play'); if (s.ready) fire(this, 'playing') }
    if (s.ready) return Promise.resolve()
    return new Promise((resolve, reject) => s.waiting.push({ resolve, reject }))  // settles with the camera's first frame
  }
  proto.pause = function pause() {
    const s = state(this)
    if (!s.track) return pause0.call(this)
    if (this.paused) return
    s.time += (now() - s.t0) / 1000
    // the picture stops here: a copy, since the track's buffer goes on to the next frame
    const f = s.track._frame()
    s.held = f ? { width: f.width, height: f.height, __rgba: f.__rgba.slice(), __premultiplied: true, seq: f.seq, time: f.time } : null
    this.paused = true
    for (const w of s.waiting.splice(0)) w.reject(new g.DOMException('The play() request was interrupted by a call to pause().', 'AbortError'))
    fire(this, 'pause')
  }
  proto.load = function load() { if (!state(this).track) return load0.call(this) }  // a stream has nothing to load again

  proto.requestVideoFrameCallback = function requestVideoFrameCallback(cb) {
    if (typeof cb !== 'function') throw new TypeError('requestVideoFrameCallback: the callback is not a function')
    const s = state(this); s.callbacks.set(++s.nextCb, cb); return s.nextCb
  }
  proto.cancelVideoFrameCallback = function cancelVideoFrameCallback(id) { state(this).callbacks.delete(id) }
  proto.getVideoPlaybackQuality = function getVideoPlaybackQuality() {
    return { creationTime: now(), droppedVideoFrames: 0, totalVideoFrames: state(this).frames, corruptedVideoFrames: 0 }
  }
}
