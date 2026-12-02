#!/usr/bin/env node
// Writes www/assets/exif6.jpg: a 64x32 JPEG stored with quadrants red | green over blue | white and an Exif
// Orientation of 6 ("rotate 90° clockwise to show"), so a browser shows it 32x64 with blue top-left, red top-right.
// Encoded by ffmpeg (or ImageMagick's magick) from a PPM; the APP1 Exif segment is spliced in after SOI here.
import { execFileSync } from 'node:child_process'
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'

const here = dirname(fileURLToPath(import.meta.url))
const W = 64, H = 32
const ppm = Buffer.alloc(15 + W * H * 3); ppm.write(`P6\n${W} ${H}\n255\n`)
let o = ppm.indexOf('255\n') + 4
for (let y = 0; y < H; y++) for (let x = 0; x < W; x++) {
  const r = x >= W / 2, b = y >= H / 2
  ppm[o++] = (!r && !b) || (r && b) ? 255 : 0; ppm[o++] = r ? 255 : 0; ppm[o++] = b ? 255 : 0
}
const dir = mkdtempSync(join(tmpdir(), 'hello-images-'))
writeFileSync(join(dir, 'q.ppm'), ppm.subarray(0, o))
try { execFileSync('ffmpeg', ['-loglevel', 'error', '-y', '-i', join(dir, 'q.ppm'), '-q:v', '2', join(dir, 'q.jpg')]) }
catch { execFileSync('magick', [join(dir, 'q.ppm'), '-quality', '95', join(dir, 'q.jpg')]) }
const jpg = readFileSync(join(dir, 'q.jpg')); rmSync(dir, { recursive: true, force: true })
// APP1: "Exif\0\0", little-endian TIFF, IFD0 with one entry: Orientation (0x0112), SHORT, 1, value 6.
const tiff = Buffer.from([0x49, 0x49, 42, 0, 8, 0, 0, 0, 1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 0])
const body = Buffer.concat([Buffer.from('Exif\0\0', 'latin1'), tiff])
const app1 = Buffer.concat([Buffer.from([0xFF, 0xE1, (body.length + 2) >> 8, (body.length + 2) & 255]), body])
// A camera's layout: SOI, then APP1 Exif in place of the encoder's APP0 JFIF (readers expect Exif first).
let rest = 2
if (jpg[2] === 0xFF && jpg[3] === 0xE0) rest = 4 + (jpg[4] << 8 | jpg[5])
writeFileSync(join(here, 'www/assets/exif6.jpg'), Buffer.concat([jpg.subarray(0, 2), app1, jpg.subarray(rest)]))
console.log('www/assets/exif6.jpg written')
