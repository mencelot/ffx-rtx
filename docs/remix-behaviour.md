# How the RTX Remix runtime behaves when driven through its API

Measured or read while building this project, on RTX Remix 1.6.1 (NVIDIA's release) driven through the C API
(`remix_c.h`) by a 64-bit host with its own D3D9 device. Source references are to tag `remix-1.6.1` of dxvk-remix.
Crashes and their workarounds are in [REMIX-BUGS.md](../REMIX-BUGS.md); this file is about behaviour that is by
design but not obvious. Where something was only measured and not understood, it says so.

## Start-up and devices

- The 64-bit shim `d3d9.dll` loads `d3d9_x64.dll` with a plain `LoadLibrary`. Call `SetDllDirectoryW(runtime)`
  first, or the process exits with "d3d9 shim: failed to load implementation DLL".
- `remixapi_Startup` creates a device with draw-call conversion off. To have Remix treat an ordinary D3D9 quad as
  UI (rasterized over the path-traced image), create the device with the runtime's `Direct3DCreate9Ex` and register
  it with `dxvk_RegisterD3D9Device`.
- Remix writes into the host's working folder: `rtx-remix/logs/remix-dxvk.log`, `Screenshots/`, a shader cache,
  `metrics.txt`. Crash minidumps go to `rtx-remix/logs/.sentry-native/reports/`.
- After a crashed or killed run the runtime shows a crash report dialog on the next start. `tools/remixdlg.py`
  answers it (No to an upload).
- `user.conf` in the working folder is read after `rtx.conf`.
- Option names can be read from the strings of `d3d9_x64.dll` when no option list is at hand. The log lists the
  options in effect; a misspelt option is silently absent from that list.

## Camera and frames

- Remix does not ray trace with an identity-view camera ("not detecting a valid camera"). Instances submitted in
  such frames are still pending when ray tracing first starts. Give black or 2D-only frames a real camera placed
  far away from the scene.
- A second camera update in the same frame is ignored.
- A frame with a camera and no instances, and a frame with no camera at all, are both special cases: see
  REMIX-BUGS.md.
- Screenshots are taken at a frame number, and the frame rate depends on GPU load. A replay that asks for a
  screenshot at frame N needs enough run time for N frames.

## Geometry

- Texture mip selection uses object-space size. If world matrices carry a large scale, bake it into the mesh.
- Remix culls back faces for primary rays only (`rtx.enableCullingInSecondaryRays` is off by default). A single
  sided instance still casts shadows and takes part in bounce light from both sides. Front is clockwise.
- A mesh with zero indices, or with an index count that is not a multiple of three, crashes the runtime at the
  next frame. Drop such meshes.
- Instances in the SKY category are hidden from ray tracing. A sky must be an emissive mesh or a dome light.
- Repeated registration of identical material content under different handles is only logged.

## Lights

- **A distant light takes the radiance of its disc.** A white surface facing a disc of half-angle `a` shows
  `radiance * sin^2(a)`. A 1 degree "sun" with radiance 3 delivers almost nothing. This project's `lights.ini`
  states distant lights as "what a white surface facing it shows" and converts.
- The response on screen is strongly compressed by the tone curve: a sun 30 times stronger is only a little
  brighter. Calibrate light strengths by picture, at the exposure in use.
- A very narrow distant light at a grazing angle can wash a surface to white at any intensity; at 10 degrees the
  same light behaves. Test sun-like lights per scene or widen them.
- A very wide distant light (120 to 180 degrees) used as a fill had no measurable effect in tests. Not understood.
  A dome light is the working way to fill.
- **A closed emissive mesh around the camera blocks distant lights and dome light.** Any opaque shell around the
  scene (a sky dome mesh, a backdrop) leaves the scenery dark. Use a dome light for the sky.
- **A dome light texture is read as linear.** Convert a display-referred image first (`linear = display^2.2`), or it
  comes out about three times too bright. The dome transform used here for a latitude-longitude image with
  `u = 0.5 + atan2(z, x) / 2 pi`, `v = acos(y) / pi` is `{{0,1,0},{0,0,1},{1,0,0}}`.
- Sphere light strength did not follow "radiance times (r/d)^2" here: a factor of about 100 more was needed. The
  scene scale (`rtx.sceneScale = 0.1`) is the suspect. Calibrate by picture.
- Light shaping: Remix fades a spot with `smoothstep(cos(cone), cos(cone) + softness, cos(angle))`. The softness is
  in cosine units, so on a narrow cone a plain 0.5 removes nearly all the light. Cones under about 1.3 degrees are
  said not to work (comment in `light_shaping.slangh`).
- An external light created again with the same hash updates in place, so per-frame lights can reuse stable hashes.
- Remix's own "effect light" options are keyed by material hash and legacy diffuse colour and do not fit draws
  sent through the API.

## Materials and vertex colour

- Texture operations on an instance (`InstanceInfoBlendEXT`): argument 1 is the texture, 2 the vertex colour. The
  modulate variants (2x, 4x) all behave as plain modulate, and the texture factor is ignored as an argument. So
  vertex colour can only darken an albedo.
- `isVertexColorBakedLighting` keeps only the hue of the vertex colour.
- An emissive texture is multiplied by the vertex colour again, through the modulate operation.
- `emissiveColorConstant` is ignored when an emissive texture is set.
- **The specular floor.** Dielectric specular (F0 0.04) does not depend on albedo. Dark painted surfaces therefore
  cannot go as dark as in a game that has no specular, and darkening the albedo further only produces a grey sheen.
  The three composite switches `rtx.compositePrimaryDirectSpecular`, `rtx.compositePrimaryIndirectSpecular` and
  `rtx.compositeSecondaryCombinedSpecular` turn specular off in the final image.
- With all specular on, a low sun glares white off flat ground. Indirect and secondary specular without the
  direct highlight gives reflections without the glare.
- BC5 normal maps (unsigned octahedral, flat = 128 128 0) and BC4 roughness or metal maps with a DX10 header load
  correctly.
- Fully metallic surfaces under a dark sky are black. Metal values for painted game textures want to be partial.
- A translucent material (refractive index 1.33, no thin wall) seen from below is a total internal reflection
  mirror at shallow angles, with no help from the host. Reversing the sheet's triangle winding gave identical
  pictures from below (underwater battle capture); what decides the side is not understood. A normal map makes the
  mirror very sensitive at grazing angles: a tilt of a degree or two already moves the reflected image a lot.
- Translucent water with nothing under it shows the sky through it (transmission, PSTR), brighter than water over
  geometry. On the salvage ship deck this made a straight edge in the sea where the ship's underwater hull ends:
  with the hull hidden the edge goes; joining the sea pieces into one mesh changes nothing. The medium does not
  attenuate that sky: a transmittance distance of 2 or 100000 units gives the same picture. The refractive index
  (1.0 to 2.0), the transmittance colour and the two PSTR split approximations do not move the edge.
  `rtx.enablePSTR=False` removes it too, but darkens clear water over a visible bed (Besaid lagoon) to
  reflections only.

## Blended and emissive surfaces

An additive draw sent as `blendType = AlphaEmissive` with source alpha / one:

- Remix emits the surface's **albedo colour** multiplied by the emissive constant. A black albedo emits nothing;
  a coloured texture emits its own colour whatever the intended tint.
- Measured emission: `linear(vertex rgb) * Y(vertex rgb) * (texture.a * vertex.a)^2 * intensity`. Alpha is squared,
  both the texture's and the vertex's, and the colour's own luminance multiplies in. Encode a wanted brightness
  accordingly (this project stores the hue per vertex and a square-root alpha mask).
- Stacked layers composite "over": each occludes what is behind it by `alpha * Y`. Ten faint layers are not ten
  times one.
- The blend stays additive whatever blend factors are given. True "over" blending of a translucent sheet towards
  a colour is not available, so sheets the game blends towards a colour (fog banks) come out faint on a dark
  background. Darkening and subtracting sheets cannot be expressed at all.
- Remix adds in linear light; a game that added in display space needs its values converted per background level.
- The pieces still **reflect light**: their albedo, with opacity `alpha * Y`, is lit by nearby lights.
- With the default blended-transparency mode (`rtx.wboitEnabled`), a blended sprite takes light from the
  volumetric light without direction. A strong light then lights the whole quad of every sprite, which shows as
  bright squares. Making effect materials fully metallic and rough removes their diffuse response without changing
  their emission.
- Distance, normal direction, winding and the PARTICLE category made no difference to emission.
- The global tonemapper compresses by luminance: white is pulled down strongly, low-luminance colours hardly.

## Fog and volumetrics

- Distance fog exists in the composite pass but is read only from the D3D9 fog state of a ray traced D3D9 draw,
  not from the API. One tiny D3D9 triangle per frame with the fog render states sets it.
- Distance fog has no ceiling and does not touch the sky or a dome light. A game fog with a maximum can be matched
  at one distance only; `rtx.maxFogDistance` stops it before the sky.
- Volumetrics without `rtx.volumetrics.enableAtmosphere` fill all of space: the sky and its light are swallowed.
  With the atmosphere on, the medium is a shell above the plane y = 0 under the camera.
- Light shafts need the haze to stay almost clear, and the lamp's `volumetricRadianceScale` raised instead.
- The haze history (`rtx.volumetrics.maxAccumulationFrames`, default 128) smears a moving shaft; 16 keeps it sharp.
- A sun lights the haze too: a milky veil over a daytime scene. Give the sun no volumetric share when haze is on
  for other reasons.
- Volumetrics cost nothing measurable in these scenes at 4K.

## Tone mapping and exposure

- Auto exposure turns dusk into day. Fixed exposure (`rtx.autoExposure.enabled = False`) with
  `rtx.tonemap.exposureBias` is used here, and emissive gains are scaled with the exposure so that sky and effects
  keep their display brightness.
- The exposure bias can be changed per frame through `SetConfigVariable`; fades use it.
- The local tonemapper (`rtx.tonemappingMode = 1`) ignores the exposure bias.
- ACES finalisation over-contrasts and saturates painted game art.

## Upscaling and frame generation

- Options in use: DLSS Performance (`rtx.qualityDLSS = 1`), Ray Reconstruction, frame generation
  (`rtx.dlfg.enable`, `rtx.dlfg.maxInterpolatedFrames`, needs `rtx.reflexMode = 1`), and
  `rtx.dlssNeuralRendering.enable`.
- The log has no start-up line for frame generation or neural rendering; only the picture or the Remix menu shows
  that they run.
- With frame generation on, Remix frames follow the host's submission rate.

## Windows and input

- A host window created so that it never takes focus (`WS_EX_NOACTIVATE`) lets keys and pad input keep going to the
  game. The Remix menu (Alt+X) then never sees its key.
- Windows flags the host window as not responding in windowed mode although it renders;
  `DisableProcessWindowsGhosting()` stops the ghost window. Cause not found.
- A welcome window shows on every start of a new executable until dismissed for good.
