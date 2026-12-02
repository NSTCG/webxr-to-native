#!/usr/bin/env node
// bridge.mjs eval [--timeout ms] '<expr>' | stats | shot <out.png> [--eye left|right] | tail [n] | forward
// Talks to the host's /host WebSocket endpoint (beside the inspector) over Node's WebSocket. On a device that is
// the app's abstract inspector socket through `adb forward tcp:<HOST_PORT, default 9229> localabstract:...`
// (tools/inspector-socket.mjs; HOST_PACKAGE picks the app when several are up). HOST_LOCAL=1: a host on this
// machine (mac, win, linux, the iOS simulator) on TCP loopback: no adb forward, which would take the port.
// eval of a promise waits until it settles, up to --timeout (default 30000 ms, the host's default too).
import { writeFileSync, existsSync } from 'node:fs'
import { join, dirname } from 'node:path'
import { fileURLToPath } from 'node:url'
import { forwardInspector } from './inspector-socket.mjs'
const root = join(dirname(fileURLToPath(import.meta.url)), '..')
const adb = existsSync(join(root, 'tools/sdk/android/platform-tools/adb')) ? join(root, 'tools/sdk/android/platform-tools/adb') : 'adb'
const port = +(process.env.HOST_PORT ?? 9229)
const [cmd, ...rest] = process.argv.slice(2)
const forwarded = process.env.HOST_LOCAL ? null : forwardInspector(adb, port)

// One request, one reply (matched by id): {result} or {error}, or the method's own object.
function rpc(method, params, waitMs = 30000) {
  return new Promise((resolve, reject) => {
    const id = Math.floor(Math.random() * 1e9), ws = new WebSocket(`ws://127.0.0.1:${port}/host`)
    const timer = setTimeout(() => { ws.close(); reject(new Error(`no reply in ${waitMs} ms`)) }, waitMs)
    ws.onopen = () => ws.send(JSON.stringify({ id, method, params }))
    ws.onerror = () => { clearTimeout(timer); reject(new Error(`cannot reach the host on 127.0.0.1:${port}` + (process.env.HOST_LOCAL ? '' : forwarded ? ` (forwarded to @${forwarded})` : ' (no host app listening on the device)'))) }
    ws.onmessage = (e) => {
      let r; try { r = JSON.parse(e.data) } catch { r = e.data }
      if (r && typeof r === 'object' && 'id' in r) { if (r.id !== id) return; delete r.id }
      clearTimeout(timer); ws.close(); resolve(r)
    }
  })
}
const out = (r) => console.log(typeof r === 'string' ? r : JSON.stringify(r, null, 2))
switch (cmd) {
  case 'eval': {
    let timeoutMs = 30000; if (rest[0] === '--timeout') { timeoutMs = +rest[1]; rest.splice(0, 2) }
    out(await rpc('eval', { expression: rest.join(' '), timeoutMs }, timeoutMs + 5000)); break
  }
  case 'stats': out(await rpc('stats', {})); break
  case 'shot': { const eye = rest.includes('--eye') ? rest[rest.indexOf('--eye') + 1] : 'left'; const r = await rpc('shot', { eye }); if (r.png) { writeFileSync(rest[0], Buffer.from(r.png, 'base64')); console.log(`${rest[0]} ${r.width}x${r.height}`) } else out(r); break }
  case 'tail': out(await rpc('tail', { n: +rest[0] || 100 })); break
  case 'forward': console.log(forwarded ? `forwarded tcp:${port} -> localabstract:${forwarded}` : process.env.HOST_LOCAL ? 'HOST_LOCAL: nothing to forward' : 'no host app listening on the device'); break
  default: console.log('usage: bridge.mjs eval [--timeout ms] <expr> | stats | shot <out.png> [--eye left|right] | tail [n] | forward')
}
