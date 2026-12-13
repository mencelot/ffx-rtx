# How FINAL FANTASY X HD Remaster renders

What was learnt about the game itself, from static analysis of its files and from captured frames. Everything here
is about the Steam release of FFX (not FFX-2). Shader programs are named by the first eight hex digits of the
FNV-1a 64 hash of their bytecode, the hash the hook logs and the host matches on.

Related: [architecture.md](architecture.md) for how the project uses this, [look.md](look.md) for what the host does
with it, [troubleshooting.md](troubleshooting.md) for symptoms.

## Executable and engine

- `FFX.exe` is 32-bit, large-address-aware, Direct3D 11 only (imports `d3d11.dll`, no `dxgi.dll` or `d3d9.dll`).
  Engine: Sony PhyreEngine. It also loads `dinput8.dll`, `xinput9_1_0.dll`, FMOD and a Flash-based UI library.
- It creates a probe device with `D3D11CreateDevice`, then the real one with `D3D11CreateDeviceAndSwapChain`
  (feature level 11.0, one back buffer, discard). No deferred contexts.
- The game runs at 30 frames per second.
- The immediate context has a per-object vtable, and the runtime rewrites 19 of its slots (the draw, copy, clear
  and update calls) as a group several times a frame. A plain vtable patch sees no draws. The hook gives every one
  of the 112 slots a thunk that re-asserts all hooks after the original call returns
  (`tools/gen_ctx_thunks.py` generates `src/hook/ctx_thunks.inc`).
- Main-pass vertex and index buffers are immutable and created with their data; textures come with initial data.
  So resources can be copied at creation, with no GPU readback. The exception is cloth (below).
- Resource addresses are reused. Any table keyed by a resource pointer must drop the entry when the resource is
  released, or a later texture inherits a dead buffer's state (this crashed the game at a movie start once).
- With no input, a cold start plays: publisher logo, auto-save notice, logo, credits on black, then the real-time
  intro (weapons on the hill, the campfire), then the title menu, which loops back to the intro when left alone.
- Settings are in `Documents\SQUARE ENIX\FINAL FANTASY X&X-2 HD Remaster\GameSetting.ini`. `Resolution` is `W*H`;
  `ScreenMode` is `SM_WINDOW`, `SM_BORDERLESS` or `SM_FULLSCREEN`; `Quality=VQ_HIGH`. The game rewrites every key on
  first run.
- `FFX.exe` starts without the launcher when `steam_appid.txt` (359870) is in the game folder and Steam is running.
  When the game exits by itself it starts its launcher; the project's launcher script closes it.
- Default keyboard: arrows move, `C` confirm, `X` cancel, `B` Start (skips the intro), `Esc` the PC menu. Enter is
  not bound.

## Archive

`data/FFX_Data.vbf` (20.7 GB, 71,979 files), read by `tools/vbf.py`:

```
'SRYK'  u32 header_len  u64 file_count
md5[file_count][16]
entry[file_count] { u32 block_index; u32 ?; u64 size; u64 offset; u64 name_offset }
u32 name_table_len (counts its own 4 bytes); names, NUL terminated
u16 block_sizes[]   64 KiB blocks: 0 = 65536 raw, equal to the expected size = raw, otherwise zlib
```

- The remaster's assets are under `ffx_data/gamedata/ps3data/`: 44,394 `.dds.phyre` textures, 1,314 `.dae.phyre`
  models, 793 Direct3D 11 shader files in `shaders/d3d11/`, 99 webm movies.
- The original PlayStation 2 data (maps, events, battles) is under `ffx_ps2/`.
- Maps are real 3D meshes. About 300 maps in 43 areas; characters in `chr/{pc,npc,mon,sum,wep,obj}`.

## Texture files

A `.dds.phyre` file is a PhyreEngine cluster (`RYHP`): class table, asset name, mip count and size, then
`PTexture2D\0<format>\0`, 38 bytes, then the pixel data of all mips, largest first, to the end of the file.
Formats in the archive: DXT5 29,451, DXT1 13,404, ARGB8 785, DXT3 335, L8 1.

The host caches textures by a content hash: FNV-1a 64 over the pixel data of all mips, started at
`DXGI format x 31 + width`. That hash can be computed from the file alone (`tools/tex_index.py`), so a texture seen
in the game can be traced to its file, and material maps can be made for textures the game has not shown yet.
The archive holds 25,017 distinct textures; 15,822 of them can be on scenery or characters.

## Shaders

