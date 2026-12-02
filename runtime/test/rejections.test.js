import test from 'node:test'; import assert from 'node:assert/strict'
import { fakeNative } from './fake-native.js'
import { install as installCore } from '../src/dom-lite/index.js'
import { rejectionHook, EventTarget, PromiseRejectionEvent } from '../src/dom-lite/events.js'

// The page's side of host/js/engine.cpp Rejections: native calls the hook registered through __native.onRejection.
function page(extra = {}, config) {
  let hook = null, marks = []
  const g = Object.create(null); Object.assign(g, extra)
  g.__native = fakeNative({ onRejection: (h) => { hook = h }, bootMark: (m) => marks.push(m), ...(config ? { config } : {}) }); g.Promise = Promise
  installCore(g)
  return { g, hook: () => hook, marks }
}

test('unhandledrejection: listeners and onunhandledrejection see the promise and reason; preventDefault tells the host not to log', () => {
  const { g, hook } = page(); assert.equal(typeof hook(), 'function')
  const p = Promise.reject(new Error('x')); p.catch(() => {})
  const seen = []
  g.addEventListener('unhandledrejection', (e) => { seen.push(['listener', e.promise === p, e.reason.message, e.cancelable, e instanceof g.PromiseRejectionEvent]) })
  g.onunhandledrejection = (e) => { seen.push(['attr', e.type]) }
  assert.equal(hook()('unhandledrejection', p, new Error('x')), false)  // nobody prevented: the host logs it
  assert.deepEqual(seen, [['listener', true, 'x', true, true], ['attr', 'unhandledrejection']])
  g.addEventListener('unhandledrejection', (e) => e.preventDefault())
  assert.equal(hook()('unhandledrejection', p, 1), true)
})

test('rejectionhandled: not cancelable, reaches window listeners and onrejectionhandled', () => {
  const { g, hook } = page(); const p = Promise.reject(2); p.catch(() => {})
  let got = 0; g.addEventListener('rejectionhandled', (e) => { got++; assert.equal(e.cancelable, false); assert.equal(e.reason, 2); e.preventDefault() })
  g.onrejectionhandled = () => got++
  assert.equal(hook()('rejectionhandled', p, 2), false); assert.equal(got, 2)
})

test('a throwing listener does not stop the others or the hook', () => {
  const { g, hook } = page(); let after = 0
  g.addEventListener('unhandledrejection', () => { throw new Error('listener') })
  g.addEventListener('unhandledrejection', (e) => { after++; e.preventDefault() })
  assert.equal(hook()('unhandledrejection', Promise.resolve(), 0), true); assert.equal(after, 1)
})

test('rejectionHook on a plain target (the worker global)', () => {
  const t = new EventTarget(); const types = []
  t.addEventListener('unhandledrejection', (e) => types.push(e.type)); t.addEventListener('rejectionhandled', (e) => types.push(e.type))
  const h = rejectionHook((e) => t.dispatchEvent(e))
  assert.equal(h('unhandledrejection', null, 0), false); assert.equal(h('rejectionhandled', null, 0), false)
  assert.deepEqual(types, ['unhandledrejection', 'rejectionhandled'])
  assert.ok(new PromiseRejectionEvent('x', { cancelable: true }).cancelable)
})

// crossOriginIsolated is what a site's COOP/COEP headers would make it: host.json web.crossOriginIsolated, not whether
// SharedArrayBuffer exists (an engine picks its threaded build from it; a game that never asked for one has none).
test('crossOriginIsolated follows host.json web.crossOriginIsolated; the first rAF is a boot mark', () => {
  assert.equal(page({ SharedArrayBuffer }).g.crossOriginIsolated, false)
  const { g, marks } = page({ SharedArrayBuffer }, { web: { origin: 'https://app.local', crossOriginIsolated: true } })
  assert.equal(g.crossOriginIsolated, true)
  g.requestAnimationFrame(() => {}); g.__hostRunWindowFrame(1); g.requestAnimationFrame(() => {}); g.__hostRunWindowFrame(2)
  assert.deepEqual(marks, ['raf'])
})
