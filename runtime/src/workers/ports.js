// MessagePort and MessageChannel, one implementation for the page (workers/index.js), every worker
// (workers/worker-global.js) and the service worker's scope (serviceworker/scope.js).
//
// A port talks to its entangled peer. The peer is either in this realm (the other end of a MessageChannel made here,
// until one end is transferred) or across a link: a worker this realm started, or this worker's parent. A link is
// { send(msg, buffers), inbound: Map<id, receiver> }; on it a port has an id, and messages travel as
// { __port: id, data, ports: [ids] }.
//
// Ids on a link are allocated by the realm that sends the port (the page counts from 1, worker N from (N+1)*1e6), so
// the two directions of one link never share an id.
//
// Transferring a port gives its place to the other side:
//   - When its peer is here, that peer now talks over the link: transfer port2 to a worker and keep port1, and port1
//     talks to the worker.
//   - When the port already talks over a link (it came from another realm), it stays here as a relay between the two
//     links: a page's port that a worker hands on to a nested worker reaches the page, and a nested worker's port
//     handed up reaches the nested worker.
//   - Messages that were queued on it, or are still on their way to it, follow it.
export function makePorts(g, firstId = 1) {
  let seq = firstId
  const transferList = (transfer) => Array.isArray(transfer) ? transfer : transfer?.transfer ?? []
  const send = (link, data, ports, buffers) => link.dest.send({ __port: link.id, data, ports: ports.map((p) => p._transfer(link.dest)) }, buffers)

  class MessagePort extends g.EventTarget {
    constructor(id) {
      super(); this._id = id ?? seq++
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
      this._closed = true
      if (this._peer) this._peer._peer = null
      if (this._link) this._link.dest.inbound.delete(this._link.id)
      this._peer = null; this._link = null; this._queue = []
    }
    // A message for this port: from its peer here, or from its link.
    _receive(data, ports) {
      if (this._relay) { send(this._relay, data, ports, []); return }
      if (this._closed) return
      const e = new g.MessageEvent('message', { data, ports })
      if (!this._started && !this._onmessage) { this._queue.push(e); return }
      this.dispatchEvent(e)
    }
    // Send this port over link `dest`: answers its id there.
    _transfer(dest) {
      if (this._relay || this._closed) throw new g.DOMException('A MessagePort could not be cloned because it was already transferred or closed.', 'DataCloneError')
      let id
      if (this._peer) {
        id = this._id; const peer = this._peer; this._peer = null; peer._peer = null
        peer._link = { dest, id }; dest.inbound.set(id, peer)
      } else {
        id = seq++; const back = this._link
        if (back) dest.inbound.set(id, { _receive: (data, ports) => send(back, data, ports, []) })
      }
      this._relay = { dest, id }
      const q = this._queue; this._queue = []; for (const e of q) send(this._relay, e.data, e.ports, [])
      return id
    }
  }
  class MessageChannel {
    constructor() { this.port1 = new MessagePort(); this.port2 = new MessagePort(); this.port1._peer = this.port2; this.port2._peer = this.port1 }
  }
  // The port that arrived over `dest` under `id`.
  const fromLink = (dest, id) => { const p = new MessagePort(id); p._link = { dest, id }; dest.inbound.set(id, p); return p }
  // A { __port, data, ports } message that came over `dest`; false when it is not one.
  const route = (dest, msg) => {
    if (msg?.__port === undefined) return false
    const r = dest.inbound.get(msg.__port); if (r) r._receive(msg.data, (msg.ports ?? []).map((id) => fromLink(dest, id)))
    return true
  }
  return { MessagePort, MessageChannel, fromLink, route, transferList }
}