- 793 files under 110 names, 12,607 programs, all Shader Model 4.0. Distinct by bytecode: 2,024 pixel and 491
  vertex programs. A further 79 programs are compiled into `FFX.exe` (the HD menu renderer).
- File counts: `phyredefaultlitshader` 337 (scenery), `phyrechrlitshader` 220 (characters), `phyrewatershader` 74,
  `phyreuvanimationshader` 28, `phyreiceshader` 16, `phyreprerenderedshader` 10, and 66 `vfx*` effect names.
- **The render state is in the files.** Every pass carries a full rasterizer, depth-stencil and blend description,
  so blend, depth write and cull are known per shader without running the game. In 23 captures (6,625 draws) every
  draw used a blend one of its file passes has.
- `tools/shader_table.py` reads all of this offline (about 13 seconds) and writes a table of every program:
  family, state, textures, constants and, for effects, the colour formula. Look a hash up there before translating
  a shader. The output is not in the repository; generate it locally.
- `tools/shader_find.py <hash>` finds a hooked program in the archive and disassembles it.

### Constants

Every engine shader reads one `$Globals` constant buffer at slot b0.

| What | Offset |
|---|---|
| `scene` block | 48 (always) |
| `scene.EyePosition` | 48 |
| `scene.View`, `Projection`, `ViewProjection` | 64, 128, 192 |
| `scene.ViewInverse` | 320 |
| `scene.FogColor`, `FogNear`, `FogFar`, `FogCurve`, `FogLimit` | 432, 444, 448, 452, 456 |
| `scene.GlobalTime` | 460 |
| Scenery: `World`, `WorldView`, `WorldViewProjection` | 480, 544, 672 |
| Characters: `World`, `WorldViewProjection`, `BoneTransforms` | 640, 832, 1344 |
| Characters with cloth: `ClothWorld` | 6656 |

- The camera is exact and per draw: read `View` and `Projection` from the `scene` block.
- Matrices are column-vector (`out = M v`, translation in elements 3, 7, 11). The projection is right-handed,
  looks down -Z, and is often infinite-far.
- Effect shaders (`vfx*`) have small buffers with only a `WorldViewProjection`, at varying offsets, and no `scene`
  block. `recon/shader_layouts.txt` and `recon/vs_cbuffer_usage.txt` list the layouts.
- The constant buffer a draw binds can be longer than the shader's own, so the buffer size does not tell which
  layout a shader variant uses. Match on the program hash.

### Vertex data

Every vertex attribute is its own stream: POSITION and NORMAL float3, COLOR float4, TEXCOORD float2, BLENDINDICES
four bytes, BLENDWEIGHTS float4. Character texture coordinates sit in stream slot 4; layouts use up to slot 7.

Scale: one unit is about 10 cm.

## Scenery

`phyredefaultlitshader` is **unlit** in the shader:

```
x   = texture * MaterialColour * COLOR0 * clrScaleFactor        (then fog)
out = 2.1 * min(x, 0.4) + 1.08 * clamp(x, 0.4, 0.58) - 0.47     (about 2.1 x - 0.04)
```

- `COLOR0` is the map's lighting, painted into the vertices on the PlayStation 2 scale (0.5 means 1.0). The
  doubling lives in the tone curve. The small negative offset crushes dark texels, which is why the game's rock
  looks crisp.
- The painted light is painting, not a light: a single directional light plus ambient explains only about a fifth
  of the vertex colours' variance. The rest is occlusion, dirt and hand-painted detail.
- Two variants differ only in sampling the per-frame character shadow map (a 4096x4096 target).
- The game culls: rasterizer cull mode FRONT with `FrontCounterClockwise = 0` on most scene draws. Cameras are
  routinely placed behind walls and look through their culled side.
- Painted shade sheets (blended scenery quads with dark vertex colours) lie on some ground, for example on Besaid
  beach.

### Fog

Per pixel, in the material shaders:

```
f = min(FogLimit, saturate((|viewZ| - FogNear) / (FogFar - FogNear + 0.01)) ^ FogCurve)
c = c + (FogColor - c) * f
```

The fog has a ceiling (`FogLimit`, for example 0.39 in the Submerged Ruins, 0.25 in the intro). The sky is fogged at
that ceiling.

## Characters

`phyrechrlitshader`, GPU skinned with four weights. `BoneTransforms` holds 64 bytes per bone (three rows used), at
most 80 to 90 bones per draw. Vertices are skinned to world space, then multiplied by `scene.ViewProjection`.

