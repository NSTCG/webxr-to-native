# runtime/src/webxr — WebXR through IWER's host mode

The WebXR implementation is IWER (Meta's Immersive Web Emulation Runtime, MIT, npm `iwer`, pinned in the root
`package.json`) in its host mode, the `iwer/host` entry (imported as `iwer/lib/host.js`, which both Node and
esbuild resolve). IWER owns the object model: `XRSystem`, `XRSession`, the render state, reference and offset
spaces, poses, views and projection matrices, input sources, gamepads, hands, layers, plane and mesh detection,
and every event. Its host contract is `node_modules/iwer/lib/host/types.d.ts` and its input contract
`node_modules/iwer/HOST-INPUT.md`. This folder is the host's side of that contract over `__native.xr`
(host/js/xr_bind.cpp; the record layouts in `record.js`).

| file | holds |
|---|---|
| `index.js` | `install(g)`: the IWER device and its `XRHostBackend`, `navigator.xr`, the frame and event wiring, the layer subclasses, `initiateRoomCapture` |
| `input.js` | the native input record → IWER's per-hand `XRHostInputState` (controllers, hands, the vision gaze) |
| `scene.js` | the native scene list and pose record → `NativePlane` / `NativeMesh` for `getPlanes` / `getMeshes` |
| `anchors.js` | anchors, persistent anchors and the `shared` reference space over native's spatial anchors: the page-facing methods on IWER's classes, and the bridge that places their spaces every frame |
| `layer-target.js` | the framebuffer behind an `XRWebGLLayer`, in place of IWER's: 4x multisampled, sRGB-correct, the host's depth texture |
| `record.js` | the FIXED frame / input / scene / anchor record layouts native writes (`F`, `I`, `S`, `A`) |
| `math.js` | mat4 helpers over typed arrays (scene poses) |

`runtime/src/early.js` puts `EventTarget`, `Event` and `DOMException` on the global before any module body
runs: IWER declares `class XRSession extends EventTarget` at module level, and dom-lite's `install()` runs only
after the whole bundle has evaluated. They are the same classes `install()` installs later.

## The frame

`__native.xr.onFrame(cb(frame, input))` (set once at install) calls, for the running session:

1. the input record into IWER's host input (`input.js`; IWER reads it at the frame's start),
   then every anchor's space and the shared space from the anchor pose record (`anchors.js`), so IWER sees this
   frame's poses,
2. while visible: `_reattachOpaque` (the projection layers' one `colorTexture` names this frame's image wherever the
   page attached it). The page's framebuffer bindings hold across frames, as in a browser: the host unbinds for its
   submit and binds them again once the next image is acquired, so the GL context's `__hostXrFrameStart()` resets
   nothing,
3. `device.runHostFrame(hostFrame)`: one object whose `views` and `localPose` are views on native's own frame
   record, rewritten in place. IWER applies the pending render state, places the reference spaces, binds an
   `XRWebGLLayer`, updates planes / meshes / input sources (firing `inputsourceschange`, `select*`,
   `squeeze*`), runs the session's rAF callbacks, then the runtime's own frame queue (`backend.runWindowFrame` →
   `g.__hostRunWindowFrame(t, true)`, also while hidden: a `<video>`'s clock) but not the page's window rAF, which
   waits until the session ends as in the Quest Browser (a page keeping both loops drew twice per frame), then the
   layer's end of frame,
4. the render state's `depthNear` / `depthFar` to `__native.xr.setDepthRange` when they changed.

Steady frames allocate nothing on the host side; IWER's host path allocates about one heap number per frame
(its changelog, measured with its own benchmark).

## The backend (`XRHostBackend`)

- `beginSwapchain`: the first layer of a session calls it. → `__native.xr.begin({ arraySize, scale, format,
  passthrough?, unpremultiplied?, scene?, srgbLayer?, preferredRate?, foveation? })`; host.json `xr.foveation`
  wins over the Quest Browser's startup features (`high/medium/low-fixed-foveation-level`, which IWER turns
  into 1, 2/3, 1/3). Calls `g.__hostSuspendFlatFrames()`: XR frames drive the window's rAF from then on.
- `endSession` (the page ended it) → `__native.xr.end()`. A native `'end'` event ends it without that call.
  Either way the session's `end` listener here calls `g.__hostResumeFlatFrames()` and forgets its state.
