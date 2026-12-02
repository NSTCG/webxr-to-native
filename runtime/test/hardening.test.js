// WP-28a: crypto from the OS CSPRNG (page and workers), worker structuredClone through the native serializer,
// fetch reporting the URL that answered after the host's redirects.
import test from 'node:test'; import assert from 'node:assert/strict'
import vm from 'node:vm'
import { build } from 'esbuild'
import { fileURLToPath } from 'node:url'
import { fakeNative } from './fake-native.js'
import { install as installCore } from '../src/dom-lite/index.js'
import { install as installFetch } from '../src/fetch/index.js'
import { makeCrypto, installCrypto, MAX_BYTES } from '../src/dom-lite/crypto.js'

const nodeFill = (v) => { globalThis.crypto.getRandomValues(new Uint8Array(v.buffer, v.byteOffset, v.byteLength)) }
const throwsName = (f, name) => assert.throws(f, (e) => e.name === name)

test('getRandomValues: integer typed arrays only, 65536 bytes, the same array back', () => {
  const seen = []; const c = makeCrypto((v) => { seen.push(v); nodeFill(v) })
  for (const T of [Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array, Int32Array, Uint32Array, BigInt64Array, BigUint64Array]) {
    const a = new T(64); assert.equal(c.getRandomValues(a), a, T.name)
  }
  assert.equal(seen.length, 9)
  const big = new Uint8Array(MAX_BYTES); assert.equal(c.getRandomValues(big), big)
  assert.ok(big.some((b) => b !== 0), 'random bytes came back')
  throwsName(() => c.getRandomValues(new Uint8Array(MAX_BYTES + 1)), 'QuotaExceededError')
  throwsName(() => c.getRandomValues(new Uint32Array(MAX_BYTES / 4 + 1)), 'QuotaExceededError')
  throwsName(() => c.getRandomValues(new Float32Array(4)), 'TypeMismatchError')
  throwsName(() => c.getRandomValues(new Float64Array(4)), 'TypeMismatchError')
  throwsName(() => c.getRandomValues(new DataView(new ArrayBuffer(4))), 'TypeMismatchError')
  throwsName(() => c.getRandomValues([1, 2, 3]), 'TypeMismatchError')
  throwsName(() => c.getRandomValues(new ArrayBuffer(4)), 'TypeMismatchError')
  const e = (() => { try { c.getRandomValues(new Float32Array(1)) } catch (x) { return x } })(); assert.equal(e.code, 17)
  // A view into a larger buffer: the fill gets the view (its own offset and length), the rest is untouched.
  const buf = new Uint8Array(32); const sub = buf.subarray(8, 24); c.getRandomValues(sub)
  assert.equal(seen.at(-1), sub); assert.ok(buf.subarray(0, 8).every((b) => b === 0) && buf.subarray(24).every((b) => b === 0))
  assert.equal(c.getRandomValues(new Uint8Array(0)).length, 0)
})

test('randomUUID: version 4, variant 10, fresh each call, from the fill', () => {
  let calls = 0; const c = makeCrypto((v) => { calls++; nodeFill(v) })
  const ids = new Set(); for (let i = 0; i < 200; i++) { const u = c.randomUUID(); assert.match(u, /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/); ids.add(u) }
  assert.equal(ids.size, 200); assert.equal(calls, 200)
})

test('page crypto uses __native.randomFill, never Math.random', () => {
  const filled = []; const g = Object.create(null); g.Promise = Promise
  g.__native = fakeNative({ randomFill: (v) => { filled.push(v.byteLength); nodeFill(v) } })
  const rnd = Math.random; Math.random = () => { throw new Error('Math.random used') }
  try {
    installCore(g)
    const a = g.crypto.getRandomValues(new Uint16Array(8)); assert.equal(a.length, 8); assert.deepEqual(filled, [16])
    assert.match(g.crypto.randomUUID(), /^[0-9a-f-]{36}$/); assert.equal(filled.at(-1), 16)
    throwsName(() => g.crypto.getRandomValues(new Float32Array(2)), 'TypeMismatchError')
  } finally { Math.random = rnd }
})