The character light is computed in the pixel shader from constants, the same set for every character draw of a
frame, and it changes per shot:

```
colour = texture * COLOR * MaterialColour * L * max(TEXCOORD4, 1)      (then fog and a grey-scale mix)
L      = GlobalAmbient + CharacterAmbient + ShadeColor * ShadeCoeff
         + sum over 3 lights of colour_i * (0.5 * dot(n, dir_i) + 0.5)^2
```

- Three directional lights with a squared half-Lambert term, plus ambient. No doubling.
- Constant layouts: lights at registers 415 to 420 and `MaterialColour` at 404 in most variants; all seven
  registers later in a second group. `AlphaThreshold` is in the w of the third light's colour, except in the
  variants with six animated face layers. The host keeps the lists of program hashes.
- `MaterialColour` scales the result per scene (0.75 in the Submerged Ruins, 1 in the intro).
- **Cloth:** vertex shader variants with a `COLOR1` input blend the skinned position towards `ClothWorld * COLOR1`.
  `COLOR1` comes from two 12 MB dynamic buffers that are mapped with discard several times per frame, always from
  offset 0. Each draw needs the buffer contents as they were when it was issued; taking the frame's last contents
  throws vertices hundreds of thousands of units away.
- **Hair** is layered cards, alpha tested and often also blended, drawn with back-face culling. Seen from behind, a
  card's normal points away from the lights; the game never shows that side.
- Blob shadows (`chreasyshadow`, `chry0shadow`) are fake shadows and are not needed under path tracing.
- The character lights are not the sun. Their directions suit faces, change per character and shot, and often come
  from the side opposite to the map's painted light.

## Sky

The sky has no shader of its own; it is recognised by shader hash and size. Two forms exist.

| Form | Programs | Formula |
|---|---|---|
| UV-animation sky | `f4ee4b33`; `e36e365d` (with scene fog); `4fa82b53` (fog amount per vertex, alpha blended); `d6287b64` (`e36e365d` with an alpha test on `tex.a < k66.w`: the opaque dome and horizon ring of Besaid village) | `x = saturate(tex * k63 * COLOR * (k65 + 1) * k53)`, `y = min(0.3 x + x^0.588, 1)`, `out = 0.5 - 0.5 cos(pi y)` |
| Lit-shader sky | `a879989d` (the scenery shader); `5486d56f` (per-vertex fog); `245ba233` (with emissiveness) | the scenery formula above |

- The vertex colour carries the sky gradient; the texture alone is far too bright.
- A sky can be one dome, an upper and a lower shell, or **several parts** (Besaid: four opaque quarter domes). The
  game does not draw the parts that are out of view.
- Some skies are a dome covering only low elevations plus blended haze sheets above it. Some scenes have only an
  alpha-blended dome (the Salvage Ship deck at night, Besaid valley), sometimes together with an opaque one for the
  first seconds after a load.
- A backdrop can be a closed shell around the camera that is smaller than a sky dome (the underwater battle off
  Besaid).
- A large flat disc below the horizon (a sea bed) is ground, not sky.
- The game often draws a blended copy of the sky texture over the dome as a cloud layer.

## Water

`phyrewatershader`, 21 pixel programs. The surface is one large flat sheet.

- Refracting variant (`cc6ee6bb`): samples the rendered frame, two ripple normal maps, UV sets scrolled by
  constants times `GlobalTime`.
