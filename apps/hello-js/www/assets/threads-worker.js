// WP-28b: the worker half of hello-js's threads check. A SharedArrayBuffer from the page: add into it, then block in
// Atomics.wait until the page's Atomics.notify. A WebAssembly.Module and a shared WebAssembly.Memory from the page:
// instantiate over the same memory and add into it atomically, then send the memory back (nested in an object).
onmessage = (e) => {
  const { sab, mod, mem } = e.data
  if (sab) {
    const i32 = new Int32Array(sab)
    Atomics.add(i32, 2, 5)
    postMessage({ kind: 'waiting' })
    const r = Atomics.wait(i32, 0, 0, 5000)
    postMessage({ kind: 'woke', r, value: Atomics.load(i32, 0) })
  }
  if (mod) {
    const inst = new WebAssembly.Instance(mod, { env: { mem } })
    for (let k = 0; k < 100000; k++) inst.exports.add(0, 1)
    postMessage({ kind: 'wasm-done', back: { mem, mod } })
  }
}
