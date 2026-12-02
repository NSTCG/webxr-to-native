// Transform feedback with RASTERIZER_DISCARD inside an eye-buffer frame (host/gl/webgl_bind.cpp wglDrawArrays): a
// particle update run never, at the start of the frame (before any eye draw: Wonderland's skinning) or between two
// batches of eye draws (a particle system updated mid-frame). For GPU traces: globalThis.tfMode = 'none' | 'start' |
// 'mid' over the inspector bridge; the log line "tf mode <m>" marks each switch.
const canvas = document.createElement('canvas'); document.body.appendChild(canvas)
const gl = canvas.getContext('webgl2', { xrCompatible: true })
globalThis.tfMode = 'mid'
const sh = (type, src) => { const s = gl.createShader(type); gl.shaderSource(s, src); gl.compileShader(s); if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(s)); return s }
const program = (vs, fs, varyings) => {
  const p = gl.createProgram(); gl.attachShader(p, sh(gl.VERTEX_SHADER, vs)); gl.attachShader(p, sh(gl.FRAGMENT_SHADER, fs))
  if (varyings) gl.transformFeedbackVaryings(p, varyings, gl.SEPARATE_ATTRIBS)
  gl.linkProgram(p); if (!gl.getProgramParameter(p, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(p)); return p
}
// The scene: a grid of quads filling each eye, in two batches (rows), so there is eye-buffer work on both sides of the update.
const scene = program(`#version 300 es
in vec2 pos; uniform float row0; out vec3 col;
void main() { col = vec3(fract(pos * 3.7), 0.5 + 0.5 * sin(pos.x * 9.0 + row0)); gl_Position = vec4(pos, 0.5, 1.0); }`,
`#version 300 es
precision mediump float; in vec3 col; out vec4 o; void main() { o = vec4(col, 1.0); }`)
const N = 40, quad = []
for (let y = 0; y < N; y++) for (let x = 0; x < N; x++) {
  const x0 = -1 + 2 * x / N, y0 = -1 + 2 * y / N, x1 = x0 + 2 / N * 0.9, y1 = y0 + 2 / N * 0.9
  quad.push(x0, y0, x1, y0, x1, y1, x0, y0, x1, y1, x0, y1)
}
const sceneVao = gl.createVertexArray(); gl.bindVertexArray(sceneVao)
const sceneBuf = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, sceneBuf); gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(quad), gl.STATIC_DRAW)
const posLoc = gl.getAttribLocation(scene, 'pos'); gl.enableVertexAttribArray(posLoc); gl.vertexAttribPointer(posLoc, 2, gl.FLOAT, false, 0, 0)
const half = quad.length / 4  // vertices in the first half of the rows
// The particle update: P points advanced by a vertex shader into the other buffer, nothing rasterized.
const P = 20000
const update = program(`#version 300 es
in vec4 p; out vec4 q; void main() { q = vec4(fract(p.xyz + vec3(0.001, 0.002, 0.003)), p.w); }`,
`#version 300 es
precision mediump float; out vec4 o; void main() { o = vec4(1.0); }`, ['q'])
const pbuf = [gl.createBuffer(), gl.createBuffer()], pvao = [gl.createVertexArray(), gl.createVertexArray()]
const pLoc = gl.getAttribLocation(update, 'p')
for (let i = 0; i < 2; i++) {
  gl.bindVertexArray(pvao[i]); gl.bindBuffer(gl.ARRAY_BUFFER, pbuf[i]); gl.bufferData(gl.ARRAY_BUFFER, P * 16, gl.DYNAMIC_COPY)
  gl.enableVertexAttribArray(pLoc); gl.vertexAttribPointer(pLoc, 4, gl.FLOAT, false, 0, 0)
}
gl.bindVertexArray(null)
const tf = gl.createTransformFeedback(); let cur = 0
const particles = () => {
  gl.enable(gl.RASTERIZER_DISCARD); gl.useProgram(update); gl.bindVertexArray(pvao[cur])
  gl.bindTransformFeedback(gl.TRANSFORM_FEEDBACK, tf); gl.bindBufferBase(gl.TRANSFORM_FEEDBACK_BUFFER, 0, pbuf[1 - cur])
  gl.beginTransformFeedback(gl.POINTS); gl.drawArrays(gl.POINTS, 0, P); gl.endTransformFeedback()
  gl.bindBufferBase(gl.TRANSFORM_FEEDBACK_BUFFER, 0, null); gl.bindTransformFeedback(gl.TRANSFORM_FEEDBACK, null)
  gl.disable(gl.RASTERIZER_DISCARD); cur = 1 - cur
}
const session = await navigator.xr.requestSession('immersive-vr')
session.updateRenderState({ baseLayer: new XRWebGLLayer(session, gl) })
const space = await session.requestReferenceSpace('local')
let shown = null, frames = 0
session.requestAnimationFrame(function tick(t, frame) {
  session.requestAnimationFrame(tick)
  const mode = globalThis.tfMode; if (mode !== shown) { shown = mode; console.log(`tf mode ${mode}`) }
  const layer = session.renderState.baseLayer, pose = frame.getViewerPose(space); if (!pose) return
  if (mode === 'start') particles()
  gl.bindFramebuffer(gl.FRAMEBUFFER, layer.framebuffer); gl.clearColor(0, 0, 0, 1); gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT)
  gl.useProgram(scene); gl.bindVertexArray(sceneVao); gl.uniform1f(gl.getUniformLocation(scene, 'row0'), t / 500)
  for (const view of pose.views) { const vp = layer.getViewport(view); gl.viewport(vp.x, vp.y, vp.width, vp.height); gl.drawArrays(gl.TRIANGLES, 0, half) }
  if (mode === 'mid') particles()
  gl.useProgram(scene); gl.bindVertexArray(sceneVao)
  for (const view of pose.views) { const vp = layer.getViewport(view); gl.viewport(vp.x, vp.y, vp.width, vp.height); gl.drawArrays(gl.TRIANGLES, half, half) }
  if (++frames === 1) console.log('READY')
})
