// Workers inside workers, and Blobs and Files in worker messages. The page asks its worker (outer.js) to run each
// check against workers of its own (inner.js, inner-module.js, ticker.js); every check logs "ok" or "BAD", then the
// count and READY.
const results = []
const check = (name, ok, detail = '') => { results.push(ok); console.log(`${ok ? 'ok ' : 'BAD'} ${name}${ok ? '' : ' ' + detail}`) }
const outer = new Worker('/assets/outer.js')
const pending = new Map(); let seq = 0
outer.onmessage = (e) => { const { id, ...r } = e.data; pending.get(id)?.(r); pending.delete(id) }
outer.onerror = (e) => console.error('outer worker: ' + e.message)
const ask = (op, data, transfer = []) => new Promise((resolve) => { const id = ++seq; pending.set(id, resolve); outer.postMessage({ id, op, data }, transfer) })
const within = (p, ms) => Promise.race([p, new Promise((r) => setTimeout(() => r('timed out'), ms))])
const show = (r) => JSON.stringify(r, (k, v) => v instanceof Blob ? `[${v.constructor.name} ${v.size}]` : v)

let r = await ask('echo', 'hi')
check('a nested worker answers through its parent', r.value === 'hi!', show(r))
r = await ask('module')
check('a nested module worker imports beside its own URL', r.value === 'module 42', show(r))
r = await ask('blobUrl')
check('a nested worker from a blob: URL its parent made', r.value === 'from blob function', show(r))
r = await ask('blobs', { blob: new Blob(['hello'], { type: 'text/plain' }), file: new File([new Uint8Array([1, 2, 3])], 'three.bin', { type: 'application/x-three', lastModified: 7 }) })
const v = r.value ?? {}
check('a Blob and a File reach a nested worker as themselves', v.isBlob && v.isFile && v.text === 'hello' && v.name === 'three.bin' && v.size === 3 && v.lastModified === 7 && v.type === 'application/x-three', show(r))
check('a Blob a nested worker posts comes back to the page a Blob', v.back instanceof Blob && v.back.type === 'text/x-back' && (await v.back.text()) === 'back', show(r))
const copy = structuredClone({ f: new File(['x'], 'a.txt', { type: 'text/plain' }) }).f
check('structuredClone keeps a File', copy instanceof File && copy.name === 'a.txt' && copy.type === 'text/plain' && (await copy.text()) === 'x', show(copy))
r = await ask('transfer')
check('an ArrayBuffer transferred to a nested worker', r.value === 16 && r.left === 0, show(r))
r = await ask('error')
check('an error in a nested worker reaches its parent', /nested boom/.test(r.value ?? ''), show(r))
r = await ask('terminate')
check('terminate stops a nested worker', r.ticks > 0 && r.value === 0, show(r))
r = await ask('port')
check('a MessagePort handed to a nested worker talks to the port its worker kept', r.value === 'via port', show(r))
const ch = new MessageChannel(); const relayed = within(new Promise((res) => { ch.port1.onmessage = (e) => res(e.data) }), 2000)
r = await ask('relay', null, [ch.port2]); const got = await relayed
check("the page's MessagePort, handed on to a nested worker, reaches it", got === 'via port', show({ ...r, got }))
r = await ask('clone'); const cv = r.value ?? {}
check('structuredClone in a worker keeps Maps, Dates, typed arrays and Blobs', cv.map && cv.date && cv.bytes && cv.blob, show(r))
const pageUrl = URL.createObjectURL(new Blob(['postMessage("from the page\'s blob")'], { type: 'text/javascript' }))
r = await ask('foreignBlob', pageUrl)
check("a nested worker starts from a blob: URL the page minted", r.value === "from the page's blob", show(r))
r = await ask('terminateBusy')
check('terminate() does not wait for the jobs still queued', r.value < 150, show(r))
r = await ask('closers')
check('workers that close themselves leave the host room for more', r.value === 70, show(r))
r = await ask('fetchTerminate')
check('a worker terminated with a fetch in flight', r.value === 'survived', show(r))
r = await ask('grandchild')
check('a worker three deep', r.value === 'hi!!', show(r))
// Feature probes: terminated while the worker prelude still runs. The host logs nothing for them (no "worker N:" error).
for (let i = 0; i < 5; i++) new Worker(URL.createObjectURL(new Blob([''], { type: 'text/javascript' }))).terminate()
const passed = results.filter(Boolean).length
console.log(`${passed}/${results.length} worker checks`)
console.log('READY')
