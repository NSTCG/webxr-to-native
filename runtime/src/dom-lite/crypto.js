// crypto.getRandomValues / crypto.randomUUID over the OS CSPRNG (__native.randomFill, host/core/random.cpp:
// arc4random_buf, getrandom, BCryptGenRandom), on the page and in workers. The WebCrypto rules: an integer typed
// array only (TypeMismatchError otherwise), at most 65536 bytes (QuotaExceededError), the same array back.
import { DOMException } from './globals.js'

// %TypedArray%.prototype[@@toStringTag]: the view's type name (undefined for a DataView or anything else), whatever realm made it.
const typeName = Object.getOwnPropertyDescriptor(Object.getPrototypeOf(Int8Array.prototype), Symbol.toStringTag).get
const INTEGER = new Set(['Int8Array', 'Uint8Array', 'Uint8ClampedArray', 'Int16Array', 'Uint16Array', 'Int32Array', 'Uint32Array', 'BigInt64Array', 'BigUint64Array'])
export const MAX_BYTES = 65536

// fill(view) writes random bytes over the whole view. Without one (a host without the native), Math.random: not
// secure, said once in the log.
export function makeCrypto(fill, log) {
  if (typeof fill !== 'function') {
    let warned = false
    fill = (v) => {
      if (!warned) { warned = true; log?.(2, 'crypto.getRandomValues: no __native.randomFill, Math.random instead (not secure)') }
      const b = new Uint8Array(v.buffer, v.byteOffset, v.byteLength); for (let i = 0; i < b.length; i++) b[i] = (Math.random() * 256) | 0
    }
  }
  function getRandomValues(array) {
    const t = ArrayBuffer.isView(array) ? typeName.call(array) : undefined
    if (!INTEGER.has(t)) throw new DOMException("Failed to execute 'getRandomValues' on 'Crypto': The provided ArrayBufferView is of type '" + (t ?? (ArrayBuffer.isView(array) ? 'DataView' : typeof array)) + "', which is not an integer array type.", 'TypeMismatchError')
    if (array.byteLength > MAX_BYTES) throw new DOMException(`Failed to execute 'getRandomValues' on 'Crypto': The ArrayBufferView's byte length (${array.byteLength}) exceeds the number of bytes of entropy available via this API (${MAX_BYTES}).`, 'QuotaExceededError')
    if (array.byteLength) fill(array)
    return array
  }
  const uuid = new Uint8Array(16), HEX = Array.from({ length: 256 }, (_, i) => i.toString(16).padStart(2, '0'))
  function randomUUID() {
    fill(uuid); uuid[6] = (uuid[6] & 0x0f) | 0x40; uuid[8] = (uuid[8] & 0x3f) | 0x80  // version 4, variant 10 (RFC 9562)
    const h = (i) => HEX[uuid[i]]
    return h(0) + h(1) + h(2) + h(3) + '-' + h(4) + h(5) + '-' + h(6) + h(7) + '-' + h(8) + h(9) + '-' + h(10) + h(11) + h(12) + h(13) + h(14) + h(15)
  }
  return { getRandomValues, randomUUID }
}

// g.crypto with the two methods; whatever else is there (a test's subtle) stays. A host without the native keeps
// a crypto the global already has (node's, in tests) rather than the Math.random fallback.
export function installCrypto(g, n) {
  const c = g.crypto ?? (g.crypto = {})
  if (typeof n.randomFill !== 'function' && typeof c.getRandomValues === 'function') return c
  const m = makeCrypto(n.randomFill, n.log)
  c.getRandomValues = m.getRandomValues; c.randomUUID = m.randomUUID
  return c
}
