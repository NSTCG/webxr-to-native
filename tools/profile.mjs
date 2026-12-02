#!/usr/bin/env node
// profile.mjs <seconds> [out.cpuprofile] [--top N] [--eval '<expr>']: a CPU profile of the host's main isolate
// over the inspector (CDP Profiler.*), summarised as self time per function and per file. Same port/forward
// rules as bridge.mjs (HOST_LOCAL=1 for a host on this machine, HOST_PORT, HOST_PACKAGE). --eval runs an
// expression through the bridge first (a game's own debug hook) and waits 3 s before sampling.
import { spawnSync } from 'node:child_process'
import { writeFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { forwardInspector } from './inspector-socket.mjs'

const args = process.argv.slice(2)
const opt = (f, d) => { const i = args.indexOf(f); return i >= 0 ? args[i + 1] : d }
const pos = args.filter((a, i) => !a.startsWith('--') && (i === 0 || !args[i - 1].startsWith('--')))
const seconds = Number(pos[0] ?? 10), out = pos[1], top = Number(opt('--top', 30))
const port = +(process.env.HOST_PORT ?? 9229)
const adb = process.env.ADB ?? join(dirname(fileURLToPath(import.meta.url)), 'sdk/android/platform-tools/adb')
if (!process.env.HOST_LOCAL) forwardInspector(adb, port)

// One CDP session over Node's WebSocket: send(method, params) → result.
function cdp(path) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(`ws://127.0.0.1:${port}${path}`); let id = 0; const pending = new Map()
    ws.onerror = () => reject(new Error(`cannot reach the inspector on 127.0.0.1:${port}`))
    ws.onopen = () => resolve({ send: (method, params = {}) => new Promise((res, rej) => { const n = ++id; pending.set(n, { res, rej }); ws.send(JSON.stringify({ id: n, method, params })) }), close: () => ws.close() })
    ws.onmessage = (e) => {
      let m; try { m = JSON.parse(e.data) } catch { return }
      if (m.id && pending.has(m.id)) { const p = pending.get(m.id); pending.delete(m.id); m.error ? p.rej(new Error(JSON.stringify(m.error))) : p.res(m.result) }
    }
  })
}

const sleep = (ms) => new Promise(r => setTimeout(r, ms))
const bridge = (cmd, ...rest) => spawnSync(process.execPath, [join(dirname(fileURLToPath(import.meta.url)), 'bridge.mjs'), cmd, ...rest], { encoding: 'utf8', env: process.env }).stdout

const evalExpr = opt('--eval')
if (evalExpr) { process.stderr.write(bridge('eval', evalExpr)); await sleep(3000) }
const s = await cdp('/devtools/page/1')
await s.send('Profiler.enable')
await s.send('Profiler.setSamplingInterval', { interval: 200 })
await s.send('Profiler.start')
const statsBefore = bridge('stats')
await sleep(seconds * 1000)
const statsAfter = bridge('stats')
const { profile } = await s.send('Profiler.stop')
s.close()
if (out) writeFileSync(out, JSON.stringify(profile))

// Self time per node from the sample stream (timeDeltas are µs between consecutive samples).
const byId = new Map(profile.nodes.map(n => [n.id, n]))
const self = new Map()
let total = 0
for (let i = 0; i < profile.samples.length; i++) { const dt = profile.timeDeltas[i] || 0; total += dt; self.set(profile.samples[i], (self.get(profile.samples[i]) || 0) + dt) }
const fnKey = (n) => { const f = n.callFrame; const file = (f.url || '').split('/').pop(); return `${f.functionName || '(anonymous)'} ${file}${f.lineNumber >= 0 ? ':' + (f.lineNumber + 1) : ''}` }
const byFn = new Map(), byFile = new Map()
for (const [id, t] of self) { const n = byId.get(id); const k = fnKey(n); byFn.set(k, (byFn.get(k) || 0) + t); const file = (n.callFrame.url || '').split('/').pop() || `(${n.callFrame.functionName})`; byFile.set(file, (byFile.get(file) || 0) + t) }
const ms = (t) => (t / 1000).toFixed(1).padStart(8)
const pct = (t) => (100 * t / total).toFixed(1).padStart(5) + '%'
const js = (() => { try { return { before: JSON.parse(statsBefore), after: JSON.parse(statsAfter) } } catch { return null } })()
console.log(`profile: ${(total / 1e6).toFixed(1)} s sampled, ${profile.samples.length} samples` + (js ? `, jsMs ${js.before.jsMs} → ${js.after.jsMs}, fps ${js.after.fps}` : ''))
console.log('\nself time by file:')
for (const [k, t] of [...byFile].sort((a, b) => b[1] - a[1]).slice(0, 15)) console.log(`${ms(t)} ms ${pct(t)}  ${k}`)
console.log(`\nself time by function (top ${top}):`)
for (const [k, t] of [...byFn].sort((a, b) => b[1] - a[1]).slice(0, top)) console.log(`${ms(t)} ms ${pct(t)}  ${k}`)