test('without the native: an existing crypto is kept; with none, a logged Math.random fallback', () => {
  const own = { getRandomValues: (a) => a }
  const g1 = { crypto: own }; installCrypto(g1, {}); assert.equal(g1.crypto.getRandomValues, own.getRandomValues)
  const logs = []; const g2 = {}; installCrypto(g2, { log: (l, t) => logs.push([l, t]) })
  g2.crypto.getRandomValues(new Uint8Array(4)); g2.crypto.getRandomValues(new Uint8Array(4))
  assert.equal(logs.length, 1); assert.match(logs[0][1], /not secure/)
})

test('fetch: Response.url and redirected from the host-followed chain', async () => {
  const g = Object.create(null); g.Promise = Promise
  g.__native = fakeNative({ net: { fetch: (m, u, h, b, cb) => cb(200, 'OK', [['content-type', 'text/plain']], new TextEncoder().encode('x').buffer, null, u.includes('/old') ? 'https://cdn.example.com/new' : u) } })
  installCore(g); installFetch(g)
  const r = await g.fetch('https://api.example.com/old'); assert.equal(r.url, 'https://cdn.example.com/new'); assert.equal(r.redirected, true)
  const s = await g.fetch('https://api.example.com/same'); assert.equal(s.url, 'https://api.example.com/same'); assert.equal(s.redirected, false)
  // An older host without finalUrl: the request's URL, not redirected.
  g.__native.net.fetch = (m, u, h, b, cb) => cb(200, 'OK', [], new ArrayBuffer(0), null); const o = await g.fetch('https://api.example.com/o'); assert.equal(o.url, 'https://api.example.com/o'); assert.equal(o.redirected, false)
})

// The worker prelude as host-worker.js is built (runtime/build.mjs), run in a fresh context over a fake worker
// __native: structuredClone is the native serializer's, crypto the native fill's.
test('worker prelude: structuredClone through __native.clone, crypto through __native.randomFill', async () => {
  const r = await build({ entryPoints: [fileURLToPath(new URL('../src/workers/worker-global.js', import.meta.url))], bundle: true, format: 'iife', target: 'es2022', platform: 'neutral', mainFields: ['module', 'main'], write: false, logLevel: 'silent' })
  const cloned = [], filled = []
  const raw = {
    now: () => 0, setTimer: () => 1, clearTimer() {}, assetRead: () => null, assetMime: () => 'application/octet-stream', fetch() {}, log() {}, postMessage() {}, onMessage() {}, close() {},
    url: 'https://app.local/w.js', origin: 'https://app.local', userAgent: 'webxr-host worker',
    clone: (v) => { cloned.push(v); return structuredClone(v) },
    randomFill: (v) => { filled.push(v.byteLength); nodeFill(v) },
  }
  const ctx = vm.createContext({ __native: raw, TextEncoder, TextDecoder })
  vm.runInContext(r.outputFiles[0].text, ctx)
  const src = { a: new Map([[1, { b: new Date(5) }]]), u: new Uint8Array([1, 2]) }
  const out = vm.runInContext('(v) => structuredClone(v)', ctx)(src)
  assert.equal(cloned[0], src); assert.ok(out.a instanceof Map); assert.equal(out.a.get(1).b.getTime(), 5); assert.notEqual(out.u, src.u)
  const a = vm.runInContext('crypto.getRandomValues(new Uint8Array(12))', ctx); assert.equal(a.length, 12); assert.deepEqual(filled, [12])
  assert.match(vm.runInContext('crypto.randomUUID()', ctx), /^[0-9a-f]{8}-[0-9a-f]{4}-4/)
  assert.equal(vm.runInContext("(() => { try { crypto.getRandomValues(new Float64Array(1)) } catch (e) { return e.name } })()", ctx), 'TypeMismatchError')
  assert.equal(vm.runInContext('__native.clone', ctx), raw.clone, 'the shared modules clone through it too')
})
