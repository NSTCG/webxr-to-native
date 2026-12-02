import test from 'node:test'; import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { install as installCore } from '../src/dom-lite/index.js'
import { install as installFetch } from '../src/fetch/index.js'
import { install as installWorkers } from '../src/workers/index.js'
test('Worker wraps __native.worker and routes messages/ports', async () => {
  const spawned = []; let hostCb = null; const posted = []
  const g = Object.create(null); g.__native = fakeNative({ worker: { spawn: (src, url, mod) => { spawned.push({ src, url, mod }); return 7 }, post: (id, msg, bufs) => { if (msg.data === 'unclonable') throw new Error('DataCloneError'); posted.push({ id, msg, bufs }) }, terminate: () => {}, onMessage: (cb) => { hostCb = cb }, onError: () => {} }, assets: { read: () => null, readText: (p) => p === 'w.js' ? 'self.onmessage = e => postMessage(e.data * 2)' : null, exists: () => true, mime: () => 'text/javascript' } })
  g.Promise = Promise; installCore(g); installFetch(g); installWorkers(g)
  const w = new g.Worker('/w.js'); assert.equal(spawned[0].url, 'https://app.local/w.js'); assert.match(spawned[0].src, /onmessage/)
  const buf = new ArrayBuffer(8); w.postMessage({ a: 1 }, [buf]); assert.equal(posted[0].id, 7); assert.deepEqual(posted[0].msg.data, { a: 1 }); assert.equal(posted[0].bufs[0], buf)
  const got = new Promise(r => w.onmessage = (e) => r(e.data)); hostCb(7, { __msg: 1, data: 42, ports: [] }); assert.equal(await got, 42)
  // port2 transferred to the worker, port1 kept: the worker's messages on port2 arrive on port1, and port1 posts to it
  const ch = new g.MessageChannel(); w.postMessage('p', [ch.port2]); const pid = posted[1].msg.ports[0]; assert.ok(pid)
  const onPort = new Promise(r => ch.port1.onmessage = (e) => r(e.data)); hostCb(7, { __port: pid, data: 'via port', ports: [] }); assert.equal(await onPort, 'via port')
  ch.port1.postMessage('to worker'); assert.equal(JSON.stringify(posted[2].msg), JSON.stringify({ __port: pid, data: 'to worker', ports: [] }))
  // a message whose clone throws hands no port over: the same port goes with the next message, and port1 talks to the worker
  const ch3 = new g.MessageChannel(); const before = posted.length
  assert.throws(() => w.postMessage('unclonable', [ch3.port2])); assert.equal(posted.length, before)
  w.postMessage('again', [ch3.port2]); const pid3 = posted[posted.length - 1].msg.ports[0]
  ch3.port1.postMessage('after'); assert.equal(JSON.stringify(posted[posted.length - 1].msg), JSON.stringify({ __port: pid3, data: 'after', ports: [] }))
  assert.throws(() => w.postMessage('twice', [ch3.port1, ch3.port1]), /DataCloneError|listed twice/)
  // a message for a port the worker sends, arriving before the message that announces the port, waits for it
  hostCb(7, { __port: 41, data: 'ahead', ports: [] }); const ahead = new Promise(r => { w.onmessage = (e) => { e.ports[0].onmessage = (m) => r(m.data) } })
  hostCb(7, { __msg: 1, data: 'port', ports: [41] }); assert.equal(await ahead, 'ahead')
  // a message port1 posted just before port2 was transferred follows port2 to the worker
  const ch2 = new g.MessageChannel(); ch2.port1.postMessage('early'); w.postMessage('p2', [ch2.port2]); const at = posted.length, pid2 = posted[at - 1].msg.ports[0]
  await new Promise(r => setTimeout(r, 5)); assert.equal(JSON.stringify(posted[at].msg), JSON.stringify({ __port: pid2, data: 'early', ports: [] }))
  // blob worker source
  const b = new g.Blob(['postMessage(1)'], { type: 'text/javascript' }); new g.Worker(g.URL.createObjectURL(b)); assert.equal(spawned[1].src, 'postMessage(1)')
})