- Non-refracting variant (`40984f90`, the intro's sea): two base textures, two ripple normal maps, a cube map.
- Normal in tangent space is `normalize(n1 + n2 - 1)`; the two maps scroll in different directions.
- 17 of the 21 programs have ripple normal maps. Two have only base textures; one has no textures.

## Effects

Effect vertex shaders pass `2 * COLOR0`. The two most common pixel programs:

```
additive (dcd859b2, ONE/ONE):                 a = tex.a * c.a;  rgb = min(tex.rgb * c.rgb, 1) * a
default  (a7f564f9, ONE/INV_SRC_ALPHA):       rgb = min(tex * c, 1) * a       (premultiplied)
additive (b08d6ba0, SRC_ALPHA/ONE):           a = tex.a * c.a;  rgb = tex.rgb * c.rgb (no clamp); the blend multiplies by a
default  (a377bbac, SRC_ALPHA/INV_SRC_ALPHA): the same, straight alpha
```

- b08d6ba0 has a soft-particle fade (depth buffer in t0) and a near fade (cb0[2].w, cb0[3].x); in the Besaid
  bonfire capture both are off (the constants are zero). A fire is a few hundred additive draws: flame sheets
  (16 frames of a 512 x 256 texture), white smoke sheets with faint alpha, glow rings, and one large glow quad.
- The game adds in display space into an 8-bit target. Stacked sprites clip: the intro's sunset glow is ten stacked
  red-orange sprites that sum to (3.2, 1.45, 0.03) and clip to yellow. A faint layer over a dim background is worth
  far more light than its value alone suggests.
- Idle emitters issue draws with zero indices.
- Program hashes are shared between names, and one name can be stored with several blends. Match on hash and blend.
- Of the 70 effect names, the host draws 7 families plus a few added by hash. About 50 need their own work:
  untextured additive, premultiplied forms with their own formula, palette lookups, colour-space effects, darkening
  (`ZERO/INV_SRC_ALPHA`) and subtracting (`REV_SUBTRACT`) sheets, one that reads the rendered frame, and opaque
  ones. The archive ships the engine's own list, `shaders/vfxshader_fx.txt`.
- Searchlight beams are long thin additive cones with a short brighter core each. Fog banks are blended billboards
  whose alpha varies over time.
- Lightning in the Submerged Ruins is not a bolt. It is three shallow cones of 80 triangles each, about 2000 units
  wide, 480 above the camera, drawn additive with `dcd859b2`: a cloud texture (in slot t1; t0 is the depth buffer)
  times a vertex colour that goes from near white at the hub through violet to black at the rim. Alpha is one
  value per cone and carries the flash (0.28, 0.37, 0.47 in one captured frame). The glow pass adds to it.
- Some effects are drawn on a plane fixed to the camera (the intro logo, the credits). Their
  `WorldViewProjection` is a parallel projection. They belong to the 2D layer, not the world.

## 2D: menus, text, movies

- The HD menus are not PhyreEngine shaders. They are programs inside `FFX.exe`, drawn **onto the back buffer after
  the final blit**, with their own depth-stencil buffer used for clipping.
- Text with a shadow is drawn in white into an offscreen target, blurred, then composited onto the back buffer by
  non-indexed full-screen draws that carry the colour.
- Some rooms are painted pictures with 3D characters in front (the Besaid tents). The picture is a few
  `phyreprerenderedshader` quads with an orthographic WorldViewProjection whose depth row is zero: drawn alpha blended,
  with depth write, at the far depth, after the character shadow pass and before the characters. The boot logo and the
  title screen use the same shader and state but are the first draws of a frame with no 3D pass. Measured on all 63
  captures of 13 December (3 rooms, 4 logo and title frames). A character's shadow on the painted floor is a separate
  blended quad (VS 1ec19048, PS b8ba5b3e) that samples the shadow map; it stays in the 2D layer. Not checked live.
  The first quad or two are the whole room, opaque (BC1). The others are rectangles cut from the same picture for the
  pieces that stand in front (looms, a chest, a bed mat), BC3 with 20 to 58 percent of their texels clear (alpha under
  8) and 1 to 5 percent in between. What the clear texels hold varies: black in the weaving tent, a near copy of the
  room in Wakka's tent. Measured on two rooms.
- The title screen is a prerendered 2048x2048 quad (`phyreprerenderedshader`) with logo and menu text baked in. Its
  shimmering band is one 2D sprite whose texture changes every frame.
- The alpha channel of the game's frame is not coverage. Post passes write a constant, and glyph quads overwrite
  each other.
- Movies are decoded on the CPU and copied into mapped textures.
- The Steam overlay draws into the same device and shows up in captures as its own small programs.

## Frame structure

1. Character shadow map into a 4096x4096 target.
2. The main pass into a colour target of the window size with a D24S8 depth buffer. 160 to 420 draws and up to
   170,000 triangles in the intro; over 800 instances indoors.
3. Post chain at reduced sizes: ambient occlusion (HDAO), glow (only above a threshold: lightning, bright effects),
   unsharp mask, anti-aliasing, brightness. No overall lift comes from post.
4. Final blit to the back buffer, then the HD menus and text.

Other facts that matter to a translator:

- **Fades** are full-screen quads of `screenfade` with a colour constant, blended over the scene.
- **Black stretches are not always fades.** During the credits and at some scene starts the game renders through a
  placeholder camera (identity view at the origin) and culls everything.
- The first frame of a dialogue can have no 3D scene at all.
- Resizing the game's window while it runs makes it rebuild its targets; set the size in `GameSetting.ini` before
  starting it.
