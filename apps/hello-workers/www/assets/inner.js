// A nested worker (spawned by outer.js).
// A throw from a handler that is not async is an error event on the parent's Worker (an async one only rejects).
onmessage = (e) => { if (e.data.op === 'throw') throw new Error('nested boom'); handle(e) }
async function handle(e) {
  const { op, data } = e.data
  if (op === 'echo') postMessage(data + '!')
  if (op === 'blobs') {
    const { blob, file } = data
    postMessage({ isBlob: blob instanceof Blob, isFile: file instanceof File, text: await blob.text(), name: file.name, size: file.size, type: file.type, lastModified: file.lastModified, back: new Blob(['back'], { type: 'text/x-back' }) })
  }
  if (op === 'size') postMessage(data.byteLength)
  if (op === 'port') e.ports[0].postMessage('via port')
  if (op === 'nest') { const w = new Worker('inner.js'); w.onmessage = (m) => { postMessage(m.data + '!'); w.terminate() }; w.postMessage({ op: 'echo', data }) }
}
