// The page's worker: runs each check the page asks for against workers of its own and answers with the result.
const once = (w) => new Promise((resolve, reject) => { w.onmessage = (e) => resolve(e.data); w.onerror = (e) => reject(new Error(e.message)) })
const ask = async (w, msg, transfer = []) => { const p = once(w); w.postMessage(msg, transfer); try { return await p } finally { w.terminate() } }
const sleep = (ms) => new Promise((r) => setTimeout(r, ms))
const ops = {
  echo: async (s) => ({ value: await ask(new Worker('inner.js'), { op: 'echo', data: s }) }),
  module: async () => { const w = new Worker('inner-module.js', { type: 'module' }); const v = await once(w); w.terminate(); return { value: v } },
  blobUrl: async () => { const w = new Worker(URL.createObjectURL(new Blob(['postMessage("from blob " + typeof Worker)'], { type: 'text/javascript' }))); const v = await once(w); w.terminate(); return { value: v } },
  blobs: async (d) => ({ value: await ask(new Worker('inner.js'), { op: 'blobs', data: d }) }),
  transfer: async () => { const buf = new ArrayBuffer(16); const v = await ask(new Worker('inner.js'), { op: 'size', data: buf }, [buf]); return { value: v, left: buf.byteLength } },
  error: async () => { const w = new Worker('inner.js'); const m = new Promise((r) => { w.onerror = (e) => r(e.message) }); w.postMessage({ op: 'throw' }); const v = await m; w.terminate(); return { value: v } },
  terminate: async () => {
    const w = new Worker('ticker.js'); let ticks = 0; await new Promise((r) => { w.onmessage = () => { ticks++; r() } })
    w.terminate(); const at = ticks; await sleep(100); return { ticks: at, value: ticks - at }
  },
  port: async () => {  // keep port1, hand port2 to the nested worker
    const w = new Worker('inner.js'), ch = new MessageChannel(); const p = new Promise((r) => { ch.port1.onmessage = (e) => r(e.data) })
    w.postMessage({ op: 'port' }, [ch.port2]); const v = await p; w.terminate(); return { value: v }
  },
  relay: async (d, ports) => {  // the page's port, handed on to a nested worker: this worker relays between the two
    const w = new Worker('inner.js'); w.postMessage({ op: 'port' }, [ports[0]]); await sleep(200); w.terminate(); return { value: 'handed on' }
  },
  clone: async () => {  // structuredClone in a worker is the host's: Maps, Dates, typed arrays and Blobs come back as themselves
    const c = structuredClone({ m: new Map([['k', 1]]), d: new Date(5), u: new Uint8Array([7]), b: new Blob(['blob'], { type: 'text/x-b' }) })
    return { value: { map: c.m instanceof Map && c.m.get('k') === 1, date: c.d instanceof Date && +c.d === 5, bytes: c.u instanceof Uint8Array && c.u[0] === 7, blob: c.b instanceof Blob && c.b.type === 'text/x-b' && (await c.b.text()) === 'blob' } }
  },
  foreignBlob: async (url) => {  // a blob: URL the page minted, posted here as a string (Emscripten's thread pool)
    const w = new Worker(url); const v = await once(w); w.terminate(); return { value: v }
  },
  terminateBusy: async () => {  // 20 queued jobs of 100 ms: terminate() ends the one running and runs none of the rest
    const src = URL.createObjectURL(new Blob(["onmessage = () => { postMessage('job'); const t = Date.now(); while (Date.now() - t < 100) {} }"], { type: 'text/javascript' }))
    const w = new Worker(src); const started = once(w); for (let i = 0; i < 20; i++) w.postMessage(i)
    await started; const t = performance.now(); w.terminate(); return { value: Math.round(performance.now() - t) }
  },
  closers: async () => {  // one-shot workers that close themselves: more of them than the host's limit of live workers
    const src = URL.createObjectURL(new Blob(['postMessage(1); close()'], { type: 'text/javascript' })); let n = 0
    for (let i = 0; i < 70; i++) { const w = new Worker(src); await once(w); n++ }
    return { value: n }
  },
  fetchTerminate: async () => {  // terminated with a fetch in flight: its reply must find no worker, not a freed one
    const src = URL.createObjectURL(new Blob(["fetch('https://example.invalid/slow').catch(() => {}); postMessage('started')"], { type: 'text/javascript' }))
    for (let i = 0; i < 10; i++) { const w = new Worker(src); await once(w); w.terminate() }
    await sleep(1500); return { value: 'survived' }
  },
  grandchild: async () => ({ value: await ask(new Worker('inner.js'), { op: 'nest', data: 'hi' }) }),
}
onmessage = async (e) => {
  const { id, op, data } = e.data
  let r; try { r = await ops[op](data, e.ports) } catch (err) { r = { error: String(err?.message ?? err) } }
  postMessage({ id, ...r })
}
