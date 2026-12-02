// MessagePort and MessageChannel, one implementation for the page (workers/index.js), every worker
// (workers/worker-global.js) and the service worker's scope (serviceworker/scope.js).
//
// A port talks to its entangled peer. The peer is either in this realm (the other end of a MessageChannel made here,
// until one end is transferred) or across a link: a worker this realm started, or this worker's parent. A link
// (link() below) carries messages as { __port: id, data, ports: [ids] } and keeps the receivers of its ids.
//
// Ids belong to a link, and each side of it allocates its own: the parent side even ids, the worker side odd ones. The
// two directions of a link can never share an id, however long the session runs.
//
// Transferring a port gives its place to the other side:
//   - When its peer is here, that peer now talks over the link: transfer port2 to a worker and keep port1, and port1
//     talks to the worker.
//   - When the port already talks over a link (it came from another realm), it stays here as a relay between the two
//     links: a page's port that a worker hands on to a nested worker reaches the page, and a nested worker's port
//     handed up reaches the nested worker. A relay transfers the ArrayBuffers of what came over a link (its own clone) instead of copying them.
//   - Messages that were queued on it, or are still on their way to it, follow it, after the message that carries
//     it. One still in flight on another link may yet arrive first: the link holds it until the port does.
//   - Nothing is handed over until the message carrying the port has been cloned and sent (post).
export function makePorts(g) {
  const transferList = (transfer) => Array.isArray(transfer) ? transfer : transfer?.transfer ?? []
  // The ArrayBuffers in a relayed message (its own, and those under its typed arrays), to move rather than copy. Only
  // plain containers are searched: a Blob's bytes are the host's to clone.
  const buffersIn = (data) => {
    const out = new Set(), seen = new Set()
    const walk = (v) => {
      if (v === null || typeof v !== 'object' || seen.has(v)) return
      seen.add(v)
      if (v instanceof ArrayBuffer) { out.add(v); return }
      if (ArrayBuffer.isView(v)) { if (v.buffer instanceof ArrayBuffer) out.add(v.buffer); return }
      if (Array.isArray(v)) { for (const x of v) walk(x); return }
      if (v instanceof Map) { for (const [k, x] of v) { walk(k); walk(x) } return }
      if (v instanceof Set) { for (const x of v) walk(x); return }
      const proto = Object.getPrototypeOf(v)
      if (proto === Object.prototype || proto === null) for (const k of Object.keys(v)) walk(v[k])
    }
    walk(data); return [...out]
  }
  // Sends a message carrying `ports` over link `dest`: sendWith(ids) does the send (the clone, which may throw). Ports
  // are handed over only once it has succeeded, so a DataCloneError leaves every one of them as it was.
  const post = (dest, ports, sendWith) => {
    const seen = new Set()
    for (const p of ports) {
      if (p._relay || p._closed || seen.has(p)) throw new g.DOMException('A MessagePort could not be cloned because it was already transferred, closed or listed twice.', 'DataCloneError')
      seen.add(p)
    }
    const ids = ports.map(() => dest.alloc())
    sendWith(ids)
    ports.forEach((p, i) => p._handOver(dest, ids[i]))
  }
  const send = (link, data, ports, buffers) => post(link.dest, ports, (ids) => link.dest.send({ __port: link.id, data, ports: ids }, buffers))
  const OWNED = Symbol('owned')
  const CLOSED = { _receive() {} }  // a closed port's id: what still comes for it is dropped, not held

  class MessagePort extends g.EventTarget {
    constructor() {
      super()
      this._peer = null; this._link = null; this._relay = null; this._closed = false
      this._queue = []; this._started = false; this._onmessage = null; this.onmessageerror = null
    }
    set onmessage(f) { this._onmessage = f; if (f) this.start() }
    get onmessage() { return this._onmessage }
    start() { this._started = true; const q = this._queue; this._queue = []; for (const e of q) this.dispatchEvent(e) }
    postMessage(data, transfer) {
      if (this._closed || this._relay) return
      const list = transferList(transfer), buffers = list.filter((t) => t instanceof ArrayBuffer), ports = list.filter((t) => t instanceof MessagePort)
      if (this._peer) { const peer = this._peer; g.setTimeout(() => peer._receive(data, ports), 0); return }
      if (this._link) send(this._link, data, ports, buffers)
    }
    close() {
      if (this._relay || this._closed) return  // a transferred port is not this realm's to close
      this._closed = true
      if (this._peer) this._peer._peer = null
      if (this._link) this._link.dest.inbound.set(this._link.id, CLOSED)
      this._peer = null; this._link = null; this._queue = []
    }
    // A message for this port: from its peer here, or from its link (`owned`: a clone this realm may move on).
    _receive(data, ports, owned = false) {
      if (this._relay) { send(this._relay, data, ports, owned ? buffersIn(data) : []); return }
      if (this._closed) return
      const e = new g.MessageEvent('message', { data, ports }); e[OWNED] = owned
      if (!this._started && !this._onmessage) { this._queue.push(e); return }
      this.dispatchEvent(e)
    }
    // This port went over link `dest` as `id` (post): its peer, or the link it came from, talks there from now on.
    _handOver(dest, id) {
      if (this._peer) {
        const peer = this._peer; this._peer = null; peer._peer = null
        peer._link = { dest, id }; dest.inbound.set(id, peer)
      } else if (this._link) {
        const back = this._link
        dest.inbound.set(id, { _receive: (data, ports) => send(back, data, ports, buffersIn(data)) })  // always from a link
      }
      this._relay = { dest, id }
      const q = this._queue; this._queue = []; for (const e of q) send(this._relay, e.data, e.ports, e[OWNED] ? buffersIn(e.data) : [])
    }
  }
  class MessageChannel {
    constructor() { this.port1 = new MessagePort(); this.port2 = new MessagePort(); this.port1._peer = this.port2; this.port2._peer = this.port1 }
  }
  // A link to a worker (side 'parent': this realm started it) or to this worker's parent (side 'worker'); send(msg,
  // buffers) delivers a message to the other side.
  const link = (sendFn, side) => {
    let next = side === 'parent' ? 2 : 1
    return { send: sendFn, inbound: new Map(), early: new Map(), alloc: () => { const id = next; next += 2; return id } }
  }
  // The port that arrived over `dest` under `id`; what came for it before it was announced is delivered to it now.
  const fromLink = (dest, id) => {
    const p = new MessagePort(); p._link = { dest, id }; dest.inbound.set(id, p)
    const early = dest.early.get(id); if (early) { dest.early.delete(id); for (const [data, ports] of early) p._receive(data, ports, true) }
    return p
  }
  // A { __port, data, ports } message that came over `dest`; false when it is not one. A message for an id not yet
  // announced waits for it (a transferred port's queue is sent ahead of the message that carries the port).
  const route = (dest, msg) => {
    if (msg?.__port === undefined) return false
    const ports = (msg.ports ?? []).map((id) => fromLink(dest, id)), r = dest.inbound.get(msg.__port)
    if (r) r._receive(msg.data, ports, true)
    else { let q = dest.early.get(msg.__port); if (!q) dest.early.set(msg.__port, q = []); q.push([msg.data, ports]) }
    return true
  }
  return { MessagePort, MessageChannel, link, fromLink, route, post, transferList }
}
