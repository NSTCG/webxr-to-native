// Worker / MessageChannel / MessagePort on the host side (`__native.worker`; host/js/worker.cpp).
// Messages cross isolates as ValueSerializer buffers; MessagePorts travel by id over each worker's link
// (workers/ports.js has how a transferred port keeps talking to its peer).
// A worker installs the same Worker class for workers of its own (workers/worker-global.js): `nested` then brings that
// global's ports (its makePorts) and the base URL its relative URLs resolve against, and only Worker is defined on the
// global.
import { makePorts } from './ports.js'
export function install(g, nested) {
  const n = g.__native; const W = n.worker
  if (!W?.spawn) return
  const workers = new Map()
  const P = nested?.ports ?? makePorts(g)
  // host.json debug.workers: every message crossing the worker boundary, summarised (bring-up aid).
  const dbg = n.config?.debug?.workers ? (dir, wid, msg) => { let s; try { s = JSON.stringify(msg, (k, v) => v instanceof ArrayBuffer ? `[ArrayBuffer ${v.byteLength}]` : ArrayBuffer.isView(v) ? `[${v.constructor.name} ${v.length}]` : v) } catch (e) { s = '<unserialisable ' + e.message + '>' } n.log(1, `worker ${wid} ${dir} ${s.length > 300 ? s.slice(0, 300) + '…' : s}`) } : null
  const split = (transfer) => { const list = P.transferList(transfer); return { buffers: list.filter((t) => t instanceof ArrayBuffer), ports: list.filter((t) => t instanceof P.MessagePort) } }

  // WP-27: a service worker's thread is a Worker spawned with its script in hand and the service-worker prelude
  // (spawnRaw below); a page a service worker controls has its Worker scripts fetched through it (SW_HOOK).
  let rawSpawn = null
  class Worker extends g.EventTarget {
    constructor(url, opts = {}) {
      super(); const raw = rawSpawn; rawSpawn = null
      this.onmessage = null; this.onerror = null; this.onmessageerror = null
      this._link = P.link((m, b) => this._send(m, b), 'parent')  // this worker's MessagePorts by id
      const href = new g.URL(String(url), nested ? nested.baseURL() : g.location.href).href; const isModule = opts.type === 'module'
      let src
      if (raw) src = raw.src
      else if (href.startsWith('blob:')) {  // this realm's, or a script blob another realm minted (W.blobGet: host/js/worker.cpp)
        const b = g.__hostLookupObjectURL(href), shared = b ? null : W.blobGet?.(href.split('#')[0]); if (!b && !shared) throw new g.DOMException(`Worker: unknown blob ${href}`, 'NetworkError')
        src = new g.TextDecoder().decode(b ? b._bytes() : new Uint8Array(shared)) }
      else if (href.startsWith('data:')) { const m = /^data:[^,]*?(;base64)?,(.*)$/s.exec(href); src = m[1] ? g.atob(m[2]) : decodeURIComponent(m[2]) }
      else { const origin = g.location.origin; if (!href.startsWith(origin + '/')) throw new g.DOMException('Worker: cross-origin script', 'SecurityError')
        const sw = g[SW_HOOK]; if (sw && sw.controlled(href)) { this._viaServiceWorker(sw, href, isModule); return }
        src = n.assets.readText(href.slice(origin.length + 1).split(/[?#]/)[0]); if (src == null) throw new g.DOMException(`Worker: ${href} not found`, 'NetworkError') }
      this._id = W.spawn(src, href, isModule, raw ? raw.opts : undefined); workers.set(this._id, this)
    }
    // The script comes from the controlling service worker (or the network path it falls back to): messages posted
    // before it arrives wait for the spawn (their transferred buffers are detached then, not at postMessage).
    _viaServiceWorker(sw, href, isModule) {
      this._id = null; this._early = []
      sw.load(href, 'worker').then((r) => { if (!r.ok) throw new Error(`HTTP ${r.status}`); return r.text() }).then((src) => {
        if (this._early === null) return  // terminated meanwhile
        this._id = W.spawn(src, href, isModule); workers.set(this._id, this)
        const q = this._early; this._early = undefined; for (const [d, b] of q) this._send(d, b)
      }, (e) => { n.log(2, `Worker ${href}: ${e?.message ?? e}`); this._early = null; this.dispatchEvent(new g.Event('error')) })
    }
    _send(data, buffers) { if (this._early) { this._early.push([data, buffers]); return } if (this._id == null) return; if (dbg) dbg('<-', this._id, data); W.post(this._id, data, buffers) }
    postMessage(data, transfer) { const t = split(transfer); P.post(this._link, t.ports, (ids) => this._send({ __msg: 1, data, ports: ids }, t.buffers)) }
    terminate() { if (this._id == null) { this._early = null; return } W.terminate(this._id); workers.delete(this._id) }
    _onNative(msg) {
      if (dbg) dbg('->', this._id, msg)
      if (P.route(this._link, msg)) return
      this.dispatchEvent(new g.MessageEvent('message', { data: msg.data, ports: (msg.ports ?? []).map((id) => P.fromLink(this._link, id)) }))
    }
  }
  W.onMessage((id, msg) => { const w = workers.get(id); if (w) w._onNative(msg) })
  W.onError((id, message) => { const w = workers.get(id); if (w) w.dispatchEvent(new g.ErrorEvent('error', { message })) })
  class SharedWorker { constructor() { throw new g.DOMException('SharedWorker unsupported', 'NotSupportedError') } }
  if (nested) { g.Worker = Worker; return }
  Object.assign(g, { Worker, MessageChannel: P.MessageChannel, MessagePort: P.MessagePort, SharedWorker })
  // For the service-worker runtime only (runtime/src/index.js hands it over; nothing on the page's global): a Worker
  // running `src` as `href` with spawn options ({prelude, init}: host/js/worker.cpp), whose messages tagged __sw go to
  // onControl instead of its events.
  return {
    spawnRaw(src, href, isModule, opts, onControl) {
      rawSpawn = { src, opts }; const w = new Worker(href, { type: isModule ? 'module' : 'classic' })
      const base = w._onNative; w._onNative = (msg) => { if (msg && msg.__sw !== undefined) onControl(msg); else base.call(w, msg) }
      return w
    },
    // The service-worker registry's port traffic with that thread (serviceworker/index.js).
    postWithPorts: (w, ports, sendWith) => P.post(w._link, ports, sendWith),
    portFrom: (w, id) => P.fromLink(w._link, id),
  }
}
// The page's hook for a controlling service worker (runtime/src/serviceworker), absent unless web.serviceWorker is on.
const SW_HOOK = Symbol.for('webxr-host.serviceworker')