- `requestFrameRate`, `setFixedFoveation`, `setPassthroughVisible` → the native calls of the same purpose.
- `getOpaqueColorTexture`: ONE object per session (`g.__hostOpaqueTexture`, webgl/) whose name follows
  `frame[3]`, as a browser hands out swapchain images. `wrapTexture` → `g.__hostWrapTexture`.
- `autoGrantOfferedSession`: host.json `xr.autoEnter`, until the platform has ended a session (vision: the
  person closed the immersive space); then the page's own button is the way back. The host's `'offer'` event
  (vision's enter button) grants a held offer.
- `getPlanes` / `getMeshes`: `scene.js`, refetched when `frame[39]` (the scene generation) changes, posed from
  `__native.xr.scenePoses()` every frame. A plane the runtime cannot locate in a frame keeps its last pose.
- `invalidateDepth`: host.json `xr.invalidate` (default true). `reportError` → `__native.log` level 3.
- `anchors`: not IWER's; the `AnchorBridge` of this install, which the methods `anchors.js` defines on IWER's
  classes find through the session's backend.

## What the host narrows or adds

- `navigator.xr`: `isSessionSupported` / `requestSession` answer from the native state at the time of the call:
  `immersive-vr` when `__native.xr.supported()`, `immersive-ar` only with `caps().passthrough`, no `inline`.
  Features: `viewer`, `local`, `local-floor`, `bounded-floor`, `layers`, `hand-tracking`, the three foveation
  levels, `plane-detection` / `mesh-detection` in `immersive-ar` with `caps().scene`, `anchors` with
  `caps().anchors` and `shared` with `caps().shared` (both in either mode). A required feature
  outside that rejects with `NotSupportedError`; an optional one is dropped with a log line. A second session
  while one runs (or is held, below) rejects with `InvalidStateError`. `supportsSession` is the pre-1.0 shape.
- A request made before the runtime's session has begun (`__native.xr.state()` neither running nor visible: the
  headset off at launch, IDLE, where xrWaitFrame never runs) is held and opened on the `'state'` event that says
  it has; the host publishes those while the page is still flat (`app/host.cpp publishXrState`). Resolving earlier
  put the page on XR rAF with no frames. A session opened while the runtime is READY or SYNCHRONIZED starts
  `hidden` (a `visibilitychange` host event at `started`): those frames carry no valid views, and a page that places
  its scene from its first frame kept garbage (a game's menu stayed black). VISIBLE / FOCUSED turns it visible.
- `XRWebGLLayer` (a subclass of IWER's): the swapchain is asked for sRGB where GL has
  `EXT_sRGB_write_control`, and IWER's layer target is replaced by `layer-target.js` (4x
  `EXT_multisampled_render_to_texture`, the sRGB raw framebuffer, the host's depth texture, one viewport for one
  view). Wonderland Engine draws text with alpha-to-coverage into this framebuffer. With host.json
  `xr.clearFrame` the target clears colour (transparent black for an alpha layer), depth and stencil before each
  frame's callbacks through the host's `clearFrame` GL op (`host/gl/webgl_bind.cpp`): one queued command, no state
  read back on the JS thread. On by default, as a browser clears it: three.js never clears in a session with depth
  sensing (no background pass) and Wonderland's opaque passes never clear depth; `xr.clearFrame: false` opts out. The
  same goes for projection layers: each frame every framebuffer the opaque `colorTexture` is attached to (MSRTT
  included) is cleared, colour, depth and stencil, right after it is re-attached (`context.js _clearOpaque`).

- `XRWebGLBinding` (a subclass of IWER's `XRHostWebGLBinding`): a `'texture'` projection layer gets the host's
  depth texture as `depthStencilTexture` (vision) and, with one view, one sub-image over the whole image.
- `XRSession.prototype.initiateRoomCapture` (Meta's room setup) → `__native.xr.requestSceneCapture()`, resolved
  by the `'scenecapture'` event.
- Anchors (`anchors.js`; host/xr/xr_anchors.h). IWER has `XRAnchor` and the session's anchor sets but emulates
  what is behind them, and its host mode runs none of it, so these are defined on its classes here:
  - `XRFrame.createAnchor(pose, space)` → `__native.xr.anchorCreate(pose in the base space)`. Native answers
    later with an `'anchor'` event (operation id, then the slot, `-2` for done without one, `-1` for failed),
    sent ahead of a frame's callback; the promise resolves then, with the anchor in `frame.trackedAnchors` and
    posed. Rejects: `InvalidStateError` outside the frame or for a space that cannot be located,
    `NotSupportedError` without the feature, `OperationError` when the runtime could not make it.
  - An anchor's space hangs off the base space and is rewritten every frame from `__native.xr.anchorPoses()`
    (`record.js` `A`). A slot the runtime cannot locate in a frame is untracked for it: `getPose` answers `null`
    (a plane keeps its last pose; an anchor's pose is the whole point of it).
  - `XRAnchor.delete()` → `anchorRelease(slot)`. `requestPersistentHandle()` → `anchorPersist(slot)`; the handle
    is the anchor's UUID. `XRSession.persistentAnchors` → `anchorsPersisted()` (a frozen array, read each time).
    `restorePersistentAnchor(uuid)` → `anchorRestore`: the anchor already loaded is answered as the same object,
    a second request for one still loading rejects (`InvalidStateError`), one the room no longer has rejects
    (`OperationError`). `deletePersistentAnchor(uuid)` → `anchorErase`, and deletes the anchor it is loaded as.
  - The session's `end` rejects what is pending and calls `anchorsEnd()`: no anchor outlives its session; a saved
    one is loaded again by its handle.
- The `shared` reference space (`anchors.js`): `XRSession.requestReferenceSpace('shared')` answers an
  `XRSharedReferenceSpace` (an `XRReferenceSpace` with `UUId`) when the session enabled `shared`. On the session's
  first frame `__native.xr.sharedStart(the local-floor origin in the base space)` starts native's search. Until
  the `'shared'` event the space is placed as `local-floor` is and `UUId` is `''`; after it the space follows the
  last block of the anchor pose record and `UUId` is `sharedUuid()`. The event's argument says whether the origin
  moved (the headset joined a space): then `reset` fires on the shared spaces and the offset spaces made from
  them, before that frame's callbacks. A frame the anchor cannot be located in leaves the space where it was.
- Input: controllers are Touch (`oculus-touch-v3`, the registry's fallback profiles); the trigger and grip press
  at 0.7 and let go at 0.6, as Quest Browser's. Hands take Quest Browser's gamepad layout (IWER): 0 the index
  pinch, 4 the menu gesture. In a session without `hand-tracking` a tracked hand is still listed, as a pointer
  (`XRHostInputMode.HandPointer`, IWER 2.9): the hand profiles and gamepad, the aim ray, the palm as grip, no
  `hand`; IWER 2.8 dropped it, so such a session had no input at all with the controllers down. The vision gaze pinch reaches the page as the right hand's tracked-pointer
  controller with no grip while that hand shows nothing else (IWER's host input has no transient-pointer yet).

## IWER 2.9 (2.9.2)

2.9.0's host contract only adds optional members (`XRHostBackend` anchor, depth, hit-test-scene and content-layer
hooks, `XRHostInputMode.HandPointer`); nothing this folder used changed. What a page sees differently: `XRRay`,
the hit-test interfaces, `XRAnchor` / `XRAnchorSet` and `XRWebGLDepthInformation` are globals, and every anchor
call on a session without the `anchors` feature rejects with `NotSupportedError` (2.8 settled emulated ones).
IWER hit-tests the planes and meshes `getPlanes` / `getMeshes` return, also in a session without plane or mesh
detection, once the session has a hit-test source.

## Behaviour that changed with IWER (2026-11-10)

Pages built for a browser see a browser's behaviour in each case:
- `local-floor` is LOCAL's position and heading dropped to the floor, not the STAGE origin.
- `select` fires before `selectend`; a gamepad's `id` is `''`; a hand gamepad is `xr-standard` with 10 buttons.
- A hand without a tracked wrist is not listed.
- An inactive frame throws `InvalidStateError`.
- `detectedPlanes` and `trackedAnchors` are empty sets, not `undefined` (and `trackedAnchors` holds the session's
  anchors where the runtime has them: Anchors above).

Small differences from the WebXR IDL that are IWER's:
- `frameRate` and `XRInputSource.hand` are `undefined` rather than `null`.
- A short `fillPoses` array throws a `DOMException`, not a `TypeError`.

Tests: `runtime/test/webxr-*.test.js` against the fake `__native.xr` in `webxr-fake.test.js`. Its `tick()`
fails on anything logged at error level during the frame, so assertions inside rAF callbacks count.
