# WebGPU-over-WebGL2 facade (`runtime/src/webgpu`)

WebXR pages written against WebGPU normally fail on the native hosts: the runtime binds
WebGL 2 straight to the device GL driver and has no WebGPU implementation. This module
adds a **WebGPU-shaped facade on top of the runtime's WebGL 2 surface**, so a
WebGPU-style renderer (render pipelines, bind groups, render passes, textures incl.
3D/depth, buffers, queue writes, a `canvas.getContext('webgpu')` context) runs unmodified
on Quest and the desktop hosts.

## Status: infrastructure PR

- `createGPU(canvas, opts)` returns `{ gl, device, Q, ctx, FMT, TU, BU, SS, BACK_VIEW,
  depthFetchOK, floatFetchOK, stats, debugSplit }`. `device` implements the WebGPU
  slice the Abyssal Garden port needed (see `webgl-port/PORTING.md` in the companion
  port): pipelines with pipeline constants -> `#define`s, bind group layouts with
  explicit `pairing`/`names` maps (WebGL2 has no sampler objects), render passes with
  load/store ops, multi-attachment passes, depth-copy shadow fragments, per-pass FBOs.
- `install(g, config)` publishes `g.__nativeWebGPU` and, with `host.json`
  `web.webgpu: true`, a `navigator.gpu` shim (adapter/device/`getPreferredCanvasFormat`)
  whose device binds to the first canvas that calls `getContext('webgpu')`.
- Shader modules accept GLSL directly (`desc.code` or `desc.glsl = {vert, frag}`), or
  WGSL routed through a compiler hook: `g.__nativeWebGPU.registerCompiler((wgsl,
  stage, entry) => glslSource)`. **A tint-WASM WGSL compiler is the intended production
  backend and is the follow-up work item**; until it lands, WGSL-only pages need the
  hook (the companion port ships hand-translated GLSL for its own shaders).

## Verified

- The Abyssal Garden WebGL 2 port (companion work) runs this facade end-to-end: every
  scene/leaf/anim/actor/post/UI pipeline compiles, all passes execute, UBOs and sampler
  uniforms bind correctly (traced), and the scene renders.
- Capability probes (`depthFetchOK`, `floatFetchOK`) detect backends where float/depth
  texture fetches return zero (observed on ANGLE-D3D11) and degrade gracefully:
  shadows fall back to always-lit (`NO_SHADOW_SAMPLE`), scene-depth bindings swap to a
  dummy far view. On Quest's native GLES both probes pass and full effects stay on.

## Known limitations (v1)

- No multiview / projection layers in XR; each eye renders to an offscreen target and
  is blitted into the `XRWebGLLayer` framebuffer (see the companion port's XR path).
- No compute shaders: pages needing them must provide a CPU fallback (the companion
  port precomputes its density field offline instead).
- No WGSL compiler bundled yet (hook only).
- Multisampled textures unsupported (`AA` forced to 1; XR gets MSAA from the layer).