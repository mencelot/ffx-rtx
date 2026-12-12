# RTX Remix runtime: bugs and limits found while building ffx-rtx

Written 11 December 2026. Status: not yet reported upstream.

Runtime: RTX Remix 1.6.1, driven through the C API (`remix_c.h`) by a 64-bit host with a D3D9 device. Source read at
tag `remix-1.6.1` of NVIDIA's dxvk-remix. GPU: RTX 5080 16 GB. The evidence named below (decoded GPU dumps, crash
state records, logs, screenshots) is kept locally, outside this repository, and is available on request.

## Bug 1: a camera with zero instances makes Remix trace the previous frame's TLAS (GPU page fault)

**Confidence: confirmed.** Reproduced on demand offline, fixed by a workaround, workaround confirmed in play.

- **Symptom:** `VK_ERROR_DEVICE_LOST`; Aftermath reports `PageFault: read address translation error` inside ray tracing
  shaders (primary rays, "Integrate NEE", and the driver's own traversal function).
- **Trigger:** an API client submits a frame with a camera but no instances, after at least one populated frame.
  Our host did this for every frame of a fade to black.
- **Cause in the source:**
  - `SceneManager::prepareSceneData` runs `garbageCollection()` and then returns early when there are no instances
    ("If there are no instances, we should do nothing!"), before `mergeInstancesIntoBlas` / `buildTlas`
    (`rtx_scene_manager.cpp` ~2233).
  - `RtxContext::injectRTX` still path traces, because it only checks `getSurfaceBuffer() != nullptr`
    (`rtx_context.cpp` ~660), which stays set after the first populated frame. Every pass traces the previous TLAS.
  - That TLAS's BLASes are released 1 to 3 frames later. Once DXVK returns their memory chunk to the driver
    (`dxvk_memory.cpp`, `shouldFreeChunk`), the next ray into one is an MMU fault.
- **Visible without a crash:** 70 frames into a stretch that should be black, Remix still draws the previous scene
  (`runs\crash-20261211\stale-tlas-no-keeper-frame520.png`).
- **Repro:** `ffxhost --capture runs\capture-01350.ffxc --no-keeper --test-black 300,150` with
  `dxvk.deviceLocalMemoryChunkSizeMB = 8`: device lost about 2 s into the first black stretch. With
  `dxvk.enableAftermathResourceTracking` the log names the faulted resource as "already destroyed", and
  `rtx.enableGpuCrashState` lists that address as a BLAS last touched on the last populated frame.
- **Workaround (ours, on by default):** the host draws one black, unlit 1-unit triangle 5 km below the origin with
  every camera (`Renderer::DrawKeeper`; `--no-keeper` turns it off). Same test: 90 s, 33 black stretches, 0 faults.
  In play: the fade that crashed three times passed at 17:33 and again at 18:00 on 11 Dec; no device loss of this kind since.
- **Suggested fix upstream:** with a camera and zero instances, either build an empty TLAS or skip path tracing for
  that frame.
- **Evidence:** `runs\crash-20261211` (decoded dumps `dump-*.json`, repro logs, screenshots),
  `runs\crashes\20261211-173932` (original dumps). `tools\gpudmp.py` decodes `.nv-gpudmp` files without Nsight.

## Bug 2: a per-object BLAS is freed while a frame that uses it is still queued on the GPU

**Confidence: likely, not reproduced.** Rests on one crash record and on reading the source. The mitigation has held
since (two play sessions of about 20 minutes with 45 fades and several dialogues, then about two hours of compare
runs in one area), but there is no before/after test.

- **Symptom:** same device loss and Aftermath line as bug 1; faulting shader `volume_integrate_rayquery` (the first
  TLAS traversal of a frame, which traces the current TLAS).
- **What the crash record shows** (`rtx.enableGpuCrashState`, 17:39 on 11 Dec): Remix frame 20627 with 321 instances,
  then two frames with the keeper triangle only (one game frame with no 3D scene, when a dialogue opened), then frame
  20630 with 192 instances, then device lost. The faulted address is a per-object ("dynamic") BLAS referenced only by
  frame 20627's TLAS.
- **Cause as read from the source:**
  - `AccelManager::mergeInstancesIntoBlas` has a fast path for an unchanged scene. It only bumps `frameLastTouched`
    and does not track the dynamic BLASes in that frame's command list. The full path does
    (`rtx_accel_manager.cpp` ~929); `buildTlas` tracks only the pooled ones.
  - The BLAS is destroyed with its `BlasEntry` in `SceneManager::garbageCollection`, `rtx.numFramesToKeepBLAS`
    (default 1) frames after its last draw, on the dxvk-cs thread, which can run up to 3 frames ahead of the GPU.
  - It only faults when the freed memory is also unmapped, which needs the whole scene to vanish for a moment.
    That is why it is rare.
- **Mitigation (ours):** `rtx.numFramesToKeepBLAS = 8` in `host\rtx.conf`. No measurable cost in replays.
- **Not reproduced:** a replay with live-like mesh churn and two-frame black blips at 4K ran clean with and without
  the setting (about 50 blips each at three memory chunk sizes).
- **Suggested fix upstream:** track dynamic BLASes in the command list on the fast path as well, or tie their
  lifetime to GPU completion instead of a frame count.
- **Evidence:** `runs\crashes\20261211-173932` (dump, crash state record and its `.bin`, logs),
  `runs\crash-20261211\dump-173932.json`.

## Limits and surprises (not bugs, but they cost time)

The fuller list of how the runtime behaves when driven through the API (light units, emission of blended surfaces,
volumetrics, culling, tone mapping) is in [docs/remix-behaviour.md](docs/remix-behaviour.md).

- **Distance fog has no cap.** `composite.slangh` implements D3D9 linear / exp / exp2 fog only. A game fog with a
  maximum ("at most 39 %") cannot be expressed; we match one distance and accept the rest.
- **Distance fog does not touch the sky.** Nothing beyond `rtx.maxFogDistance` is fogged, and a dome light is never
  fogged, so far geometry can end up lighter than the sky behind it.
- **Dome light texture is read as linear.** A display-referred (sRGB) sky bake comes out about 3 times too bright
  unless it is converted first.
- **A closed emissive mesh around the camera blocks distant lights.** A sky sphere mesh made the scene dark; a dome
  light is the way to do a full sky.
- **Emissive textures are multiplied by vertex colour,** and the emission of blended emissive surfaces depends
  non-linearly on vertex rgb. Brightness matching of effects has to be done per vertex.
- **True "over" blending of translucent sheets is not available** for unordered surfaces: `kAlphaEmissive` has
  opacity 0 (additive only). Fog banks that the game blends towards a colour come out too faint on a darker background.
- **Frames with no camera at all** make Remix clear and reload its whole scene (a hitch, not a fault).
- **The welcome window** shows on every start of a new executable until "Never Show This Again" is clicked in it.

## Ours, not Remix's

- **Game crash at a movie start (18:20, 11 Dec):** a bug in our hook (stale buffer entries keyed by address), fixed.
  See the development notes.
- **Black Remix window at 1920x1080 (21:05, 11 Dec):** our host assumed a 1280x720 game picture, fixed.
  See the development notes.
- **Remix window flagged "not responding" by Windows in windowed mode:** cause not found yet; it keeps drawing.

## Checked against Remix Plus (11 Dec 2026, by reading only, nothing built or run)

Source: `RemixProjGroup/dxvk-remix` main at commit `35a9847` (30 Oct 2026); three files read.

- **Bug 1 looks still present there.** The same two pieces are in place: `SceneManager::prepareSceneData` returns early
  when `m_instanceManager.getActiveCount() == 0` ("If there are no instances, we should do nothing!",
  `rtx_scene_manager.cpp` 2983-2988), and `RtxContext` still gates ray tracing only on
  `getSceneManager().getSurfaceBuffer() != nullptr` (`rtx_context.cpp` 738). Not tested on their runtime; they may guard
  it somewhere I did not read.
  - Smallest change to try (untested, a proposal only): also require active instances at that gate, e.g.
    `if (getSceneManager().getSurfaceBuffer() != nullptr && <active instance count> > 0)`, so a camera-only frame takes
    the existing "nothing to ray trace" path instead of tracing the previous TLAS.
- **Bug 2 looks already addressed there.** NVIDIA 1.6.1 only does `m_activeDynamicBlases.push_back(...)`
  (`rtx_accel_manager.cpp` 932). Remix Plus refills that list in place and calls `retireActiveDynamicBlas(ctx, ...)` when
  a BLAS leaves it, with the comment that the BLAS is "handed to the command list's lifetime tracker when it leaves that
  list" (2212-2231, option `rtx.trackDynamicBlasOnChange`). That is the lifetime fix we suggested. Not tested.
- So for Remix Plus there is one thing to hand over as a bug (bug 1, with the repro recipe and the evidence), and bug 2
  is for NVIDIA's runtime only.
