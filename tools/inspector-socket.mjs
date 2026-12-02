// The host's inspector (DevTools and the /host bridge) on a device: an abstract Unix socket named
// webxr_host_<package>_devtools_remote (host/js/inspector.h), no TCP port. chrome://inspect finds it over USB by
// itself; the tools reach it through `adb forward tcp:<port> localabstract:<name>`, which this sets up.
// Which app: HOST_PACKAGE (or the pkg argument), else the one such socket on the device, else (several apps up) the
// app in front; several and none of them in front is an error.
import { execFileSync } from 'node:child_process'

export const socketName = (pkg) => `webxr_host_${pkg}_devtools_remote`

// The packages whose inspector sockets are listening now (/proc/net/unix, as chrome://inspect reads it).
export function listeningPackages(adb) {
  let text = ''; try { text = execFileSync(adb, ['shell', 'cat', '/proc/net/unix'], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] }) } catch { return [] }
  const out = []
  for (const line of text.split('\n')) { const m = /@webxr_host_(.+)_devtools_remote\s*$/.exec(line); if (m && !out.includes(m[1])) out.push(m[1]) }
  return out
}

function frontPackage(adb) {
  try {
    const t = execFileSync(adb, ['shell', 'dumpsys', 'activity', 'activities'], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'], maxBuffer: 16 << 20 })
    return /(?:mResumedActivity|topResumedActivity)[^\n]*?\s([\w.]+)\/[\w.$]+/.exec(t)?.[1] ?? null
  } catch { return null }
}

// The socket to forward to, or null when no host app is listening (it may not be up yet: callers poll).
export function pickSocket(adb, pkg = process.env.HOST_PACKAGE) {
  if (pkg) return socketName(pkg)
  const up = listeningPackages(adb)
  if (up.length <= 1) return up.length ? socketName(up[0]) : null
  // Several: the one in front. None of them in front (the headset off, the home shell up): no guess, since a guess
  // sends a bridge eval to the wrong app without a sign.
  const front = frontPackage(adb)
  if (!up.includes(front)) {
    process.stderr.write(`inspector: ${up.length} host apps listening (${up.join(', ')}) and none in front: set HOST_PACKAGE to one of them\n`)
    process.exit(2)
  }
  process.stderr.write(`inspector: ${up.length} host apps listening; using ${front}, the one in front (HOST_PACKAGE chooses)\n`)
  return socketName(front)
}

// adb forward tcp:<port> localabstract:<socket>; returns the socket name, or null if there was nothing to forward to.
export function forwardInspector(adb, port, pkg) {
  const name = pickSocket(adb, pkg); if (!name) return null
  try { execFileSync(adb, ['forward', `tcp:${port}`, `localabstract:${name}`], { stdio: 'ignore' }) } catch { return null }
  return name
}