// The worker prelude (bundled as assets/host-worker.js) in a context of its own, over a fake worker __native: a
// host.json web.remote prefix is fetched from the network in a worker too, the rest from the packed files.
test('in a worker, web.remote prefixes go to the network and other same-origin URLs to the packed files', async () => {
  const { buildSync } = await import('esbuild'); const vm = await import('node:vm')
  const prelude = buildSync({ entryPoints: [new URL('../src/workers/worker-global.js', import.meta.url).pathname], bundle: true, format: 'iife', write: false, platform: 'neutral', logLevel: 'silent' }).outputFiles[0].text
  const ctx = vm.createContext({ setTimeout })
  vm.runInContext(`
    const bytes = (s) => Uint8Array.from(s, (c) => c.charCodeAt(0)).buffer
    globalThis.nets = []; globalThis.reads = []
    globalThis.__native = {
      now: () => 0, setTimer: (ms, rep, cb) => { setTimeout(cb, ms); return 1 }, clearTimer() {}, close() {}, log() {}, postMessage() {}, onMessage() {},
      assetRead: (p) => { reads.push(p); return p === 'data.json' ? bytes('{"packed":true}') : null }, assetMime: () => 'application/json',
      fetch: (m, u, h, b, cb) => { nets.push(u); cb(200, 'OK', [['content-type', 'application/json']], bytes('{"remote":true}'), null) },
      url: 'https://app.local/assets/w.js', origin: 'https://app.local', userAgent: 'w', remote: ['/api/'],
    }`, ctx)
  vm.runInContext(prelude, ctx)
  assert.deepEqual({ ...await vm.runInContext("fetch('/api/score').then((r) => r.json())", ctx) }, { remote: true })
  assert.deepEqual({ ...await vm.runInContext("fetch('/data.json').then((r) => r.json())", ctx) }, { packed: true })
  assert.deepEqual([...ctx.nets], ['https://app.local/api/score']); assert.deepEqual([...ctx.reads], ['data.json'])
})

