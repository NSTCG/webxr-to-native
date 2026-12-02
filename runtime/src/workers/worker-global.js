// The WORKER prelude (bundled to assets/host-worker.js): self/postMessage/onmessage,
// timers, fetch (assets + http via the host pool), TextDecoder, console (native),
// importScripts, location, navigator — and no DOM, GL, XR or audio.
import { install as installFetch } from '../fetch/index.js'
import { install as installWasm } from '../wasm/index.js'
import * as ev from '../dom-lite/events.js'
import { atob, btoa } from '../fetch/base64.js'
import { DOMException, installAbort } from '../dom-lite/globals.js'
import { lookupObjectURL } from '../fetch/index.js'
import { makeImageData } from '../images/image_data.js'
import { install as installIntl } from '../intl/index.js'
import { install as installStorage } from '../storage/index.js'
import { install as installWorkers } from './index.js'
import { makePorts } from './ports.js'
import { installCrypto } from '../dom-lite/crypto.js'
const g = globalThis; const n = g.__native
// A minimal shim of the loop/assets/net/store/log/config/info surface the shared fetch module expects.
g.__native = { loop: { now: n.now, setTimer: n.setTimer, clearTimer: n.clearTimer, postTask: (cb) => n.setTimer(0, false, cb), onFrame() {}, exit: n.close }, assets: { read: n.assetRead, readText: (p) => { const b = n.assetRead(p); return b == null ? null : new TextDecoder().decode(new Uint8Array(b)) }, exists: (p) => n.assetRead(p) != null, mime: n.assetMime }, net: { fetch: n.fetch }, store: null, storage: n.storage, clone: n.clone ?? ((v) => v), log: n.log, config: { web: { origin: n.origin, remote: n.remote ?? [] } }, info: { userAgent: n.userAgent }, worker: n.worker, blobHooks: n.blobHooks, _raw: n }
Object.assign(g, ev)
g.self = g; g.window = undefined
// SharedArrayBuffer, shared WebAssembly.Memory and WebAssembly.Module cross to and from the page (host/js/worker.cpp)
// crossOriginIsolated as the page has it: host.json web.crossOriginIsolated, what a site's COOP/COEP headers would say.
g.isSecureContext = true; g.crossOriginIsolated = n.crossOriginIsolated === true
g.location = { href: n.url, origin: n.origin, protocol: n.origin.split(':')[0] + ':', host: n.origin.replace(/^https?:\/\//, ''), hostname: n.origin.replace(/^https?:\/\//, '').split(':')[0], pathname: '/', search: '', hash: '', toString: () => n.url }
g.__hostBaseURL = /^(blob|data):/.test(n.url) ? n.origin + '/' : n.url
g.navigator = { userAgent: n.userAgent, hardwareConcurrency: 4, language: 'en-US', languages: ['en-US'], onLine: true, platform: 'Linux aarch64' }
installIntl(g, n.intl)  // the system's locale (host.json js.intl on Android; intl/index.js)
const wrap = (cb, args) => typeof cb === 'function' ? (args.length ? () => cb(...args) : cb) : () => {}
g.setTimeout = (cb, ms = 0, ...a) => n.setTimer(Math.max(0, +ms || 0), false, wrap(cb, a)); g.clearTimeout = (id) => { if (id) n.clearTimer(id) }
g.setInterval = (cb, ms = 0, ...a) => n.setTimer(Math.max(1, +ms || 0), true, wrap(cb, a)); g.clearInterval = g.clearTimeout
g.queueMicrotask = (cb) => Promise.resolve().then(cb)
g.performance = { now: () => n.now(), timeOrigin: Date.now() - n.now(), mark() {}, measure() {}, getEntriesByName: () => [], getEntriesByType: () => [] }
// The host's clone (V8's serializer, Blobs and Files included: host/js/clone.h), as in the page.
g.structuredClone = n.clone ? (v) => n.clone(v) : (v) => JSON.parse(JSON.stringify(v))
installCrypto(g, n)  // the OS CSPRNG, as on the page (dom-lite/crypto.js)
g.atob = atob; g.btoa = btoa; g.DOMException = DOMException; installAbort(g)
installWasm(g, n)  // before fetch, as in the page
installFetch(g)
g.ImageData = makeImageData(g)  // the MSDF worker posts its atlas back as one
installStorage(g)  // IndexedDB + Cache API, as in the page (only with __native.storage: host.json storage)
// importScripts: same-origin assets, blob: URLs minted in this worker (three-mesh-bvh / troika rehydrate their module source that way) and data: URLs.
const scriptSource = (href) => {
  if (href.startsWith('blob:')) { const b = lookupObjectURL(href), shared = b ? null : n.worker?.blobGet?.(href.split('#')[0]); return b ? new g.TextDecoder().decode(b._bytes()) : shared ? new g.TextDecoder().decode(new Uint8Array(shared)) : null }
  if (href.startsWith('data:')) { const m = /^data:[^,]*?(;base64)?,(.*)$/s.exec(href); return m ? (m[1] ? atob(m[2]) : decodeURIComponent(m[2])) : null }
  return href.startsWith(n.origin + '/') ? g.__native.assets.readText(href.slice(n.origin.length + 1).split(/[?#]/)[0]) : null
}
g.importScripts = (...urls) => { for (const u of urls) { const href = new g.URL(String(u), g.__hostBaseURL).href; const src = scriptSource(href); if (src == null) throw new Error(`importScripts: ${href} not found`); (0, eval)(src) } }
// Messaging. The host wraps payloads as {__msg,data,ports} or {__port,id,data,ports}. MessagePorts are workers/ports.js's,
// with this worker's parent as a link (this side allocates its odd ids).
const target = new ev.EventTarget()
const P = makePorts(g)
const parent = P.link((m, b) => n.postMessage(m, b ?? []), 'worker')
const { MessagePort, MessageChannel } = P
const postWithPorts = (ports, sendWith) => P.post(parent, ports, sendWith)
g.MessagePort = MessagePort; g.MessageChannel = MessageChannel
g.addEventListener = (...a) => target.addEventListener(...a); g.removeEventListener = (...a) => target.removeEventListener(...a); g.dispatchEvent = (e) => target.dispatchEvent(e)
g.postMessage = (data, transfer) => { const list = P.transferList(transfer); const bufs = list.filter(t => t instanceof ArrayBuffer); postWithPorts(list.filter(t => t instanceof MessagePort), (ids) => n.postMessage({ __msg: 1, data, ports: ids }, bufs)) }
g.close = () => n.close()
const portsFor = (ids) => (ids ?? []).map((id) => P.fromLink(parent, id))
function hostMessage(msg) {
  if (P.route(parent, msg)) return
  const e = new ev.MessageEvent('message', { data: msg.data, ports: portsFor(msg.ports) }); target.dispatchEvent(e); if (typeof g.onmessage === 'function') g.onmessage(e)
}
n.onMessage(hostMessage)
g.onmessage = null; g.onerror = null; g.onunhandledrejection = null; g.onrejectionhandled = null
n.onRejection?.(ev.rejectionHook((e) => { e.target = g; target.dispatchEvent(e); const h = g['on' + e.type]; if (typeof h === 'function') { try { h.call(g, e) } catch (err) { n.log(3, `Uncaught (in on${e.type}) ${err?.stack ?? err}`) } } }))
g.WorkerGlobalScope = Object; g.DedicatedWorkerGlobalScope = Object
// Workers of this worker's own (host/js/worker.cpp runs them beside it; they end when it does): the page's Worker class.
installWorkers(g, { ports: P, baseURL: () => g.__hostBaseURL })
// What a worker flavour bundled on top of this prelude takes over (the service worker scope, runtime/src/serviceworker):
// the raw natives, the global's event target, this prelude's message handling, the ports that arrive with a message
// and how a port is sent to the parent.
export const internals = { native: n, target, hostMessage, portsFor, postWithPorts }
