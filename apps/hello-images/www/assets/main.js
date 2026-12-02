// EXIF orientation check (WP-28g): assets/exif6.jpg is stored 64x32 (red | green over blue | white) with Exif
// Orientation 6, so it shows 32x64 with blue top-left, red top-right, white bottom-left, green bottom-right, in an
// <img>, uploaded from the <img> to a WebGL texture, and through createImageBitmap(blob). The same page runs in a
// browser (open www/index.html over http) and on the host. Each check logs PASS / FAIL; the summary line is
// "hello-images: PASS n/n" or "hello-images: FAIL k of n", also in globalThis.__imagesResult (tools/bridge.mjs).
// Regenerate the picture with ../make-jpeg.mjs.
const lines = [], result = { done: false, pass: 0, fail: 0, lines }
globalThis.__imagesResult = result
const log = (ok, what) => { const l = `${ok === null ? 'INFO' : ok ? 'PASS' : 'FAIL'} ${what}`; lines.push(l); console.log(l); if (ok === true) result.pass++; else if (ok === false) result.fail++ }
const near = (p, c) => Math.abs(p[0] - c[0]) < 48 && Math.abs(p[1] - c[1]) < 48 && Math.abs(p[2] - c[2]) < 48
const C = { red: [255, 0, 0], green: [0, 255, 0], blue: [0, 0, 255], white: [255, 255, 255] }
// The four corners of a shown 32x64 picture and the colour each must be.
const CORNERS = [[4, 4, 'blue'], [28, 4, 'red'], [4, 60, 'white'], [28, 60, 'green']]
const FLIPPED = [[4, 4, 'white'], [28, 4, 'green'], [4, 60, 'blue'], [28, 60, 'red']]

function corners(name, w, h, read, want = CORNERS) {
  const sizeOk = w === 32 && h === 64
  log(sizeOk, `${name}: ${w}x${h} (want 32x64)`)
  if (!sizeOk) return
  for (const [x, y, c] of want) { const p = read(x, y); log(near(p, C[c]), `${name}: (${x},${y}) ${p.slice(0, 3).join(',')} is ${c}`) }
}
function via2d(source, w, h) {
  const cv = document.createElement('canvas'); cv.width = w; cv.height = h
  const ctx = cv.getContext('2d'); ctx.drawImage(source, 0, 0)
  const d = ctx.getImageData(0, 0, w, h).data
  return (x, y) => Array.from(d.subarray((y * w + x) * 4, (y * w + x) * 4 + 4))
}
function viaTexture(img) {
  const cv = document.createElement('canvas'); cv.width = 32; cv.height = 64
  const gl = cv.getContext('webgl2'); if (!gl) return null
  const tex = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, tex)
  gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, img)  // no UNPACK_FLIP_Y: row 0 is the top
  const fb = gl.createFramebuffer(); gl.bindFramebuffer(gl.FRAMEBUFFER, fb)
  gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0)
  if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE) return null
  const px = new Uint8Array(32 * 64 * 4); gl.readPixels(0, 0, 32, 64, gl.RGBA, gl.UNSIGNED_BYTE, px)  // texture row y at y
  gl.bindFramebuffer(gl.FRAMEBUFFER, null)
  return (x, y) => Array.from(px.subarray((y * 32 + x) * 4, (y * 32 + x) * 4 + 4))
}

async function run() {
  const url = 'assets/exif6.jpg'
  const img = await new Promise((resolve, reject) => { const i = new Image(); i.onload = () => resolve(i); i.onerror = () => reject(new Error('the <img> did not load')); i.src = url })
  corners('<img>', img.naturalWidth, img.naturalHeight, via2d(img, img.naturalWidth, img.naturalHeight))
  const tex = viaTexture(img)
  if (tex) corners('<img> -> texImage2D', 32, 64, tex)
  else log(null, '<img> -> texImage2D: no WebGL 2 here, skipped')
  const blob = await (await fetch(url)).blob()
  const bmp = await createImageBitmap(blob)
  corners('createImageBitmap(blob)', bmp.width, bmp.height, via2d(bmp, bmp.width, bmp.height))
  const flip = await createImageBitmap(blob, { imageOrientation: 'flipY' })
  corners("createImageBitmap(blob, flipY)", flip.width, flip.height, via2d(flip, flip.width, flip.height), FLIPPED)
  const resized = await createImageBitmap(blob, { resizeWidth: 16, resizeQuality: 'high' })
  log(resized.width === 16 && resized.height === 32, `createImageBitmap(blob, resizeWidth 16): ${resized.width}x${resized.height} (want 16x32)`)
  // 'none' was renamed 'from-image' in HTML; Chrome (and the host) still orient under it.
  let raw = null; try { raw = await createImageBitmap(blob, { imageOrientation: 'none' }) } catch (e) { log(null, `imageOrientation 'none' refused: ${e.name}`) }
  if (raw) log(raw.width === 32 && raw.height === 64, `createImageBitmap(blob, 'none'): ${raw.width}x${raw.height} (want 32x64, as Chrome)`)
}

run().catch(e => log(false, `threw: ${e && e.message}`)).finally(() => {
  result.done = true
  const n = result.pass + result.fail
  const summary = result.fail ? `hello-images: FAIL ${result.fail} of ${n}` : `hello-images: PASS ${result.pass}/${n}`
  lines.push(summary); console.log(summary)
  if (document.body) { const pre = document.createElement('pre'); pre.textContent = lines.join('\n'); document.body.appendChild(pre) }
})