// A worker's own workers: the page's Worker class over the worker's __native.worker, URLs against the worker's script,
// the worker's MessagePort handed on by id from the worker's own range.
test('in a worker, new Worker spawns a nested worker through the worker natives', async () => {
  const { buildSync } = await import('esbuild'); const vm = await import('node:vm')
  const prelude = buildSync({ entryPoints: [new URL('../src/workers/worker-global.js', import.meta.url).pathname], bundle: true, format: 'iife', write: false, platform: 'neutral', logLevel: 'silent' }).outputFiles[0].text
  const ctx = vm.createContext({ setTimeout })
  vm.runInContext(`
    const bytes = (s) => Uint8Array.from(s, (c) => c.charCodeAt(0)).buffer
    globalThis.spawned = []; globalThis.posted = []; globalThis.ended = []; globalThis.hooks = []; globalThis.up = []
    globalThis.__native = {
      now: () => 0, setTimer: (ms, rep, cb) => { setTimeout(cb, ms); return 1 }, clearTimer() {}, close() {}, log() {}, postMessage: (m) => up.push(m), onMessage: (cb) => { globalThis.fromParent = cb },
      assetRead: (p) => p === 'assets/inner.js' ? bytes('postMessage(1)') : null, assetMime: () => 'text/javascript', fetch() {},
      url: 'https://app.local/assets/outer.js', origin: 'https://app.local', userAgent: 'w', workerId: 3,
      blobHooks: (b, f) => hooks.push([b, f]),
      worker: { spawn: (src, url, mod) => { spawned.push({ src, url, mod }); return 9 }, post: (id, msg, bufs) => posted.push({ id, msg, bufs }), terminate: (id) => ended.push(id),
        onMessage: (cb) => { globalThis.childMessage = cb }, onError: (cb) => { globalThis.childError = cb } },
    }`, ctx)
  vm.runInContext(prelude, ctx)
  // the fetch module registered the Blob and File classes for the native clone
  assert.equal(ctx.hooks.length, 1); assert.equal(vm.runInContext('hooks[0][0] === Blob.prototype && hooks[0][1] === File.prototype', ctx), true)
  vm.runInContext(`globalThis.w = new Worker('inner.js'); globalThis.got = new Promise(r => w.onmessage = (e) => r(e.data)); globalThis.failed = new Promise(r => w.onerror = (e) => r(e.message))`, ctx)
  assert.deepEqual({ ...ctx.spawned[0] }, { src: 'postMessage(1)', url: 'https://app.local/assets/inner.js', mod: false })
  vm.runInContext(`w.postMessage({ n: 2 })`, ctx); assert.equal(ctx.posted[0].id, 9); assert.equal(ctx.posted[0].msg.data.n, 2)
  ctx.childMessage(9, { __msg: 1, data: 'up', ports: [] }); assert.equal(await ctx.got, 'up')
  ctx.childError(9, 'boom'); assert.equal(await ctx.failed, 'boom')
  const last = (list) => JSON.stringify(list[list.length - 1].msg ?? list[list.length - 1])
  // port2 of this worker's channel handed to the nested worker, port1 kept: the id is in this worker's range, the nested
  // worker's messages on it arrive on port1, and what port1 posts goes to the nested worker
  vm.runInContext(`globalThis.ch = new MessageChannel(); w.postMessage('port', [ch.port2]); globalThis.onPort = new Promise(r => ch.port1.onmessage = (e) => r(e.data))`, ctx)
  const pid = ctx.posted[1].msg.ports[0]; assert.equal(pid % 2, 0, `port id ${pid}: even, this side of the link is the parent`)
  ctx.childMessage(9, { __port: pid, data: 'via port', ports: [] }); assert.equal(await ctx.onPort, 'via port')
  vm.runInContext(`ch.port1.postMessage('back')`, ctx); assert.equal(last(ctx.posted), JSON.stringify({ __port: pid, data: 'back', ports: [] }))
  // a port from the page handed on to the nested worker: this worker relays between the two, both ways
  vm.runInContext(`onmessage = (e) => w.postMessage('fwd', [e.ports[0]])`, ctx); ctx.fromParent({ __msg: 1, data: 'take', ports: [18] })
  const fwd = ctx.posted[ctx.posted.length - 1].msg.ports[0]; assert.equal(fwd % 2, 0, `relay id ${fwd}`)
  ctx.childMessage(9, { __port: fwd, data: 'to page', ports: [] }); assert.equal(last(ctx.up), JSON.stringify({ __port: 18, data: 'to page', ports: [] }))
  ctx.fromParent({ __port: 18, data: 'to nested', ports: [] }); assert.equal(last(ctx.posted), JSON.stringify({ __port: fwd, data: 'to nested', ports: [] }))
  // and a nested worker's port handed up to the page
  vm.runInContext(`w.onmessage = (e) => postMessage('up', [e.ports[0]])`, ctx); ctx.childMessage(9, { __msg: 1, data: 'mine', ports: [7] })
  const upId = ctx.up[ctx.up.length - 1].ports[0]; assert.equal(upId % 2, 1, `relay id ${upId}: odd, this side of the link to the page is the worker`)
  ctx.fromParent({ __port: upId, data: 'down', ports: [] }); assert.equal(last(ctx.posted), JSON.stringify({ __port: 7, data: 'down', ports: [] }))
  ctx.childMessage(9, { __port: 7, data: 'up again', ports: [] }); assert.equal(last(ctx.up), JSON.stringify({ __port: upId, data: 'up again', ports: [] }))
  // the middle worker closing a port it handed on leaves the relay alone; a relayed message's ArrayBuffers are moved
  vm.runInContext(`onmessage = (e) => { globalThis.fp = e.ports[0]; w.postMessage('fwd2', [fp]) }`, ctx); ctx.fromParent({ __msg: 1, data: 'take', ports: [20] })
  const fwd2 = ctx.posted[ctx.posted.length - 1].msg.ports[0]; vm.runInContext(`fp.close()`, ctx)
  ctx.childMessage(9, { __port: fwd2, data: 'still', ports: [] }); assert.equal(last(ctx.up), JSON.stringify({ __port: 20, data: 'still', ports: [] }))
  const data = vm.runInContext('({ b: new ArrayBuffer(4), v: new Uint8Array(2) })', ctx), buf = data.b; ctx.fromParent({ __port: 20, data, ports: [] })
  const relayed = ctx.posted[ctx.posted.length - 1]; assert.equal(relayed.msg.__port, fwd2); assert.equal(relayed.bufs.length, 2); assert.ok(relayed.bufs.includes(buf))
  // a message for a port that arrives before the message announcing the port waits for it
  ctx.fromParent({ __port: 22, data: 'ahead', ports: [] })
  vm.runInContext(`globalThis.ahead = new Promise((r) => { onmessage = (e) => { e.ports[0].onmessage = (m) => r(m.data) } })`, ctx); ctx.fromParent({ __msg: 1, data: 'port', ports: [22] })
  assert.equal(await ctx.ahead, 'ahead')
  vm.runInContext(`w.terminate()`, ctx); assert.deepEqual([...ctx.ended], [9])
})
