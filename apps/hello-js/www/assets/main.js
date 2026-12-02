// WP-02/03 acceptance: console, errors, wasm, timers, fetch (asset + https), modules, localStorage, structuredClone;
// WP-28b: SharedArrayBuffer, Atomics and wasm threads across a worker, unhandledrejection.
console.log('hello from v8 ' + (__native.info.v8 ?? '?'))
console.log('ua=' + navigator.userAgent)
const { two } = await import('./b.js'); console.log('two=' + two)
const r = await fetch('/data.json'); const j = await r.json(); console.log('data.json ' + (j.ok && j.n === 42 ? 'ok' : 'BAD'))
const w = await WebAssembly.instantiateStreaming(fetch('/add.wasm')); console.log('wasm streaming 2+3=' + w.instance.exports.add(2, 3))
const inline = await WebAssembly.instantiate(new Uint8Array([0,97,115,109,1,0,0,0,1,7,1,96,2,127,127,1,127,3,2,1,0,7,7,1,3,97,100,100,0,0,10,9,1,7,0,32,0,32,1,106,11])); console.log('wasm 2+3=' + inline.instance.exports.add(2, 3))
const boots = (parseInt(localStorage.getItem('boots') ?? '0', 10) + 1); localStorage.setItem('boots', String(boots)); console.log('boots=' + boots)
console.log('clone ' + JSON.stringify(structuredClone({ a: [1, 2], d: new Date(0) })))
let frames = 0; const t0 = performance.now(); const raf = (t) => { if (++frames < 30) requestAnimationFrame(raf); else console.log(`raf 30 frames in ${(t - t0).toFixed(0)} ms`) }; requestAnimationFrame(raf)
setTimeout(() => { console.log('timer fired'); fetch('https://example.com/').then(res => console.log('example.com ' + res.status), e => console.warn('example.com failed: ' + e.message)) }, 100)
setTimeout(() => { throw new Error('on purpose') }, 200)
Promise.reject(new Error('rejected on purpose'))
addEventListener('unhandledrejection', (e) => console.log('unhandledrejection: ' + e.reason?.message + (e.reason?.message === 'rejected on purpose' ? ' ok' : ' BAD')), { once: true })
// WP-28b: SharedArrayBuffer + Atomics across a worker (wait in the worker, notify from the page), Atomics.wait refused
// on the page, and a wasm threads module: a WebAssembly.Module and a shared WebAssembly.Memory posted to the worker,
// both sides adding into the same memory with i32.atomic.rmw.add. The hand-assembled module:
// (module (import "env" "mem" (memory 1 1 shared)) (func (export "add") (param i32 i32) (result i32) local.get 0 local.get 1 i32.atomic.rmw.add))
const WASM_THREADS = new Uint8Array([0,97,115,109,1,0,0,0, 1,7,1,96,2,127,127,1,127, 2,13,1,3,101,110,118,3,109,101,109,2,3,1,1, 3,2,1,0, 7,7,1,3,97,100,100,0,0, 10,12,1,10,0,32,0,32,1,254,30,2,0,11])
const threads = (async () => {
  if (typeof SharedArrayBuffer !== 'function') { console.warn('threads: no SharedArrayBuffer (BAD)'); return }
  const sab = new SharedArrayBuffer(16), i32 = new Int32Array(sab)
  let pageWait; try { Atomics.wait(i32, 3, 0, 0); pageWait = 'BAD (it returned)' } catch (e) { pageWait = 'ok' }
  console.log(`threads: crossOriginIsolated=${crossOriginIsolated}, Atomics.wait on the page throws ${pageWait}`)
  const w = new Worker('/assets/threads-worker.js')
  const next = (kind) => new Promise((resolve) => { const f = (e) => { if (e.data?.kind === kind) { w.removeEventListener('message', f); resolve(e.data) } }; w.addEventListener('message', f) })
  const waiting = next('waiting'); w.postMessage({ sab }); await waiting
  await new Promise((r) => setTimeout(r, 50))
  const woke = next('woke'); Atomics.store(i32, 0, 1); const notified = Atomics.notify(i32, 0); const r = await woke
  console.log(`threads: sab worker wait=${r.r} notified=${notified} value=${r.value} add=${i32[2]} ${r.r === 'ok' && r.value === 1 && i32[2] === 5 ? 'ok' : 'BAD'}`)
  const mod = new WebAssembly.Module(WASM_THREADS), mem = new WebAssembly.Memory({ initial: 1, maximum: 1, shared: true })
  const done = next('wasm-done'); w.postMessage({ mod, mem })
  const inst = new WebAssembly.Instance(mod, { env: { mem } }); for (let k = 0; k < 100000; k++) inst.exports.add(0, 1)
  const back = (await done).back, sum = new Int32Array(mem.buffer)[0]
  const same = back.mem instanceof WebAssembly.Memory && back.mem.buffer instanceof SharedArrayBuffer && new Int32Array(back.mem.buffer)[0] === sum && back.mod instanceof WebAssembly.Module
  console.log(`threads: wasm sum=${sum} memory back=${same} ${sum === 200000 && same ? 'ok' : 'BAD'}`)
  w.terminate()
})().catch((e) => console.error('threads: BAD ' + (e?.stack ?? e)))
Promise.all([threads, new Promise((r) => setTimeout(r, 500))]).then(() => console.log('READY'))
