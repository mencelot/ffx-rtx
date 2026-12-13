// ffxhost: 64-bit RTX Remix API host for FINAL FANTASY X.
//
//   ffxhost.exe --capture <file.ffxc> [--seconds 40] [--shot-frame N]     replay one captured frame
//   ffxhost.exe --live [--seconds 0]  [--shot-frame N]                     render the running game, streamed by the hook
//   common: [--runtime <dir with d3d9.dll>] [--no-vertex-color] [--sky-camera] [--sky-emissive X]
//
// Records (../common/ffxc.h) come from a capture file or, live, from the hook over the named pipe FFXRTX_PIPE.
// Albedo textures -> DDS files (tex\<content hash>.dds), main-pass draws -> Remix meshes (static ones cached,
// characters CPU-skinned every frame), camera -> remixapi_CameraInfoParameterizedEXT. Run dir = the exe's folder.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>
#include <remix/remix_c.h>
#include "../common/ffxc.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdarg>
#include <cmath>
#include <string>
#include <vector>
#include <array>
#include <deque>
#include <map>
#include <set>
#include <unordered_map>
#include <algorithm>
#include <numeric>
#include <execution>
#include <mutex>
#include <thread>
#include <atomic>

// ------------------------------------------------------------------ log
static FILE* g_log = nullptr;
static LARGE_INTEGER g_qpf, g_t0;
static double Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return double(t.QuadPart - g_t0.QuadPart) / double(g_qpf.QuadPart); }
static std::mutex g_logLock;
static void Log(const char* fmt, ...) {
    char buf[4096]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    std::lock_guard<std::mutex> l(g_logLock);
    printf("[%8.3f] %s\n", Now(), buf); fflush(stdout);
    if (g_log) { fprintf(g_log, "[%8.3f] %s\n", Now(), buf); fflush(g_log); }
}
static uint64_t Fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ULL) {
    const uint8_t* b = (const uint8_t*)p; for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; } return h;
}

// ------------------------------------------------------------------ options
static bool g_vertexColor = true;   // --no-vertex-color: send white
static int g_vcMode = 3;            // --vc residual|baked|modulate2x|off (default residual, shots/tune-15.png): 2 = COLOR0 as baked lighting (Remix keeps the hue only; texture detail survives),
                                    // 1 = albedo x COLOR0 x 2 like the game's unlit shader (clips bright texels: flat rock)
                                    // 3 = residual: albedo x min(1, 2 COLOR0 / fit(n)), fit = the baked light (ambient + key, see
                                    // tools/bakedlight.py): keeps the baked AO / charring / painted dirt, Remix does the lighting
static bool g_vcAlpha2x = false;
static int g_chrOp = 3;             // --chr-op n: Remix texture op for the character scale. Probed: 3/4/5 all act as Modulate
                                    // (no 2x/4x), 6 = Add; so --chr-albedo can only darken
static float g_chrAlbedo = 1.0f;
static std::set<uint32_t> g_hideSeq;   // --hide-seq a,b,..: skip these draw seqs (replay diagnosis)
static int g_vcBlend = 1;           // --vc-blend 1 (default; 0 = the hue only): alpha-blended (SRC_ALPHA / INV_SRC_ALPHA) scenery gets the residual vertex colour as opaque
                                    // scenery does (mode bit 0x2000000), instead of the hue only. Its dark painted shade (Besaid beach: sand
                                    // layers at vertex alpha ~0.5 along the cliffs, PS 7bdcc3ab) otherwise shows as pale grey see-through sheets
static int g_envOp = -1;            // --env-op n: texture colour op for vertex-coloured opaque instances (probe)
static float g_vcConst = -1;
static std::vector<float> g_fxHdr;   // raw COLOR0 (4 floats per output vertex) of the last draw BuildVerts made (empty: none)
static bool g_fxBake = true;         // --no-fx-bake. Additive effect draws (PS dcd859b2, ONE/ONE, <= --fx-bake-tris triangles) are
                                     // evaluated on the CPU like the game: each triangle subdivided (up to n x n, by its texel size),
                                     // min(tex.rgb x 2c.rgb, 1) x tex.a x 2c.a per grid vertex; brightness -> vertex alpha, hue per piece.
                                     // The sunset glow (draw 180 at 1000) is 10 stacked sprites whose red saturates (min(.., 1)) into
                                     // orange-yellow; the constant-colour path kept them red and (2a)^2.2 crushed their alpha 0.04-0.25
static int g_fxBakeN = 12;           // --fx-bake-n n: most subdivisions per triangle edge
static int g_fxBakeTexels = 8;       // --fx-bake-texels t: one subdivision per t texels (of the decoded mip, <= 256 wide)
static bool g_fxBakeTex = true;      // --fx-bake-notex: also bake tex.a and drop the texture. Default: Remix applies tex.a per pixel
                                     // (speckle textures, draws 185-237 at 1000, keep their detail), the bake holds the rest
static float g_fxBakeClip = 1.0f;    // --fx-bake-clip c (0 = off): the game adds in an 8-bit target, so stacked layers clip per
                                     // channel: the sun's 10 sprites sum to (3.2, 1.45, 0.03) at the core -> (1, 1, 0.03), yellow. Each
                                     // grid vertex sums the draw's layers covering the same uv at about the same place, clips at c
                                     // and keeps its share (game units, with the blurred tex.a)
static float g_fxBakeBg = 0.45f;     // --fx-bake-bg B (< 0 = off: clip / gamma above): the game shows min(B + S, 1) in display
                                     // space over a background B; the linear light to add is T = (B + min(S, 1 - B))^2.2 - B^2.2
                                     // (x gain = 1 / exposure). Nearly linear over a bright sky, crushes faint speckles over dark
static float g_fxBakeBgRgb[3] = {0.6f, 0.35f, 0.22f};   // tune-66: the sunset sky behind far effects (grey 0.45: chroma 3.4 -> 3.2)
//   // --fx-bake-bg-rgb r g b (r < 0: grey --fx-bake-bg): background of far effects per channel.
                                     // Orange 0.62/0.42/0.25 whitens the 1820 sprites like the game but tints the haze teal over the
                                     // darker mountain (runs/tune-52/53: 10.5 vs grey 10.4, shots/spark7-zoom.png)
static float g_fxBakeBgNight = 1.0f; // --fx-bake-bg-night 0: off. In a night scene (sky level under --sun-night, no bright side) the background of far effects is the sky's own
                                     // display level, grey: the sunset values above turned the Submerged Ruins' violet lightning pink (red counted
                                     // over a 0.6 background is worth far more light than blue over 0.22). Level 0.015 -> 0.148; the game's sky there is 0.157.
static float g_fxBakeNudge = 0.004f; // --fx-bake-nudge x (0 = as before 13 Dec 2026): the stack sum is taken this share of the way from a grid point towards
                                     // its own triangle's middle. On an edge two triangles of a closed sheet both cover the point and the layer counted
                                     // twice (six times at a fan's hub): seams along every edge of the lightning sheets, bright or dark with the background.
                                     // Only for meshes that are not piles of indexed quads (fewer than a quarter of the triangles share two indices with
                                     // the next one): the intro's sun halo and glitter sheets were tuned with the old count and keep it.
static float g_fxBakeBgNear = 0.0f;  // --fx-bake-bg-near B: background for effects nearer than --fx-bake-far units to the camera (0.15 before 13 Dec 2026:
                                     // with the frame's layers summed (--fx-stack) the flames reach the game's level by themselves, and over a dark temple
                                     // or a night village 0.15 lifted the faint smoke sprites into a pale mist: brazier 153 91 39 in the game's formula,
                                     // 168 105 41 at 0.05, 160 94 31 at 0)
static float g_fxBakeFar = 500.0f;   // (the campfire smoke 351 sits over dark rock, B ~0.15; the sunset halo at ~1800 over the sky)
static int g_fxProbeL = -1, g_fxProbeA = 64; static float g_fxProbeD = 60.0f; static int g_fxProbeFlip = 0; static uint32_t g_fxProbeCol[3] = {0, 0, 0};
static float g_fxBakeAlphaMax = 0.25f;   // --fx-bake-alpha-max a: Remix emits (texture.a x vertex.a)^2 x intensity and lets
                                        // a x Y(colour) occlude what is behind; the bake stores sqrt(brightness / level) with
                                        // the level high enough that a <= this (less occlusion of the layers behind)
static bool g_fxHueLum = true;   // --no-fx-hue-lum. Remix emits a blended-emissive surface as srgb->linear(vertex rgb) x Y(vertex rgb
                                 // as stored) x alpha (fx probes, runs/NOTES step 27): the bake stores the hue sRGB-encoded and
                                 // divides the brightness by that luminance (red was emitted at 0.21, blue 0.07, grey 0.5 at 0.5)   // --fx-probe-cols a,b,c (hex rgb; single quads)   // --fx-probe L,a: test stacks of baked-effect quads (see BuildFrame)
static float g_fxPremGain = 0.5f;    // --fx-prem-gain k (see Renderer::FxAlphaFix)
static bool g_fxMore = true;         // --no-fx-more: the vfx shaders added on 12 Dec 2026 (Scene::FxMoreBlend) stay in the game's 2D layer as before
static uint32_t g_fxCategory = 0;    // --fx-category bits: Remix instance category flags for effect instances (512 = particle)
static uint32_t g_fxBakeDebug = 0;   // --fx-bake-debug texId: log the bake's numbers at its brightest samples
static bool g_fxBakePar = true;      // --fx-bake-serial: bake large effect draws on one core (as before 12 Dec 2026), for comparison
// x^2.2 on [0, 1] from a table (error < 1e-7): the bake called powf six times per grid vertex.
struct Pow22Lut {
    float v[4098];
    Pow22Lut() { for (int i = 0; i <= 4097; i++) v[i] = powf(i / 4096.0f, 2.2f); }
    float operator()(float x) const { if (!(x > 0)) return 0; if (x >= 1) return 1; const float f = x * 4096.0f; const int i = (int)f; return v[i] + (v[i + 1] - v[i]) * (f - i); }
};
static const Pow22Lut g_pow22;
static int g_fxStack = 1;             // --fx-stack 0|1: the bake's stack sum takes every baked additive layer of the frame at the point (a screen
                                      // buffer, --fx-stack-w wide), not this draw's alone. The game adds them all in display space and they clip to
                                      // yellow-white; converted one draw at a time, a bonfire of a hundred sprites came out a faint red haze
static int g_fxStackW = 160;
static float g_fxStackMaxShare = 0.25f;   // --fx-stack-max-share s: a layer covering more of the screen than this keeps its own stack (the bonfire's
                                          // glow quad, 57 percent of the screen in front of the logs, read the flames hidden behind them and went yellow-green)
static int g_fxBakeNearTris = 128;   // --fx-bake-near-tris n: near additive effects are baked up to n triangles (64 before 13 Dec 2026: the bonfire's
                                     // 80 to 96 triangle flame draws kept one flat colour each, an orange haze; 256 also baked the intro's 176 to 192
                                     // triangle haze at 1350 / 1820 and moved them away from the game's pictures)
static bool g_fxBakeScreen = true;   // --fx-bake-uv-stack: old stack sum (same uv, nearby). Default: the layers of a draw that
                                     // cover the point on the camera's view plane, each with its own texel (concentric halos)
static int g_fxBakeTris = 64;
static float g_fxGlyphGain = 8.0f;   // --fx-glyph-gain k (8, chosen 13 Dec 2026): the baked emission of the temple wall words x k. The Besaid temple's words are
                                     // additive sheets (vfxadditiveshader dcd859b2, ONE / ONE) of 512 x 128 textures, dark glyphs in a white
                                     // halo, at vertex alpha 0.01 .. 0.06 that pulses: baked as the game adds them they are faint grey paint
static const uint64_t kGlyphTex[] = {   // their textures by content hash (the host's tex\<hash>.dds), corridor captures of 13 Dec 2026
    0xb391b3fd2f21da95ULL, 0x2e7e87ee40c96160ULL, 0xfb668a814a69d7dfULL, 0x87439c1d91b8ff1fULL,
    0x60a8ba25ac3644aaULL, 0xe564fd4858ce0b07ULL, 0x38bb12c71f288cb4ULL, 0xd75b44cea3dc28f6ULL };
static int g_fxBakeSheetTris = 256;
static int g_fxBakeSheetTexels = 32;  // --fx-bake-sheet-texels n: their subdivision (texels per step; the tinted texture's alpha
                                      // carries the per-texel glitter, the grid only colour / brightness; 8 cost ~40 ms a frame live)
static int g_fxBakeNightTris = 96;    // --fx-bake-night-tris n: the far limit in a night scene. The Submerged Ruins' lightning is three additive sheets of 80
                                      // triangles with a colour gradient per vertex; unbaked, each triangle has one colour (flat purple shards). Raising the
                                      // far limit for every scene moved the intro by a level (logo 106 94 71 -> 105 93 71), so it is tied to night.
static int g_fxBakeFarTris = 64;      // --fx-bake-far-tris n: additive effects beyond --fx-bake-far may have up to n triangles (256 bakes
                                      // 1820's 192-triangle haze: 1820 13.5 -> 13.0 but 1000 10.0 -> 10.5, a white horizon band too bright
                                      // and a streak at 1820, runs/tune-54; the campfire's 96-triangle flames, near, bake worse: tune-53)   // --fx-bake-sheet-tris n: the same limit for the vfxdefault glitter sheets (192 triangles)        // --fx-bake-tris m: draws with more triangles keep the constant-colour path
static float g_fxBakeGain = 1.32f;   // --fx-bake-gain k: emission = k x T (tune-65 with the sqrt alpha encoding: 2.64 9.2, 1.32 9.0, 0.66 9.3)
static float g_fxBakeGamma = 1.0f;   // --fx-bake-gamma g: the stack total T = min(S, clip)^g (display -> linear), shared by layers
struct ResLight { float p[3], r, rgb[3]; };
static std::vector<ResLight> g_resLights;   // lights.ini sphere lights (x light-scale), for the residual's lighting model
static bool g_vcLights = false;              // --vc-lights: residual also divides by the sphere lights (default off since runs/tune-35..38:
                                            // the modelled fire darkened the ground's albedo more than Remix's fire relit it)
static float g_vcLightUnits = 1.5f;         // --vc-light-units u: fit units per "white surface shows" unit (fit K 0.60 / key 0.40)       // --vc-const k: environment residual forced to k (diagnosis)
// Characters lit as the game lights them, inside their material (12 Dec 2026). phyrechrlitshader: colour = texture x
// (GlobalAmbient + CharacterAmbient + Shade x coeff + sum of 3 lights: colour x (0.5 n.l + 0.5)^2). As Remix distant lights
// those three also lit the scenery (from the wrong side) and washed hair and skin out. Here the sum goes into the vertex
// colour (display value / g_chrLightMax, then ^2.2 because Remix multiplies in linear) and the material emits texture x it.
static int g_chrLight = 0;           // --chr-light N: 1 = albedo and emission carry the game's light, 2 = emission only (albedo = texture)
static int g_chrCutout = 1;          // --chr-cutout 0|1: character draws that discard below a threshold AND blend (hair: Tidus all of it, Yuna the tips)
                                     // go as an opaque cut-out at that threshold. As blended surfaces they lost the character light: dark, speckled hair (NOTES 51)
static float g_chrLightGain = 2.3f;  // --chr-light-gain k: emission for a light sum of 1 (as the scenery's --env-ambient)
static float g_chrLightGamma = 1.4f; // --chr-light-gamma g: the exponent of that encoding. Yuna close-up (capture-01820), face / rock against the game: 2.2 too dark and orange, 1.0 flat and bright, 1.4 with gain 2.3 within 2 % (NOTES 50)
static float g_chrLightMax = 1.6f;   // --chr-light-max m: light sums above m are clipped
static float g_envAmbient = 0.0f;   // --env-ambient k: the scenery emits texture x vertex colour x k: the flat ambient part of the game's baked light
static float g_indoorAmbient = 0.6f; // --indoor-ambient k (0.6, chosen 13 Dec 2026; 0 = off): the same, only in scenes without a sky (those the fill dome lights; mode bit 0x1000000). In the
                                     // real look a temple interior is lit by effect lights alone: the Besaid temple replays at a mean of 10 against the
                                     // game's 25 to 30, with red path-tracing grain on the dark stone (13 Dec 2026, captures 45242, 51392, 61157)
static bool g_indoorNow = false;     // this scene counts as indoors (Renderer: after 30 frames in a row without a sky; only with --indoor-ambient)
                                    // (fit: 0.47 0.45 0.41), which no Remix light supplies (a wide distant light has no effect, 12 Dec 2026)
static std::wstring g_lightsFile = L"lights.ini";   // --lights-file <name>: the lights file (in the run folder unless a full path)
static std::wstring g_pbrDir;      // --pbr-dir <folder>: <texture hash>_n.dds (octahedral normals), _r.dds (roughness), _m.dds (metal) for the
                                   // opaque and character materials, made by tools\pbr_export.py, pbrify_ffx.py, pbr_dds.py (NOTES 52)
static float g_roughness = 0.7f;   // --roughness r: opaque materials' roughness
static float g_chrTex = 1.6f;       // --chr-tex k: character (skinned) albedo textures scaled by k in their own (gamma) space:
                                    // the game lights characters apart (phyrechrlit key ~1.35, in gamma space)
static float g_lightScale = 1.0f;   // --light-scale F: lights.ini radiance x F and the environment residual / F. The environment
                                    // stays about the same, characters (no residual) come out F x brighter: the game lights them
                                    // apart, ~1.35 key in gamma space (runs/tune-17.txt; Yuna's face F2 103 vs game 110)    // --chr-albedo k (0..2): character (skinned) albedo = texture x k. The game lights characters
                                    // apart from the scene (phyrechrlit: 3 squared half-Lambert lights, key ~1.35, in gamma space)
static float g_vcGamma = 1.0f;      // --vc-gamma g: residual^g (2.2 darkened rock below Remix's albedo-independent specular floor: flat grey, NOTES 18)
// The sky as a dome light lights the scenery itself, on top of what the residual expects from lights.ini (12 Dec 2026: intro
// ground 184 against the game's 47). The residual therefore also divides by the dome's own light: its irradiance on a
// surface with that normal (upper hemisphere of the dome map, 9 spherical harmonics), in the unit "what a white surface shows".
static float g_vcDome = 1.0f;        // --vc-dome k: share of the dome's light the residual accounts for (0 = none); kind 1 sky only
static float g_vcModel = 1.0f;       // --vc-model k: scale of the lights.ini model (ambient + key fit) in the residual
static bool g_domeShOn = false; static float g_domeSh[9][3]; static uint64_t g_domeShKey = 0;
// --sun-auto k: a real sun taken from the scene's own sky (12 Dec 2026). The dome bake's spherical harmonics say where most
// of the sky's light comes from: band 1, less the share an evenly bright upper half would have (0.866 x band 0 on y),
// so an even sky gives no direction and a sunset points at its bright side. A distant light from there adds k x what the
// sky alone puts on a surface facing it, in the sky's colour on that side. No sky dome (indoors) or no clear side: no sun.
// --sun-angle deg: its width (soft shadows); --sun-min-elev deg: lowest height above the horizon.
// --look real (the default): relit + this sun + lights-real.ini + the PBR maps of ..\pbr\dds-all + specular on (the game's own look has none).
static float g_sunAuto = 0.0f, g_sunAngle = 2.0f, g_sunMinElev = 8.0f, g_sunClear = 0.12f, g_sunSide = 0.25f; static bool g_sunShOn = false; static float g_sunSh[9][3]; static uint64_t g_sunShKey = 0;
// A daytime sky without a bright side (Besaid: blue above a ring of clouds; an underwater backdrop) still gets a sun (project rule, 12 Dec 2026:
// every daytime scene has a real sun, night scenes have none). Its direction comes from the light the artists painted into the scenery: a
// least squares fit of the static scenery's vertex colour brightness against the surface normal, taken once per scene (Renderer::SunFit).
// --sun-fit k: its strength in the units of --sun-auto (0 = off). By picture 0.1 about doubles a beach lit by its sky alone; 0.5 and up wash out
// under the fixed exposure (replays 12 Dec 2026: mean 73 without, 145 at 0.1, 157 at 0.25, 174 at 1). --sun-night x: no such sun when the sky's mean
// level (linear, upper half) is below x. --sun-fit-warm w: its colour, from white (0) through the warm white 1.00 0.96 0.88 (1) to a deeper
// yellow (2.5 = 1.00 0.90 0.70, the default: chosen from pictures of the beach and the underwater battle, 13 Dec 2026); the red level is kept.
static float g_sunFit = 0.1f, g_sunFitWarm = 2.5f, g_sunNight = 0.04f, g_sunFitMinElev = 30.0f, g_sunFitMaxElev = 80.0f; static bool g_sunFitOn = false;
static float g_sunFitDir[3] = {0.35f, 0.80f, 0.49f}; static uint64_t g_sunFitKey = 0; static float g_sunLevel = 0; static int g_sunKind = 0;
static int g_fxUnlit = 1;             // --fx-unlit 0|1 (default 1 since 12 Dec 2026): additive effect sprites take no light (metallic 1: no diffuse
                                      // albedo; emission unchanged). Remix lights blended sprites from its volumetric light, so a real sun behind a
                                      // sprite lit its whole quad: square flares and pyreflies (NOTES 57)
static float g_fxLights = 0.0f;       // --fx-lights k: glowing (baked additive) effects near the camera also light the scene: each cluster of
                                      // them becomes a sphere light of their summed emission x k (campfire, pyreflies). Off by default.
static float g_fxLightRadius = 1.5f, g_fxLightMaxDist = 300.0f, g_fxLightMaxArea = 600.0f, g_fxLightMerge = 8.0f; static int g_fxLightMax = 6; static float g_fxLightCap = 400.0f;   /* --fx-light-cap L: no effect light brighter than this (luminance of its radiance, 0 = no cap): the fire's summed emission varies 3x between shots and washed out the Yuna close-up */
static float g_fxLightFade = 1.0f;    // --fx-light-fade s: an effect light dims or goes out over about s seconds and brightens in 0.15 s (0 = at once, as before
                                      // 13 Dec 2026). The Besaid temple corridor dipped for under half a second about every 4 s (live window grabs)
static float g_beamLights = 0.0f;     // --beam-lights k: the game's searchlight beams (long thin additive cones) also become real spotlights
                                      // of strength k at their narrow end (Renderer::FxBeam). Off by default.
static float g_beamCone = 4.0f, g_beamSoft = 0.5f, g_beamRadius = 2.0f, g_beamMinLen = 400.0f, g_beamOffset = 8.0f, g_beamVol = 1.0f; static int g_beamMax = 8;
                                      // --beam-soft f: share of the cone (0..1, from its edge inwards) over which the light fades in. Remix takes the
                                      // softness in cosine units (smoothstep from cos(cone) to cos(cone) + softness): 0.5 as a plain number left a
                                      // 4 degree cone at 0.007 % of its strength (12 Dec 2026), so the host scales it by 1 - cos(cone).
static float g_beamDay = 0.0f;        // Beam lights are for night scenes only (decided 13 Dec 2026): a scene whose sky is not night (--sun-night) keeps the
                                      // game's own beam shapes, and so does a scene without a sky. On the daytime beach three long additive cones had become
                                      // a spotlight. --beam-day 1: beam lights in every scene.
static float g_beamKeepCones = 0.0f;  // --beam-keep-cones: with beam lights on, still draw the game's own beam cones and their bright cores. Default:
                                      // they are left out, the real lights replace them (Renderer::DropBeamParts).
static const float kBeamPartMinLen = 100.0f;   // a thin additive shape at least this long is a beam part (the cores are 188 long, lamp glows under 65)
static std::vector<std::string> g_confArgs;   // --conf "rtx.option=value" (repeatable): Remix options set after start-up, over rtx.conf
static float g_fillDome = 0.0f;       // --fill-dome k: a 3D scene without a sky of its own (indoors) gets an even dome light, k x the painted
                                      // light's average level (0.60 0.56 0.50 in "white surface shows" units). Without it such scenes
                                      // have no light at all in the relit / real look. Part of --look real (k = 1).
static bool g_fillDomeTest = false;   // --fill-dome-test: use it in place of the scene's own sky dome (to test it on an outdoor capture)
static float g_sunSat = 1.0f;         // --sun-sat s: the sky sun's colour saturation (1 = the sky's own colour on that side, 0 = grey of the same brightness)
static float g_sunVol = 0.0f;         // --sun-vol k: the sun's share in Remix's volumetric light (which also lights blended sprites). 0 since 12 Dec 2026:
                                      // with the haze on (live.conf, for the deck's searchlights) a daytime sun laid a milky veil over the whole picture
static int g_specular = 0;           // --specular 1: Remix's specular reflections on (rtx.conf turns them off for the game's flat look, NOTES 24)
static void DomeIrr(const float n[3], float e[3]) {
    const float x = n[0], y = n[1], z = n[2];
    const float b[9] = {0.282095f, 0.488603f * y, 0.488603f * z, 0.488603f * x, 1.092548f * x * y, 1.092548f * y * z, 0.315392f * (3 * z * z - 1), 1.092548f * x * z, 0.546274f * (x * x - y * y)};
    const float a[9] = {1.0f, 2.0f / 3, 2.0f / 3, 2.0f / 3, 0.25f, 0.25f, 0.25f, 0.25f, 0.25f};   // cosine lobe / pi
    for (int k = 0; k < 3; k++) { float s = 0; for (int i = 0; i < 9; i++) s += a[i] * b[i] * g_domeSh[i][k]; e[k] = s > 0 ? s : 0; }
}
// --look painted|relit. painted: the scenery shows the game's painted light (vertex colours whole) as emission and the
// characters carry the game's character light; lights and the sky add to that. relit: the baked light is divided out and
// lights.ini lights the scene (the look until 12 Dec 2026).
static void ApplyLook(bool painted);
static bool g_vcFitLum = false;     // --vc-fit-lum: divide by the fit's luminance only (keeps the baked hue: warm twice under the
                                     // warm key); default per channel (runs/tune-48/50: chroma 4.4 -> 4.1)
static float g_vcFitL[3] = {-0.75f, 0.08f, -0.65f};   // --vc-fit lx ly lz ar ag ab kr kg kb: towards the baked key light,
static float g_vcFitA[3] = {0.49f, 0.46f, 0.42f};     // ambient and key colours (captures 1000/1350/1820 agree)
static float g_vcFitK[3] = {0.73f, 0.58f, 0.31f};
static void ApplyLook(bool p) {
    const float A[3] = {p ? 1.0f : 0.49f, p ? 1.0f : 0.46f, p ? 1.0f : 0.42f}, K[3] = {p ? 0.0f : 0.73f, p ? 0.0f : 0.58f, p ? 0.0f : 0.31f};
    memcpy(g_vcFitA, A, sizeof(A)); memcpy(g_vcFitK, K, sizeof(K)); g_vcGamma = p ? 1.4f : 1.0f; g_envAmbient = p ? 2.3f : 0.0f; g_chrLight = p ? 1 : 0; g_vcDome = p ? 0.0f : 1.0f;
}
static bool g_skyCamera = false;    // --sky-camera: SKY category (Remix hides those from ray tracing; for capture tools)
static bool g_skyBake = true;        // --no-sky-bake. The sky dome (PS f4ee4b33, phyreuvanimationshader) as the game shows it:
                                     // x = sat(tex cb63 COLOR (cb65 + 1) cb53), y = min(0.3 x + x^0.588, 1), out = 0.5 - 0.5 cos(pi y);
                                     // COLOR (0.17 .. 0.82 over the dome) is the sunset gradient. Baked per texel (dome rasterised in
                                     // uv) into an emissive texture of display values; emission = gain (undoes the exposure)
static float g_skyBakeGain = 2.7f;   // --sky-bake-gain k (tune-63, with the cloud layer composited: 2.2 9.9, 2.7 9.3, 3.3 9.5; before the layer 1.75, tune-30/31)
static float g_skyDomeGain = 1.0f;   // --sky-dome-gain k
static bool g_skyDome = true;        // --no-sky-dome: the lit-shader sky (kind 2) as a Remix dome light; off = baked onto the dome mesh
static bool g_skyBlendDome = true;   // --no-sky-blend-dome: an alpha blended sky sized lit draw is not taken as the scene's dome
static bool g_skyDome1 = true;       // --no-sky-dome1: the uv animation sky (kind 1, PS f4ee4b33; intro) as a dome light too. As an emissive shell it
                                     // blocked the distant fill light: tower, rock and far city were dark shapes (12 Dec 2026, capture-intro-logo)
static float g_skyDome1Gain = 1.0f;  // --sky-dome1-gain k
static bool g_skyLayerBake = true;   // --no-sky-layer-bake: composite the blended horizon/cloud layer into the dome bake
static uint32_t g_skyBakeW = 2048;   // --sky-bake-w w: decoded source mip width (the bake covers the dome's u range, <= 8192 wide)
static float g_chrAmbient = 0.1f;    // --chr-ambient k (runs/tune-46: 0 11.5, 0.05 11.1, 0.1 10.8, 0.2 10.8): characters emit texture x k (the game adds ambient 0.28 x tex to
                                     // every character pixel, cb26 + cb30 + cb31; backs facing away from the lights stay lit)
static float g_skyEmissive = 1.6f;  // --sky-emissive X: the sky dome is drawn as an emissive shell (1.6 = 0.8 x 2^1.0 for EV -1.4, runs/tune-27.txt)
static float g_fxIntensity = 4.0f;  // --fx-intensity X: emission of additive effects (2 at EV -0.4, x 2^1.0 for EV -1.4; NOTES step 14)
static float g_fxAlbedo = 1.0f;     // --fx-albedo g: effect albedo = texture x grey g (experiment: TFactor ops hide the effect)
static bool g_fxAlpha2x = true;     // --fx-alpha1x: effect alpha = tex.a x COLOR0.a (game: x 2)
static float g_fxAlphaGamma = 2.2f; // --fx-alpha-gamma g: vertex alpha' = (2a)^g / 2. The game adds a * colour in display (gamma)
                                    // space; Remix adds linear radiance, which shows faint layers ~a^(1/2.2) bright
static int g_fxMode = 4;            // --fx-mode (experiments): 0 albedo tex x COLOR0 only, 1 black albedo + emissive texture,
                                    // 2 albedo + emissive texture, 3 white albedo + emissive constant (COLOR0 x texture tint),
                                    // 4 albedo = texture, emissive constant = COLOR0 (Remix: blended emission = albedo x emissive)
static bool g_ui = true;            // --no-ui: skip the 2D overlay (credits)
static bool g_lightsAlways = false; // --lights-always (experiment): scene lights also on black / overlay-only frames
// GPU page fault after fades (11 Dec, NOTES step 29). Remix 1.6.1 skips its scene update when a frame has a camera but no
// instance (SceneManager::prepareSceneData returns before the TLAS build), still path traces, and so traverses the previous
// TLAS while it frees that TLAS's BLASes over the next frames: MMU fault in ray traversal, VK_ERROR_DEVICE_LOST, as soon as
// the freed memory is unmapped. Faded-to-black frames (camera only) were exactly that. One far-away triangle drawn with
// every camera keeps the scene update running. --no-keeper turns it off (to reproduce the fault).
static bool g_keeper = true;
// The game's 2D layer (menus, dialogue text, movies, fades). The hook leaves the 3D draws out of the game's own frame and
// sends what remains of its backbuffer (REC_UI, stream version 4); UiLayer draws it as one D3D9 quad with an identity
// (= orthographic) projection and no depth write, which Remix takes for UI: it injects the path-traced image at that draw
// and rasterizes the quad on top at output resolution, after tonemapping. The host's own overlay emulation (UiKind
// instances) and its exposure fade are off while a game sends the layer.
static bool g_uiLayerHost = true;    // --no-ui-layer: start Remix without our own D3D9 device (no layer; old overlay emulation)
static bool g_uiFromGame = false;    // the connected game sends REC_UI
static bool g_blackUnder = true;     // --no-black-under: no opaque black quad on black game frames (UiLayer::Black)
// The game's alpha channel is not coverage (its post passes write 187 / 255 into it and glyph quads overwrite each other's:
// runs\ui-00750.rgba, 11 Dec 2026), so the default keys on black: the layer is the game's 2D picture over black, i.e.
// premultiplied colour, and alpha = (max of r g b)^gamma. Bright text and panels are solid, black is see-through, dark
// translucent boxes stay faint. A black fade quad is invisible this way, so the exposure fade stays on (Fade::Apply).
static int g_uiAlphaMode = 1;        // --ui-alpha m: 0 the game's alpha as sent, 1 keyed on black, 2 opaque (the game's whole frame)
static float g_uiAlphaGamma = 0.6f;  // --ui-alpha-gamma g (mode 1): < 1 makes mid-bright pixels more solid (darker glyph edges)
static std::string g_testUi;         // --test-ui file.rgba (replay): draw this layer (a hook dump: runs\ui-NNNNN.rgba)
// --test-black P,N[,M] (replay): of every P Remix frames the last N are camera-only like a fade to black; the first M of
// those are sent without a camera (a game frame with no draws at all).
static int g_testBlackP = 0, g_testBlackN = 0, g_testBlackNoCam = 0;
// --test-churn K (replay): rebuild the frame every K Remix frames like the live path does per game frame (new transient
// meshes, the old ones destroyed after the next Present); a --test-black stretch then starts with an empty game frame.
static int g_testChurn = 0;
static int g_uiKinds = 14;          // --ui-kinds mask: overlay kinds drawn (bit 1 << kind: 1 credits, 2 logo, 3 boot notice)
static float g_uiDistance = 1.5f;   // --ui-distance d: the overlay is placed on a plane d units in front of the camera
static int g_uiMode = 1;            // --ui-mode: 0 like effects (emissive constant; Remix drops the texture colour: yellow titles
                                    // turn white), 1 emissive texture = the glyph atlas (overlay COLOR0 is a uniform 1.0)
static int g_bgCutout = 1;            // --bg-cutout 0|1: pieces of a painted background with see-through texels (the Besaid weaving tent's looms) are
                                      // alpha tested; drawn solid, their clear parts were black boxes over the room. They are built once in camera
                                      // space and kept (an alpha-tested quad rebuilt every frame went with heap corruption, see BuildUI)
static float g_bgMinDist = 600.0f;   // --bg-dist d: a painted background (the prerendered quads of a room drawn in 2D, under its 3D characters: Besaid
                                    // tents, 13 Dec 2026, captures 24602 / 25127 / 34892) is a plane at least d units (10 cm each) from the camera and
                                    // 1.5 x beyond the farthest 3D vertex: behind everything, as in the game, where it is drawn first at the far depth.
                                    // In the 2D layer, or as an overlay near the camera, it covered the characters (live: faint ghosts).
static constexpr uint64_t kPrerenderedVs = 0x09d9c35315771609ULL;   // phyreprerenderedshader: painted backgrounds, boot logo, title screen
static float g_uiIntensity = 2.64f;  // --ui-intensity X: overlay emission (tuned 1.0 at exposure 0; 2.64 = 2^1.4 for EV -1.4)
static float g_fxDebugColor[3] = {-1, -1, -1};   // --fx-debug-color r g b: every effect material gets this emissive constant
static bool g_fxTint = true;        // effect colour x the texture's alpha-weighted mean colour (Remix's blended emission ignores
                                    // the albedo's colour: the orange campfire glow sprite has white COLOR0, orange texture)
static bool g_fxHue = true;         // effect colour = hue (rgb / max of 2 COLOR0) + brightness level (max) as intensity;
                                    // --fx-clamp: old min(2 COLOR0, 1) per channel (orange fire turned pale yellow / pink-white)
static float g_fogBankGain = 1.0f;   // --fog-bank-gain k: the fog banks' display step x k (4: by eye and regions against the game, test frame 2642; additive on our darker background under-delivers at 1)
static bool g_fogBanks = true;      // --no-fog-banks: the vfxdefault a377bbac billboards (SRC_ALPHA / INV_SRC_ALPHA; the ruins' drifting fog banks)
static float g_fxBg = -2.0f;        // --fx-bg B (-2 auto from the scene's fog colour, 0 off): display level behind un-baked effects, see MakeFxMesh
static bool g_glowSheets = true;    // --no-glow-sheets: skip the perspective vfxdefaultshader draws (the glitter / shimmer sheets over
                                    // the far ruins at 1820; baked, runs/tune-53: 1820 15.1 -> 13.5. Not the sun halo: replay-glow1.png)
static bool g_effects = true;       // --no-effects: skip the additive effect draws (flames, sparkles)
// Back-face culling as in the game (12 Dec 2026). The game culls one side of nearly every scene mesh, and its cutscene cameras
// rely on it: in the "Anybody there?" close-up the camera sits 1 unit behind a back-facing wall of a ruin piece. Sent double
// sided, that wall filled the picture (black). --cull 0: everything double sided (the old behaviour); 1: opaque meshes the
// game culls are sent single sided, wound so that the side the game shows is Remix's front. Remix culls for primary rays
// only (rtx.enableCullingInSecondaryRays is off), so shadows and bounce light still see both sides. --cull-flip reverses
// the winding rule (diagnosis).
static int g_cull = 1; static bool g_cullFlip = false;
static int g_chrHairCull = 1;   // --chr-hair-cull 0|1|2: alpha tested character draws (hair cards) single sided like the game shows them; 2 = with the
                                // winding the other way round. Double sided, the dark back sides of the cards showed as blocky patches (NOTES 51)
static int g_skyOpen = 0;          // --sky-open N: the emissive sky shell (kind 1 sky, PS f4ee4b33) as an additive blended surface, which shadow
                                    // rays pass: a solid shell blocks the distant fill light and the scenery inside goes dark (12 Dec 2026, intro)
static bool g_skyLayers = false;    // --sky-layers: also draw the blended horizon/cloud layers of the sky (as emissive they show as a hard slab)
// Water (phyrewatershader.fx: PS samples the scene copy "ColorBuffer" in t0 for refraction, two scrolling normal maps, a cube
// map). Seen 11 Dec 2026 in the Submerged Ruins as a flat white glowing sheet: t0 is a render target (no texture file ->
// white albedo) and the sheet is wider than kSkyExtent, so it was drawn as emissive sky. Now a Remix translucent material:
// refracts and reflects the path-traced scene itself; what lies below is tinted with depth (transmittance colour at
// --water-dist world units; 1 unit ~ 10 cm).
static bool g_water = true;                             // --no-water: as before
static float g_waterColor[3] = {0.30f, 0.42f, 0.45f};   // --water-color r g b
static float g_waterDist = 25.0f, g_waterIor = 1.33f;   // --water-dist d, --water-ior n
static int g_waterHull = 1;              // --water-hull 0|1 (1, chosen 13 Dec 2026): under open sea (flat water seen from above whose outline is mostly bare underneath: less than
                                        // --water-hull-cover of it over scenery), the scenery wholly under the water is left out. Through the water the
                                        // runtime showed the salvage ship's hull as a dark patch with a straight edge in the sea. A lagoon over its bed
                                        // (Besaid) is not open sea and keeps its bed
static float g_waterHullCover = 0.2f;   // --water-hull-cover f. Covered share of the outline: salvage deck 0.10, Besaid beach 0.27, Besaid lagoon 0.97
static float g_waterHorizon = 10.0f;    // --water-horizon k (10; 0 = the game's ring): a water mesh that is not flat and rings the flat sea (Besaid's horizon ring: a steep band at
                                        // the map's edge that the game fades in with vertex alpha to fake the distant sea) is replaced by the flat sea
                                        // carried on to k times its size: as real water the ring was a dark strip along the horizon
static float g_waterFloor = 50.0f;      // --water-floor d (50, chosen 13 Dec 2026; 0 = none): an opaque dark plane under flat water seen from above, d below it and below all scenery: open sea
                                        // has nothing under it, and the runtime's transmission (PSTR) then shows the sky through it (salvage deck)
static bool g_waterScroll = true;                       // --no-water-scroll: no UV scroll (the shader's o3.xy = v5 + cb68.xy x GlobalTime); the sheet is built every frame either way
static float g_waterRipple = 1.0f;                      // --water-ripple k: strength of the game's ripple normal map (0 = flat mirror)
// Seen from below (camera under a flat water sheet, inside its outline) the surface is a total internal reflection mirror of
// the sea bed outside a cone of about 49 degrees from straight up; Remix does this by itself. At the game's ripple strength
// the mirror breaks into flakes, because its ripple map is fine and the view grazes the surface (underwater battle off Besaid,
// capture 238682, 13 Dec 2026: 1.0 = a grey rippled ceiling, 0 = a clean mirror, 0.03 a wavy mirror of recognisable shapes).
// 0.03 chosen by the user from shots of 0, 0.03, 0.05, 0.1, 0.2 and 1.0 (13 Dec 2026).
static float g_waterRippleBelow = 0.03f;                // --water-ripple-below k: the ripple strength used while the camera is below
static int g_waterFlip = 1;                             // --water-flip 0|1: reverse the sheet's triangle winding. Remix takes the
                                                        // winding's front as the outside (air): the wrong way round the camera
                                                        // counts as under water and the sheet is a total-reflection mirror
static bool g_skyGround = true;      // --sky-ground 0: a sky-sized kind-2 draw that lies below the horizon stays a baked sky part (before 13 Dec 2026).
                                     // Besaid beach draws its main sand (seq 49 of capture 36347, 288 triangles, PS a879989d) with the uv-animation
                                     // shader and wider than kSkyExtent: as a sky part it was unlit and took no shadows (pale see-through wedges)
static const float kSkyExtent = 4000.0f;   // a draw wider than this (world units, ~10 cm) is sky dome / horizon layer

// ------------------------------------------------------------------ scene store
struct Shader { uint32_t id = 0; bool ps = false; uint64_t hash = 0; int32_t cbSize = -1, scene = -1, world = -1, worldView = -1, wvp = -1, viewProj = -1, bones = -1, bonesSize = 0, cloth = -1, lgtVec = -1, lgtClr = -1, alphaThr = -1; std::string inputs, binds; };
// Two variants of phyrewatershader.fx are water: the refracting one (ColorBuffer in t0; Submerged Ruins) and the one without
// refraction that lights the sheet from a cube map through two ripple normal maps (PS 40984f9084eb47b4, the sea of the
// Zanarkand intro; seen 12 Dec 2026 as a flat red sheet, drawn with its base texture and no ripples).
static bool IsWaterPs(const Shader* p) {
    if (!p || !p->ps || p->binds.find("NormalMapSampler:t") == std::string::npos) return false;
    return p->binds.find("ColorBuffer:t0") != std::string::npos ||
           (p->binds.find("NormalMap2Sampler:t") != std::string::npos && p->binds.find("CubeMapSampler:t") != std::string::npos);
}
static int BindSlot(const Shader* p, const char* name) {   // "name:tN" in the shader's bind list -> N, else -1
    if (!p) return -1;
    std::string k = std::string(name) + ":t"; size_t at = 0;
    while ((at = p->binds.find(k, at)) != std::string::npos) { if (at == 0 || p->binds[at - 1] == ' ') return atoi(p->binds.c_str() + at + k.size()); at++; }
    return -1;
}
struct Buf { uint32_t id = 0, ver = 0, bind = 0, usage = 0, size = 0; std::vector<uint8_t> data; };
struct Sub { uint32_t w, h, rowBytes, rows, size; };
struct Tex { uint32_t id = 0, w = 0, h = 0, mips = 0, arr = 0, fmt = 0, bind = 0, misc = 0; std::vector<Sub> subs; std::vector<uint8_t> data; };
struct Draw { CapDrawRec r; std::vector<uint8_t> vsCb, psCb; };

static uint32_t U32(const uint8_t* q) { uint32_t v; memcpy(&v, q, 4); return v; }

struct Scene {
    bool live = false;                    // live: buffers are kept at version 0 and patched in place
    uint32_t version = 3, frame = 0, bbw = 1280, bbh = 720;
    std::map<uint32_t, Shader> shaders;
    std::map<uint32_t, std::vector<LayoutElem>> layouts;
    std::map<std::pair<uint32_t, uint32_t>, Buf> bufs;
    std::map<std::pair<uint32_t, uint32_t>, Buf> dyn;    // live: (id, version) -> what that version holds, for DYNAMIC VB/IB
    std::map<uint32_t, uint32_t> dynLatest;              // live: id -> newest version
    std::map<uint32_t, Tex> texs;
    uint64_t patchBytes = 0, patches = 0, bufBytes = 0, texBytes = 0;

    void Clear() { shaders.clear(); layouts.clear(); bufs.clear(); dyn.clear(); dynLatest.clear(); texs.clear(); patchBytes = patches = bufBytes = texBytes = 0; }
    const Buf* FindBuf(uint32_t id, uint32_t ver) const {
        auto it = bufs.find({id, live ? 0u : ver});
        if (live && it != bufs.end() && it->second.usage == 2) {   // dynamic: the contents of exactly that version (may be partial)
            auto v = dyn.find({id, ver});
            return v == dyn.end() ? nullptr : &v->second;
        }
        return it == bufs.end() || it->second.data.size() < it->second.size ? nullptr : &it->second;   // no contents = missing
    }
    // A resource record. Returns false if the record is not a resource record or is malformed.
    bool Apply(uint32_t type, const uint8_t* q, uint32_t size) {
        if (type == REC_SHADER) {
            const int nOff = SO_COUNT;
            if (size < 16 + 4 * nOff + 8) return false;
            Shader s; s.id = U32(q); s.ps = U32(q + 4) != 0; memcpy(&s.hash, q + 8, 8);
            int32_t o[SO_COUNT]; memcpy(o, q + 16, 4 * nOff);
            s.cbSize = o[SO_CBSIZE]; s.scene = o[SO_SCENE]; s.world = o[SO_WORLD]; s.worldView = o[SO_WORLDVIEW]; s.wvp = o[SO_WVP]; s.viewProj = o[SO_VIEWPROJ];
            s.bones = o[SO_BONES]; s.bonesSize = o[SO_BONESSIZE]; s.cloth = o[SO_CLOTHWORLD]; s.lgtVec = o[SO_LGTMATVEC]; s.lgtClr = o[SO_LGTMATCLR]; s.alphaThr = o[SO_ALPHATHRESHOLD];
            const uint8_t* r = q + 16 + 4 * nOff; const uint8_t* end = q + size;
            uint32_t l = U32(r); if (r + 4 + l + 4 > end) return false; s.inputs.assign((const char*)r + 4, l); r += 4 + l;
            l = U32(r); if (r + 4 + l > end) return false; s.binds.assign((const char*)r + 4, l);
            shaders[s.id] = s;
        } else if (type == REC_LAYOUT) {
            if (size < 8) return false;
            uint32_t id = U32(q), cnt = U32(q + 4);
            if (8 + (uint64_t)cnt * sizeof(LayoutElem) > size) return false;
            std::vector<LayoutElem> v(cnt); memcpy(v.data(), q + 8, cnt * sizeof(LayoutElem)); layouts[id] = v;
        } else if (type == REC_BUFFER) {
            if (size < 24) return false;
            Buf b; b.id = U32(q); b.ver = live ? 0 : U32(q + 4); b.bind = U32(q + 8); b.usage = U32(q + 12); b.size = U32(q + 16);
            uint32_t ds = U32(q + 20); if (24 + (uint64_t)ds > size) return false;
            b.data.assign(q + 24, q + 24 + ds); bufBytes += ds;
            bufs[{b.id, b.ver}] = std::move(b);
        } else if (type == REC_BUFFER_PATCH) {
            if (size < 20) return false;
            uint32_t id = U32(q), ver = U32(q + 4), off = U32(q + 8), n = U32(q + 12), flags = U32(q + 16);
            if (20 + (uint64_t)n > size) return false;
            auto it = bufs.find({id, 0u}); if (it == bufs.end()) return true;   // unknown buffer (created before we connected)
            Buf& b = it->second;
            if ((uint64_t)off + n > b.size) return false;
            patchBytes += n; patches++;
            if (b.usage == 2) {   // dynamic: per-version contents
                auto key = std::make_pair(id, ver);
                auto v = dyn.find(key);
                if (v == dyn.end()) {
                    Buf nb; nb.id = id; nb.ver = ver; nb.bind = b.bind; nb.usage = 2; nb.size = b.size;
                    auto last = dynLatest.find(id);
                    if (!(flags & PATCH_DISCARD) && last != dynLatest.end()) { auto pv = dyn.find({id, last->second}); if (pv != dyn.end()) nb.data = pv->second.data; }
                    v = dyn.emplace(key, std::move(nb)).first;
                    dynLatest[id] = ver;
                    while (!dyn.empty()) {   // keep the newest 512 versions of this buffer
                        auto first = dyn.lower_bound({id, 0u});
                        if (first == dyn.end() || first->first.first != id || first->first.second + 512 >= ver) break;
                        dyn.erase(first);
                    }
                }
                if (v->second.data.size() < (size_t)off + n) v->second.data.resize((size_t)off + n, 0);
                memcpy(v->second.data.data() + off, q + 20, n);
                return true;
            }
            if (b.data.size() < b.size) b.data.resize(b.size, 0);
            memcpy(b.data.data() + off, q + 20, n);
        } else if (type == REC_TEXTURE) {
            if (size < 36) return false;
            Tex t; t.id = U32(q); t.w = U32(q + 4); t.h = U32(q + 8); t.mips = U32(q + 12); t.arr = U32(q + 16); t.fmt = U32(q + 20);
            t.bind = U32(q + 24); t.misc = U32(q + 28); uint32_t ns = U32(q + 32);
            if (36 + (uint64_t)ns * 20 > size) return false;
            const uint8_t* r = q + 36; size_t total = 0;
            for (uint32_t i = 0; i < ns; i++) { Sub s; memcpy(&s, r, 20); r += 20; t.subs.push_back(s); total += s.size; }
            if ((r - q) + total > size) return false;
            t.data.assign(r, r + total); texBytes += total; texs[t.id] = std::move(t);
        } else return false;
        return true;
    }
    static bool ParseDraw(const uint8_t* q, uint32_t size, Draw& dr) {
        if (size < sizeof(CapDrawRec)) return false;
        memcpy(&dr.r, q, sizeof(CapDrawRec));
        if (sizeof(CapDrawRec) + (uint64_t)dr.r.vsCbSize + dr.r.psCbSize > size) return false;
        const uint8_t* r = q + sizeof(CapDrawRec);
        dr.vsCb.assign(r, r + dr.r.vsCbSize); r += dr.r.vsCbSize; dr.psCb.assign(r, r + dr.r.psCbSize);
        return true;
    }
    const Shader* VS(const Draw& d) const { auto it = shaders.find(d.r.vsId); return it == shaders.end() ? nullptr : &it->second; }
    const Shader* PS(const Draw& d) const { auto it = shaders.find(d.r.psId); return it == shaders.end() ? nullptr : &it->second; }
    bool IsMain3D(const Draw& d) const {
        const Shader* v = VS(d);
        return v && v->scene >= 0 && d.r.hasDsv && d.r.rtW == bbw && d.r.rtH == bbh && (d.r.kind == 0 || d.r.kind == 2) && d.r.topo == 4 && UiKind(d) != 2;
    }
    // Additive effects of the main pass (vfxadditiveshader.fx: campfire flames, embers, sparkles): no scene struct, World +
    // WorldViewProjection, effect texture in t1 (t0 = depth for soft particles). PS: a = tex.a * 2 COLOR0.a,
    // rgb = a * min(tex.rgb * 2 COLOR0.rgb, 1), blended ONE/ONE or SRC_ALPHA/ONE.
    // A blended effect draw on a plane fixed to the camera (the FINAL FANTASY X logo of the intro): the hook puts it into the
    // 2D layer (UiCameraPlane in ui.inc, same test), so with a layer from the game it is not an effect of the host's.
    bool CameraPlane(const Draw& d) const {
        const Shader* v = VS(d);
        if (!v || v->scene >= 0 || v->wvp < 0 || v->wvp + 64 > (int)d.vsCb.size() || !d.r.blendEnable) return false;
        const float* M = (const float*)(d.vsCb.data() + v->wvp);
        const float s = std::max(std::max(fabsf(M[0]), fabsf(M[5])), 1e-9f) * 1e-4f;
        return fabsf(M[1]) < s && fabsf(M[2]) < s && fabsf(M[4]) < s && fabsf(M[6]) < s && fabsf(M[12]) < s && fabsf(M[13]) < s && fabsf(M[15]) > 1e-3f;
    }
    // More of the vfx family (12 Dec 2026, the salvage ship's deck). What the host does not draw stays in the game's 2D layer, which
    // is laid over the path-traced picture without depth: the save sphere showed in front of the rail before it, the searchlight
    // beams and lamp glows over everything. The hook has the same test (UiFxBlendOk in ui.inc): keep the two alike.
    //   2bf88749 vfxshapeshader: dcd859b2's math; ONE/ONE, or premultiplied ONE/INV_SRC_ALPHA (drawn additive: no darkening)
    //   3ebaabd4 vfxshapeshader: b08d6ba0's math; SRC_ALPHA/ONE only (SRC_ALPHA/INV_SRC_ALPHA stays in the layer)
    //   de0115bf, 7e584a6c: untextured, rgb = 2 COLOR.a COLOR.rgb (the VS premultiplies), a = COLOR.a; ONE/ONE (7e584a6c also premultiplied)
    static bool FxNoTex(uint64_t ps) { return ps == 0xde0115bfc88fc6d3ULL || ps == 0x7e584a6cb520a0c0ULL; }
    static bool FxMoreBlend(uint64_t ps, uint32_t src, uint32_t dst) {
        if (ps == 0x2bf8874965d39ec7ULL || ps == 0x7e584a6cb520a0c0ULL) return src == 2 && (dst == 2 || dst == 6);
        if (ps == 0x3ebaabd4be0633b4ULL) return src == 5 && dst == 2;
        return ps == 0xde0115bfc88fc6d3ULL && src == 2 && dst == 2;
    }
    bool IsEffect(const Draw& d) const {
        const Shader* v = VS(d); const Shader* p = PS(d);
        if (!v || !p || v->scene >= 0 || v->world < 0 || !d.r.blendEnable || !d.r.hasDsv || d.r.rtW != bbw || d.r.rtH != bbh) return false;
        if (!(d.r.kind == 0 || d.r.kind == 2) || d.r.topo != 4) return false;
        if (g_uiFromGame && CameraPlane(d)) return false;
        if (p->hash == 0xdcd859b2e33c28a2ULL || p->hash == 0xb08d6ba085560253ULL) return true;
        if (g_fxMore && FxMoreBlend(p->hash, d.r.srcBlend, d.r.destBlend)) return true;
        // the comets' ribbons at 1000 (VS fa99e5d0: o1 = 2 COLOR, depth test off): vfxetnbledingzwritenclipshader 50411134
        // (same math as dcd859b2, ONE/ONE) and vfxnoiseblurshaderadditive dc8d087b (tex x 2 COLOR, SRC_ALPHA/ONE)
        if (p->hash == 0x5041113418efdc4aULL || p->hash == 0xdc8d087b034b49f9ULL) return true;
        // vfxdefaultshader a377bbac (tex x 2 COLOR, SRC_ALPHA / INV_SRC_ALPHA, soft particles): the Submerged Ruins' fog banks,
        // 144 billboards ~286 wide standing on the water, alpha 0..0.23 rising and falling. Drawn additive (see MakeFxMesh).
        if (g_fogBanks && p->hash == 0xa377bbac22c47c36ULL && d.r.srcBlend == 5 && d.r.destBlend == 6) return true;
        // vfxdefaultshader (premultiplied ONE / INV_SRC_ALPHA, same colour math): the sunset glow sheets. Drawn additive
        // (their darkening part is lost); --no-glow-sheets to skip. Orthographic ones are the overlay (IsUI).
        return g_glowSheets && p->hash == 0xa7f564f9729de741ULL && !IsUI(d);
    }
    // 2D overlay (intro credits, logos): VS 701 / PS 713 (a7f564f9729de741) with an orthographic WorldViewProjection
    // (row 3 = 0 0 0 1), glyph quads from a font atlas in t1, premultiplied blend, drawn last onto the backbuffer.
    // Kinds: 1 vfxdefault glyphs (credits; texture t1), 2 phyreprerenderedshader quad with orthographic WVP (FFX logo at
    // boot, 2048^2 BC1 layers; texture t0; has a scene struct, so it must not count as a 3D draw), 3 the engine's 2D sprite
    // VS 96a928ed381d65c1 (boot auto-save notice: one RGBA8 glyph texture per quad in t0; cb0 "para": pixel = c0/c1 . pos,
    // uv = c3/c4 . pos, NDC = c5/c6 . pixel + c7, colour = PS cb0[0]).
    int UiKind(const Draw& d) const {
        const Shader* v = VS(d); const Shader* p = PS(d);
        if (!v || !p || !d.r.blendEnable || d.r.rtW != bbw || d.r.rtH != bbh) return 0;
        if (!(d.r.kind == 0 || d.r.kind == 2) || d.r.topo != 4) return 0;
        if (v->hash == 0x96a928ed381d65c1ULL) return d.vsCb.size() >= 128 ? 3 : 0;
        int kind = p->hash == 0xa7f564f9729de741ULL && v->scene < 0 ? 1 : v->hash == 0x09d9c35315771609ULL ? 2 : 0;
        if (!kind || v->wvp < 0 || v->wvp + 64 > (int)d.vsCb.size()) return 0;
        const float* M = (const float*)(d.vsCb.data() + v->wvp);
        return fabsf(M[12]) < 1e-6f && fabsf(M[13]) < 1e-6f && fabsf(M[14]) < 1e-6f && fabsf(M[15] - 1) < 1e-6f ? kind : 0;
    }
    bool IsUI(const Draw& d) const { return UiKind(d) != 0; }
};

static bool LoadCapture(const char* path, Scene& sc, std::vector<Draw>& draws) {
    FILE* f = fopen(path, "rb"); if (!f) return false;
    _fseeki64(f, 0, SEEK_END); long long n = _ftelli64(f); _fseeki64(f, 0, SEEK_SET);
    std::vector<uint8_t> d((size_t)n); fread(d.data(), 1, d.size(), f); fclose(f);
    const uint8_t* p = d.data(); const uint8_t* end = p + d.size();
    if (n < 20 || U32(p) != FFXC_MAGIC) return false;
    sc.version = U32(p + 4); sc.frame = U32(p + 8); sc.bbw = U32(p + 12); sc.bbh = U32(p + 16); p += 20;
    if (sc.version < 3) { Log("capture version %u is too old (need 3): recapture it", sc.version); return false; }
    while (p + 8 <= end) {
        uint32_t type = U32(p), size = U32(p + 4); p += 8;
        const uint8_t* q = p; p += size;
        if (p > end) break;
        if (type == REC_DRAW) { Draw dr; if (Scene::ParseDraw(q, size, dr)) draws.push_back(std::move(dr)); }
        else sc.Apply(type, q, size);
    }
    return true;
}

// ------------------------------------------------------------------ vertex decode
static float Half(uint16_t h) {
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023, f;
    if (e == 0) { if (m == 0) f = s << 31; else { e = 127 - 15 + 1; while (!(m & 1024)) { m <<= 1; e--; } m &= 1023; f = (s << 31) | (e << 23) | (m << 13); } }
    else if (e == 31) f = (s << 31) | 0x7f800000 | (m << 13);
    else f = (s << 31) | ((e - 15 + 127) << 23) | (m << 13);
    float r; memcpy(&r, &f, 4); return r;
}
struct Attr { const uint8_t* data = nullptr; size_t size = 0; uint32_t stride = 0, off = 0, fmt = 0; bool ok = false; };

static Attr FindAttr(const Scene& c, const Draw& d, const char* sem, uint32_t idx, bool* missing = nullptr) {
    Attr a; auto lit = c.layouts.find(d.r.layoutId); if (lit == c.layouts.end()) return a;
    for (auto& e : lit->second) {
        if (_stricmp(e.sem, sem) != 0 || e.semIdx != idx || e.slot >= 8) continue;
        const Buf* b = c.FindBuf(d.r.vb[e.slot], d.r.vbVer[e.slot]);
        if (!b) { if (missing) *missing = true; return a; }
        a.data = b->data.data(); a.size = b->data.size(); a.stride = d.r.stride[e.slot]; a.off = d.r.vbOff[e.slot] + e.off; a.fmt = e.fmt; a.ok = a.stride > 0;
        return a;
    }
    return a;
}
static bool Fetch(const Attr& a, uint32_t v, float o[4]) {
    o[0] = o[1] = o[2] = 0; o[3] = 1;
    size_t p = (size_t)v * a.stride + a.off;
    auto f32 = [&](int n) { if (p + 4 * n > a.size) return false; memcpy(o, a.data + p, 4 * n); return true; };
    auto get = [&](size_t q) { return a.data[q]; };
    switch (a.fmt) {
    case 2: return f32(4);
    case 6: return f32(3);
    case 16: return f32(2);
    case 41: return f32(1);
    case 10: case 34: { int n = a.fmt == 10 ? 4 : 2; if (p + 2 * n > a.size) return false; for (int i = 0; i < n; i++) { uint16_t h; memcpy(&h, a.data + p + 2 * i, 2); o[i] = Half(h); } return true; }
    case 30: case 32: if (p + 4 > a.size) return false; for (int i = 0; i < 4; i++) o[i] = a.fmt == 32 ? (float)(int8_t)get(p + i) : (float)get(p + i); return true;
    case 28: if (p + 4 > a.size) return false; for (int i = 0; i < 4; i++) o[i] = get(p + i) / 255.0f; return true;
    case 87: if (p + 4 > a.size) return false; o[0] = get(p + 2) / 255.0f; o[1] = get(p + 1) / 255.0f; o[2] = get(p) / 255.0f; o[3] = get(p + 3) / 255.0f; return true;
    case 31: if (p + 4 > a.size) return false; for (int i = 0; i < 4; i++) o[i] = std::max(-1.0f, (int8_t)get(p + i) / 127.0f); return true;
    case 13: case 37: { int n = a.fmt == 13 ? 4 : 2; if (p + 2 * n > a.size) return false; for (int i = 0; i < n; i++) { int16_t s; memcpy(&s, a.data + p + 2 * i, 2); o[i] = std::max(-1.0f, s / 32767.0f); } return true; }
    case 11: case 35: { int n = a.fmt == 11 ? 4 : 2; if (p + 2 * n > a.size) return false; for (int i = 0; i < n; i++) { uint16_t s; memcpy(&s, a.data + p + 2 * i, 2); o[i] = s / 65535.0f; } return true; }
    default: return false;
    }
}

// ------------------------------------------------------------------ DDS
static int g_texMips = 99;   // --tex-mips n: write at most n mips (1 = mip 0 only; probe for blurry textures)
// Scale a block-compressed colour block's endpoints (RGB565) by k: every texel scales by k (clamped), in the texture's
// own (gamma) space, as the game's shaders do. BC1 keeps its mode: when the endpoint order flips the endpoints swap and
// the indices are remapped; equal endpoints in a 4-colour block select endpoint 0 everywhere.
static void ScaleColorBlock(uint8_t* b, float k, bool bc1) {
    uint16_t c0, c1; uint32_t ix; memcpy(&c0, b, 2); memcpy(&c1, b + 2, 2); memcpy(&ix, b + 4, 4);
    auto sc = [k](uint16_t c) {
        uint32_t r = std::min(31L, lroundf((c >> 11) * k)), g = std::min(63L, lroundf(((c >> 5) & 63) * k)), bl = std::min(31L, lroundf((c & 31) * k));
        return (uint16_t)(r << 11 | g << 5 | bl);
    };
    uint16_t n0 = sc(c0), n1 = sc(c1);
    if (bc1) {
        bool four = c0 > c1;
        if (four) {
            if (n0 < n1) { std::swap(n0, n1); ix ^= 0x55555555u; }                  // palette 0<->1, 2<->3
            else if (n0 == n1) ix = 0;
        } else if (n0 > n1) {                                                       // 3-colour + transparent: 0<->1 only
            std::swap(n0, n1); uint32_t o = 0;
            for (int i = 0; i < 16; i++) { uint32_t v = ix >> (2 * i) & 3; if (v < 2) v ^= 1; o |= v << (2 * i); }
            ix = o;
        }
    }
    memcpy(b, &n0, 2); memcpy(b + 2, &n1, 2); memcpy(b + 4, &ix, 4);
}
static bool ScaleTexData(const Tex& t, float k, std::vector<uint8_t>& out) {
    out = t.data;
    switch (t.fmt) {
    case 71: case 72: for (size_t o = 0; o + 8 <= out.size(); o += 8) ScaleColorBlock(&out[o], k, true); return true;
    case 74: case 75: case 77: case 78: for (size_t o = 0; o + 16 <= out.size(); o += 16) ScaleColorBlock(&out[o + 8], k, false); return true;
    case 28: case 29: case 87: case 91:
        for (size_t o = 0; o + 4 <= out.size(); o += 4) for (int c = 0; c < 3; c++) out[o + c] = (uint8_t)std::min(255L, lroundf(out[o + c] * k));
        return true;
    default: return false;
    }
}
static bool WriteDds(const std::wstring& path, const Tex& t, float scale = 1.0f) {
    uint32_t fourcc = 0, flagsPf = 0, bits = 0, rm = 0, gm = 0, bm = 0, am = 0;
    switch (t.fmt) {
    case 71: case 72: fourcc = '1TXD'; break;                // BC1 'DXT1'
    case 74: case 75: fourcc = '3TXD'; break;                // BC2 'DXT3'
    case 77: case 78: fourcc = '5TXD'; break;                // BC3 'DXT5'
    case 80: fourcc = '1ITA'; break;                         // BC4 'ATI1'
    case 83: fourcc = '2ITA'; break;                         // BC5 'ATI2'
    case 28: case 29: flagsPf = 0x41; bits = 32; rm = 0xff; gm = 0xff00; bm = 0xff0000; am = 0xff000000; break;
    case 87: case 91: flagsPf = 0x41; bits = 32; rm = 0xff0000; gm = 0xff00; bm = 0xff; am = 0xff000000; break;
    default: return false;
    }
    if (t.subs.empty()) return false;
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return true;   // name = content hash: already written
    FILE* f = _wfopen(path.c_str(), L"wb"); if (!f) return false;
    uint32_t mips = std::min<uint32_t>(std::min<uint32_t>(t.mips, (uint32_t)t.subs.size()), (uint32_t)g_texMips);
    uint32_t h[32] = {};
    h[0] = 124; h[1] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | (fourcc ? 0x80000 : 0x8);
    h[2] = t.h; h[3] = t.w; h[4] = fourcc ? t.subs[0].size : t.subs[0].rowBytes; h[6] = mips;
    h[18] = 32; h[19] = fourcc ? 0x4 : flagsPf; h[20] = fourcc; h[21] = bits; h[22] = rm; h[23] = gm; h[24] = bm; h[25] = am;
    h[26] = 0x1000 | (mips > 1 ? 0x400008 : 0);
    fwrite("DDS ", 1, 4, f); fwrite(h, 4, 31, f);
    std::vector<uint8_t> scaled; const uint8_t* src = t.data.data();
    if (scale != 1.0f && ScaleTexData(t, scale, scaled)) src = scaled.data();
    size_t off = 0;
    for (uint32_t m = 0; m < mips; m++) { fwrite(src + off, 1, t.subs[m].size, f); off += t.subs[m].size; }
    fclose(f);
    return true;
}

// Effect bake helpers. BakeLevel: emission levels of baked effect pieces, 0.25 x 2^(L/2) for L = 0..15 (0.25 .. 45).
static float BakeLevel(uint32_t L) { return 0.25f * powf(2.0f, 0.5f * (float)L); }
// One small mip of a texture decoded to float RGBA (BC1/2/3, RGBA8/BGRA8), for evaluating effect draws on the CPU.
struct DecTex { uint32_t w = 0, h = 0; std::vector<float> px; };
// Alpha-weighted box filter (f x f): rgb = sum(rgb a) / sum(a), a = mean(a). Effect colour without single-texel speckle hue.
static DecTex AlphaWeighted(const DecTex& d, uint32_t f) {
    DecTex o; o.w = std::max(1u, d.w / f); o.h = std::max(1u, d.h / f); o.px.assign((size_t)o.w * o.h * 4, 0.0f);
    for (uint32_t y = 0; y < o.h; y++) for (uint32_t x = 0; x < o.w; x++) {
        double acc[4] = {0, 0, 0, 0}; uint32_t n = 0;
        for (uint32_t yy = y * f; yy < std::min(d.h, (y + 1) * f); yy++) for (uint32_t xx = x * f; xx < std::min(d.w, (x + 1) * f); xx++) {
            const float* q = &d.px[((size_t)yy * d.w + xx) * 4]; for (int k = 0; k < 3; k++) acc[k] += q[k] * q[3]; acc[3] += q[3]; n++; }
        float* r = &o.px[((size_t)y * o.w + x) * 4];
        for (int k = 0; k < 3; k++) r[k] = acc[3] > 1e-6 ? (float)(acc[k] / acc[3]) : 0.0f;
        r[3] = n ? (float)(acc[3] / n) : 0.0f;
    }
    return o;
}
static bool DecodeMip(const Tex& t, uint32_t maxW, DecTex& out, int mipIndex = -1) {   // mipIndex >= 0: that mip
    if (t.subs.empty()) return false;
    size_t off = 0; uint32_t m = 0;
    if (mipIndex >= 0) { if (mipIndex >= (int)t.subs.size()) return false; while ((int)m < mipIndex) { off += t.subs[m].size; m++; } }
    else while (m + 1 < t.subs.size() && t.subs[m].w > maxW) { off += t.subs[m].size; m++; }
    const Sub& s = t.subs[m];
    if (off + s.size > t.data.size() || !s.w || !s.h) return false;
    const uint8_t* p = t.data.data() + off;
    out.w = s.w; out.h = s.h; out.px.assign((size_t)s.w * s.h * 4, 0.0f);
    auto put = [&](uint32_t x, uint32_t y, float r, float g, float b, float a) {
        if (x >= out.w || y >= out.h) return; float* o = &out.px[((size_t)y * out.w + x) * 4]; o[0] = r; o[1] = g; o[2] = b; o[3] = a; };
    auto c565 = [](uint16_t c, float* o) { o[0] = ((c >> 11) & 31) / 31.0f; o[1] = ((c >> 5) & 63) / 63.0f; o[2] = (c & 31) / 31.0f; };
    bool bc1 = t.fmt == 71 || t.fmt == 72, bc2 = t.fmt == 74 || t.fmt == 75, bc3 = t.fmt == 77 || t.fmt == 78;
    if (bc1 || bc2 || bc3) {
        uint32_t bw = (s.w + 3) / 4, bh = (s.h + 3) / 4, bs = bc1 ? 8 : 16;
        if ((size_t)bw * bh * bs > s.size) return false;
        for (uint32_t i = 0; i < bw * bh; i++) {
            const uint8_t* b = p + (size_t)i * bs;
            float alpha[16];
            if (bc2) for (int k = 0; k < 16; k++) alpha[k] = ((b[k / 2] >> ((k & 1) * 4)) & 15) / 15.0f;
            else if (bc3) {
                float a0 = b[0] / 255.0f, a1 = b[1] / 255.0f, pal[8] = {a0, a1};
                if (b[0] > b[1]) for (int k = 1; k < 7; k++) pal[k + 1] = ((7 - k) * a0 + k * a1) / 7.0f;
                else { for (int k = 1; k < 5; k++) pal[k + 1] = ((5 - k) * a0 + k * a1) / 5.0f; pal[6] = 0; pal[7] = 1; }
                uint64_t bits = 0; for (int k = 0; k < 6; k++) bits |= (uint64_t)b[2 + k] << (8 * k);
                for (int k = 0; k < 16; k++) alpha[k] = pal[(bits >> (3 * k)) & 7];
            } else for (int k = 0; k < 16; k++) alpha[k] = 1;
            const uint8_t* c = bc1 ? b : b + 8;
            uint16_t e0 = (uint16_t)(c[0] | c[1] << 8), e1 = (uint16_t)(c[2] | c[3] << 8);
            float col[4][3]; c565(e0, col[0]); c565(e1, col[1]);
            bool four = !bc1 || e0 > e1;
            for (int ch = 0; ch < 3; ch++) {
                col[2][ch] = four ? (2 * col[0][ch] + col[1][ch]) / 3 : (col[0][ch] + col[1][ch]) / 2;
                col[3][ch] = four ? (col[0][ch] + 2 * col[1][ch]) / 3 : 0;
            }
            uint32_t ix = c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24;
            uint32_t bx = (i % bw) * 4, by = (i / bw) * 4;
            for (int k = 0; k < 16; k++) {
                int ci = (ix >> (2 * k)) & 3; float a = alpha[k]; if (bc1 && !four && ci == 3) a = 0;
                put(bx + (k & 3), by + (k >> 2), col[ci][0], col[ci][1], col[ci][2], a);
            }
        }
        return true;
    }
    if (t.fmt == 28 || t.fmt == 29 || t.fmt == 87 || t.fmt == 91) {
        bool bgr = t.fmt == 87 || t.fmt == 91;
        if ((size_t)s.rowBytes * (s.h - 1) + (size_t)s.w * 4 > s.size) return false;
        for (uint32_t y = 0; y < s.h; y++) for (uint32_t x = 0; x < s.w; x++) {
            const uint8_t* q = p + (size_t)y * s.rowBytes + x * 4;
            put(x, y, q[bgr ? 2 : 0] / 255.0f, q[1] / 255.0f, q[bgr ? 0 : 2] / 255.0f, q[3] / 255.0f);
        }
        return true;
    }
    return false;
}
// Bilinear sample; uv outside [0, 1] wraps, the edge texels clamp.

// Emission mask of an effect texture for the baked pieces: colour white, alpha = tex.a x max(tex.rgb), every mip, as
// uncompressed BGRA8. Remix emits an emissive-blend surface's albedo (x the emissive constant), and the instance's texture
// stage multiplies in the vertex colour (the piece's hue): additive sprites keep their shape in the colour (alpha 1, black
// outside: their quads showed as squares with alpha alone), glitter sheets in the alpha; this mask covers both.
static bool g_fxMaskLinear = false, g_fxMaskOneMip = false;   // --fx-mask-one-mip: no mip chain (test)   // --fx-mask-linear: mask alpha = tex.a x max rgb (else its square root)
static bool WriteMaskDds(const std::wstring& path, const Tex& t) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return true;   // name = content hash
    std::vector<DecTex> mips;
    for (size_t k = 0; k < t.subs.size(); k++) {
        DecTex d; if (!DecodeMip(t, 0, d, (int)k) || d.w != t.subs[k].w || d.h != t.subs[k].h) break;   // by index: 512 x 2048 ends 1 x 4, 1 x 2, 1 x 1
        mips.push_back(std::move(d));
        if (g_fxMaskOneMip) break;
    }
    if (mips.empty()) return false;
    FILE* f = _wfopen(path.c_str(), L"wb"); if (!f) return false;
    uint32_t h[31] = {};
    h[0] = 124; h[1] = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | 0x20000; h[2] = mips[0].h; h[3] = mips[0].w; h[4] = mips[0].w * 4; h[6] = (uint32_t)mips.size();
    h[18] = 32; h[19] = 0x41; h[21] = 32; h[22] = 0xff0000; h[23] = 0xff00; h[24] = 0xff; h[25] = 0xff000000;
    h[26] = 0x1000 | (mips.size() > 1 ? 0x400008 : 0);
    fwrite("DDS ", 1, 4, f); fwrite(h, 4, 31, f);
    std::vector<uint8_t> row;
    for (const DecTex& d : mips) {
        row.resize((size_t)d.w * 4);
        for (uint32_t y = 0; y < d.h; y++) {
            for (uint32_t x = 0; x < d.w; x++) {
                const float* q = &d.px[((size_t)y * d.w + x) * 4];
                float a = std::max(0.0f, q[3] * std::max(q[0], std::max(q[1], q[2]))); if (!g_fxMaskLinear) a = sqrtf(a);
                uint8_t* o = &row[(size_t)x * 4]; o[0] = o[1] = o[2] = 255; o[3] = (uint8_t)std::min(255.0f, std::max(0.0f, a * 255.0f + 0.5f));
            }
            fwrite(row.data(), 1, row.size(), f);
        }
    }
    fclose(f);
    return true;
}
static void SampleTex(const DecTex& d, float u, float v, float o[4]) {
    if (u < 0 || u > 1) u -= floorf(u);
    if (v < 0 || v > 1) v -= floorf(v);
    float x = u * d.w - 0.5f, y = v * d.h - 0.5f;
    int x0 = (int)floorf(x), y0 = (int)floorf(y); float fx = x - x0, fy = y - y0;
    auto at = [&](int xx, int yy) { xx = std::min(std::max(xx, 0), (int)d.w - 1); yy = std::min(std::max(yy, 0), (int)d.h - 1); return &d.px[((size_t)yy * d.w + xx) * 4]; };
    const float *a = at(x0, y0), *b = at(x0 + 1, y0), *c = at(x0, y0 + 1), *e = at(x0 + 1, y0 + 1);
    for (int k = 0; k < 4; k++) o[k] = (a[k] * (1 - fx) + b[k] * fx) * (1 - fy) + (c[k] * (1 - fx) + e[k] * fx) * fy;
}

// Alpha-weighted average colour of a texture (one small mip): sum(rgb * a) / sum(a). Additive effects multiply their
// texture rgb by alpha; the effect material can only carry a constant emissive colour, so this tints it per texture.
static bool TexTint(const Tex& t, float out[3]) {
    out[0] = out[1] = out[2] = 1;
    if (t.subs.empty()) return false;
    size_t off = 0; uint32_t m = 0;
    while (m + 1 < t.subs.size() && t.subs[m].w > 64) { off += t.subs[m].size; m++; }
    const Sub& s = t.subs[m];
    if (off + s.size > t.data.size()) return false;
    const uint8_t* p = t.data.data() + off;
    double acc[3] = {0, 0, 0}, aw = 0;
    auto add = [&](float r, float g, float b, float a) { acc[0] += r * a; acc[1] += g * a; acc[2] += b * a; aw += a; };
    auto c565 = [](uint16_t c, float* o) { o[0] = ((c >> 11) & 31) / 31.0f; o[1] = ((c >> 5) & 63) / 63.0f; o[2] = (c & 31) / 31.0f; };
    bool bc1 = t.fmt == 71 || t.fmt == 72, bc2 = t.fmt == 74 || t.fmt == 75, bc3 = t.fmt == 77 || t.fmt == 78;
    if (bc1 || bc2 || bc3) {
        uint32_t bw = (s.w + 3) / 4, bh = (s.h + 3) / 4, bs = bc1 ? 8 : 16;
        if ((size_t)bw * bh * bs > s.size) return false;
        for (uint32_t i = 0; i < bw * bh; i++) {
            const uint8_t* b = p + (size_t)i * bs;
            float alpha[16];
            if (bc2) for (int k = 0; k < 16; k++) alpha[k] = ((b[k / 2] >> ((k & 1) * 4)) & 15) / 15.0f;
            else if (bc3) {
                float a0 = b[0] / 255.0f, a1 = b[1] / 255.0f, pal[8] = {a0, a1};
                if (b[0] > b[1]) for (int k = 1; k < 7; k++) pal[k + 1] = ((7 - k) * a0 + k * a1) / 7.0f;
                else { for (int k = 1; k < 5; k++) pal[k + 1] = ((5 - k) * a0 + k * a1) / 5.0f; pal[6] = 0; pal[7] = 1; }
                uint64_t bits = 0; for (int k = 0; k < 6; k++) bits |= (uint64_t)b[2 + k] << (8 * k);
                for (int k = 0; k < 16; k++) alpha[k] = pal[(bits >> (3 * k)) & 7];
            } else for (int k = 0; k < 16; k++) alpha[k] = 1;
            const uint8_t* c = bc1 ? b : b + 8;
            uint16_t e0 = (uint16_t)(c[0] | c[1] << 8), e1 = (uint16_t)(c[2] | c[3] << 8);
            float col[4][3]; c565(e0, col[0]); c565(e1, col[1]);
            bool four = !bc1 || e0 > e1;
            for (int ch = 0; ch < 3; ch++) {
                col[2][ch] = four ? (2 * col[0][ch] + col[1][ch]) / 3 : (col[0][ch] + col[1][ch]) / 2;
                col[3][ch] = four ? (col[0][ch] + 2 * col[1][ch]) / 3 : 0;
            }
            uint32_t idx = c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24;
            for (int k = 0; k < 16; k++) {
                int ci = (idx >> (2 * k)) & 3;
                float a = alpha[k]; if (bc1 && !four && ci == 3) a = 0;
                add(col[ci][0], col[ci][1], col[ci][2], a);
            }
        }
    } else if (t.fmt == 28 || t.fmt == 29 || t.fmt == 87 || t.fmt == 91) {
        bool bgr = t.fmt == 87 || t.fmt == 91;
        for (uint32_t y = 0; y < s.h; y++) for (uint32_t x = 0; x < s.w; x++) {
            const uint8_t* q = p + (size_t)y * s.rowBytes + x * 4;
            if ((size_t)(q - p) + 4 > s.size) break;
            add((bgr ? q[2] : q[0]) / 255.0f, q[1] / 255.0f, (bgr ? q[0] : q[2]) / 255.0f, q[3] / 255.0f);
        }
    } else return false;
    if (aw <= 0) { out[0] = out[1] = out[2] = 0; return true; }
    for (int ch = 0; ch < 3; ch++) out[ch] = (float)(acc[ch] / aw);
    return true;
}

// ------------------------------------------------------------------ draw -> Remix input
struct DrawMeta {
    const Shader* vs = nullptr; bool skinned = false, vertexColor = false;
    int mode = 0, alphaRef = 0;   // mode bit0 alpha blend, bit1 emissive sky, bit2 additive effect (AlphaEmissive)
    uint32_t tex = 0; float xf[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    float scl[3] = {1, 1, 1};   // column scales taken out of xf (static draws): world = xf . (scl * P)
};
static void GetMeta(const Scene& sc, const Draw& d, DrawMeta& m, bool effect = false) {
    m.vs = sc.VS(d); m.skinned = m.vs->bones >= 0; m.tex = d.r.srv[0];
    m.mode = d.r.blendEnable ? 1 : 0;
    if (effect) {
        m.skinned = false; m.tex = d.r.srv[1]; m.mode = 4;   // t1 (t0: depth for soft particles) ...
        const Shader* ps = sc.PS(d);                         // ... but the comet ribbon shaders sample t0
        if (ps && (ps->hash == 0x5041113418efdc4aULL || ps->hash == 0xdc8d087b034b49f9ULL)) m.tex = d.r.srv[0];
        if (ps && Scene::FxNoTex(ps->hash)) m.tex = 0;   // untextured: white
        if (m.vs->world >= 0 && m.vs->world + 48 <= (int)d.vsCb.size()) memcpy(m.xf, d.vsCb.data() + m.vs->world, 48);
        auto lit = sc.layouts.find(d.r.layoutId);
        if (lit != sc.layouts.end()) for (auto& e : lit->second) if (_stricmp(e.sem, "COLOR") == 0 && e.semIdx == 0) m.vertexColor = true;
        return;
    }
    if (g_water && IsWaterPs(sc.PS(d))) {   // water: translucent material keyed by its first normal map; no vertex colour, no blend
        int s = BindSlot(sc.PS(d), "NormalMapSampler"); m.mode = 0x800000; m.tex = s >= 0 && s < 8 ? d.r.srv[s] : 0;
        if (!m.skinned && m.vs->world >= 0 && m.vs->world + 48 <= (int)d.vsCb.size()) memcpy(m.xf, d.vsCb.data() + m.vs->world, 48);
        return;
    }
    if (const Shader* ps = sc.PS(d)) {
        if (ps->alphaThr >= 0 && ps->alphaThr + 4 <= (int)d.psCb.size()) {
            float thr; memcpy(&thr, d.psCb.data() + ps->alphaThr, 4);
            if (thr > 0) m.alphaRef = std::min(255, std::max(1, (int)(thr * 255.0f + 0.5f)));
        }
    }
    if (m.skinned && m.alphaRef > 0 && g_chrCutout) m.mode &= ~1;
    if (g_vcBlend && g_vcMode == 3 && !m.skinned && (m.mode & 1) && d.r.srcBlend == 5 && d.r.destBlend == 6) m.mode |= 0x2000000;   // --vc-blend
    if (g_indoorNow && !m.skinned && !(m.mode & 1)) m.mode |= 0x1000000;   // opaque scenery indoors: g_indoorAmbient
    if (!m.skinned && m.vs->world >= 0 && m.vs->world + 48 <= (int)d.vsCb.size()) memcpy(m.xf, d.vsCb.data() + m.vs->world, 48);   // rows 0..2 of World (out = M v)
    if (!m.skinned && g_vertexColor) {
        auto lit = sc.layouts.find(d.r.layoutId);
        if (lit != sc.layouts.end()) for (auto& e : lit->second) if (_stricmp(e.sem, "COLOR") == 0 && e.semIdx == 0) m.vertexColor = true;
    }
}
// Vertices and indices of one draw (skinned: CPU-skinned + cloth, world space; static: object space). nullptr = ok.
static const char* BuildVerts(const Scene& sc, const Draw& d, const DrawMeta& m, std::vector<remixapi_HardcodedVertex>& verts, std::vector<uint32_t>& idx) {
    const Shader* vs = m.vs;
    if (d.r.count < 3) return "empty draw";   // the game issues DrawIndexed(0) for idle effects; an empty mesh crashes Remix
    bool missing = false;
    Attr pos = FindAttr(sc, d, "POSITION", 0, &missing), nrm = FindAttr(sc, d, "NORMAL", 0, &missing), uv = FindAttr(sc, d, "TEXCOORD", 0, &missing);
    if (m.mode & 0x800000) {   // water: the ripple normal map's UV set (TEXCOORD2 in the refracting variant, TEXCOORD6 in the cube-mapped one)
        bool miss2 = false; Attr uv2 = FindAttr(sc, d, "TEXCOORD", 2, &miss2);
        if (!uv2.ok || miss2) { miss2 = false; uv2 = FindAttr(sc, d, "TEXCOORD", 6, &miss2); }
        if (uv2.ok && !miss2) uv = uv2;
    }
    const Buf* ib = sc.FindBuf(d.r.ib, d.r.ibVer);
    if (!ib || missing) return "missing buffer";
    if (!pos.ok) return "no position";
    uint32_t isz = d.r.ibFmt == 57 ? 2 : 4;
    size_t ioff = d.r.ibOff + (size_t)d.r.start * isz;
    if (ioff + (size_t)d.r.count * isz > ib->data.size()) return "index range";
    idx.resize(d.r.count); std::vector<uint32_t> src;
    std::unordered_map<uint32_t, uint32_t> remap;
    for (uint32_t i = 0; i < d.r.count; i++) {
        uint32_t v = isz == 2 ? (uint32_t)*(const uint16_t*)(ib->data.data() + ioff + i * 2) : *(const uint32_t*)(ib->data.data() + ioff + i * 4);
        v += d.r.base;
        auto it = remap.find(v);
        if (it == remap.end()) { it = remap.emplace(v, (uint32_t)src.size()).first; src.push_back(v); }
        idx[i] = it->second;
    }
    Attr bi, bw;
    Attr cloth = m.skinned ? FindAttr(sc, d, "COLOR", 1, &missing) : Attr();
    Attr vcol = m.vertexColor ? FindAttr(sc, d, "COLOR", 0, &missing) : Attr();   // environment: baked lighting/tint, PS2 scale (0.5 = 1.0)
    if (m.skinned) { bi = FindAttr(sc, d, "BLENDINDICES", 0, &missing); bw = FindAttr(sc, d, "BLENDWEIGHTS", 0, &missing); if (!bw.ok) bw = FindAttr(sc, d, "BLENDWEIGHT", 0, &missing); }
    if (missing) return "missing buffer";
    if (m.skinned && (!bi.ok || !bw.ok)) return "no skin weights";
    int nb = m.skinned ? vs->bonesSize / 64 : 0;
    if (m.skinned && (nb <= 0 || vs->bones + nb * 64 > (int)d.vsCb.size())) return "bones out of cb";
    bool doCloth = cloth.ok && vs->cloth >= 0 && vs->cloth + 64 <= (int)d.vsCb.size();
    g_fxHdr.clear();
    verts.resize(src.size());
    for (size_t k = 0; k < src.size(); k++) {
        float p[4], n[4] = {0, 1, 0, 0}, t[4] = {0, 0, 0, 0};
        if (!Fetch(pos, src[k], p)) return "vertex range";
        if (nrm.ok) Fetch(nrm, src[k], n);
        if (uv.ok) Fetch(uv, src[k], t);
        float P[3] = {p[0], p[1], p[2]}, N[3] = {n[0], n[1], n[2]};
        if (m.skinned) {
            float I[4], W[4]; Fetch(bi, src[k], I); Fetch(bw, src[k], W);
            float sp[3] = {0, 0, 0}, sn[3] = {0, 0, 0};
            for (int j = 0; j < 4; j++) {
                if (W[j] == 0) continue;
                int b = std::min(std::max((int)I[j], 0), nb - 1);
                const float* B = (const float*)(d.vsCb.data() + vs->bones + b * 64);
                for (int r = 0; r < 3; r++) {
                    sp[r] += W[j] * (B[r * 4 + 0] * p[0] + B[r * 4 + 1] * p[1] + B[r * 4 + 2] * p[2] + B[r * 4 + 3]);
                    sn[r] += W[j] * (B[r * 4 + 0] * n[0] + B[r * 4 + 1] * n[1] + B[r * 4 + 2] * n[2]);
                }
            }
            memcpy(P, sp, 12); memcpy(N, sn, 12);
            if (doCloth) {   // cloth: P += t * (ClothWorld * C - P), t = min(|C|^2 * 1e4, 1)
                float C[4]; Fetch(cloth, src[k], C);
                float tc = std::min((C[0] * C[0] + C[1] * C[1] + C[2] * C[2]) * 10000.0f, 1.0f);
                if (tc > 0) {
                    const float* M = (const float*)(d.vsCb.data() + vs->cloth);
                    for (int r = 0; r < 3; r++) { float sim = M[r * 4] * C[0] + M[r * 4 + 1] * C[1] + M[r * 4 + 2] * C[2] + M[r * 4 + 3]; P[r] += tc * (sim - P[r]); }
                }
            }
        }
        float nl = sqrtf(N[0] * N[0] + N[1] * N[1] + N[2] * N[2]); if (nl > 1e-8f) { N[0] /= nl; N[1] /= nl; N[2] /= nl; } else { N[0] = 0; N[1] = 1; N[2] = 0; }
        remixapi_HardcodedVertex& v = verts[k];
        memset(&v, 0, sizeof(v));
        memcpy(v.position, P, 12); memcpy(v.normal, N, 12); v.texcoord[0] = t[0]; v.texcoord[1] = t[1]; v.color = 0xFFFFFFFF;
        if (m.skinned && !m.vertexColor && fabsf(g_chrAlbedo - 1.0f) > 1e-3f) {   // character albedo scale rides in the vertex colour (TFactor is ignored)
            uint32_t g = (uint32_t)std::min(255.0f, std::max(0.0f, g_chrAlbedo * 255.0f + 0.5f)); v.color = 0xFF000000u | g << 16 | g << 8 | g;
        }
        if (m.skinned && g_chrLight) {   // the game's light on the character, see g_chrLight
            float L[3] = {0.6f, 0.6f, 0.6f};
            // Two constant layouts: lights in cb415..420 with MaterialColour cb404 (71e7c5c2, 371bfa6a, 0be5180e, 8e73dd86,
            // 58d98ca3, 601751c9, ...), or 7 registers later (5ec2fb2c, bb16fdf9, 1e43bd2b, bfe97ba8: cb422..427, cb411).
            // AlphaThreshold follows the third light's colour: in its w (offset 6732 / 6844), or, in the variants with
            // animated face layers (1af20d92, 86ba17c9), after six more registers in an x (6832). The captured buffer is
            // longer than the shader's, so its size says nothing.
            const Shader* cps = sc.PS(d);
            const int at = cps ? cps->alphaThr : -1;
            const int r3 = at < 12 ? 420 : (at % 16 == 12 ? at / 16 : at / 16 - 7);
            if (r3 >= 32 && d.psCb.size() >= (size_t)(r3 + 1) * 16) {
                const float* cb = reinterpret_cast<const float*>(d.psCb.data());
                for (int c3 = 0; c3 < 3; c3++) L[c3] = cb[26 * 4 + c3] + cb[30 * 4 + c3] + cb[31 * 4 + c3] * cb[31 * 4 + 3];
                for (int i = 0; i < 3; i++) {
                    const float* dir = cb + (r3 - 5 + i * 2) * 4; const float* col = dir + 4;
                    float h = 0.5f * (dir[0] * N[0] + dir[1] * N[1] + dir[2] * N[2]) + 0.5f; h *= h;
                    for (int c3 = 0; c3 < 3; c3++) L[c3] += col[c3] * h;
                }
                for (int c3 = 0; c3 < 3; c3++) L[c3] *= cb[(r3 - 16) * 4 + c3];   // MaterialColour (0.753 in the Submerged Ruins, 1 in the intro)
            }
            uint32_t q[3]; for (int c3 = 0; c3 < 3; c3++) q[c3] = (uint32_t)(powf(std::min(1.0f, std::max(0.0f, L[c3] / g_chrLightMax)), g_chrLightGamma) * 255.0f + 0.5f);
            v.color = 0xFF000000u | q[0] << 16 | q[1] << 8 | q[2];
        }
        if (vcol.ok) {
            float c[4]; Fetch(vcol, src[k], c);
            if (k == 0) g_fxHdr.assign(verts.size() * 4, 0.0f);
            if (k * 4 + 3 < g_fxHdr.size()) memcpy(&g_fxHdr[k * 4], c, 16);   // raw, for the effect and sky bakes
            if (g_vcMode == 3 && !m.skinned && (!(m.mode & 0x800005) || (m.mode & 0x2000000))) {   // opaque environment (not effects / overlay; blended with --vc-blend): residual of the baked lighting
                float wn[3]; for (int r = 0; r < 3; r++) wn[r] = m.xf[r * 4] * N[0] + m.xf[r * 4 + 1] * N[1] + m.xf[r * 4 + 2] * N[2];
                float wl = sqrtf(wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]); if (wl > 1e-8f) for (float& x : wn) x /= wl;
                float ll = sqrtf(g_vcFitL[0] * g_vcFitL[0] + g_vcFitL[1] * g_vcFitL[1] + g_vcFitL[2] * g_vcFitL[2]);
                float d = std::max(0.0f, (wn[0] * g_vcFitL[0] + wn[1] * g_vcFitL[1] + wn[2] * g_vcFitL[2]) / ll);
                float f[3]; for (int r = 0; r < 3; r++) f[r] = (g_vcFitA[r] + g_vcFitK[r] * d) * g_lightScale * g_vcModel;
                if (g_domeShOn && g_vcDome > 0) { float e[3]; DomeIrr(wn, e); for (int r = 0; r < 3; r++) f[r] += g_vcDome * e[r]; }
                if (g_vcLights && !g_resLights.empty()) {   // + sphere lights: radiance x (r/dist)^2 x max(0, n.l) = what a white surface shows
                    float wp[3];
                    for (int r = 0; r < 3; r++) wp[r] = m.xf[r * 4] * P[0] * m.scl[0] + m.xf[r * 4 + 1] * P[1] * m.scl[1] + m.xf[r * 4 + 2] * P[2] * m.scl[2] + m.xf[r * 4 + 3];
                    for (const ResLight& L : g_resLights) {
                        float dv[3] = {L.p[0] - wp[0], L.p[1] - wp[1], L.p[2] - wp[2]};
                        float d2 = std::max(L.r * L.r, dv[0] * dv[0] + dv[1] * dv[1] + dv[2] * dv[2]), dl = sqrtf(d2);
                        float nl = std::max(0.0f, (wn[0] * dv[0] + wn[1] * dv[1] + wn[2] * dv[2]) / dl);
                        for (int r = 0; r < 3; r++) f[r] += g_vcLightUnits * L.rgb[r] * L.r * L.r / d2 * nl;
                    }
                }
                if (g_vcFitLum) f[0] = f[1] = f[2] = 0.2126f * f[0] + 0.7152f * f[1] + 0.0722f * f[2];
                for (int r = 0; r < 3; r++) c[r] = std::min(1.0f, 2.0f * c[r] / std::max(0.05f, f[r]));
                if (g_vcGamma != 1.0f) for (int r = 0; r < 3; r++) c[r] = powf(c[r], g_vcGamma);
                if (g_vcConst >= 0) c[0] = c[1] = c[2] = g_vcConst;
                if (g_vcAlpha2x) c[3] = std::min(1.0f, c[3] * 2.0f);   // --vc-alpha2x (experiment): alpha in PS2 scale too
            }
            auto b8 = [](float x) { return (uint32_t)std::min(255.0f, std::max(0.0f, x * 255.0f + 0.5f)); };
            v.color = (b8(c[3]) << 24) | (b8(c[0]) << 16) | (b8(c[1]) << 8) | b8(c[2]);
        }
    }
    if (m.mode & 0x800000) {   // water sheet: plain white, winding per g_waterFlip
        for (auto& v : verts) v.color = 0xFFFFFFFF;
        if (g_waterScroll && d.vsCb.size() >= 69 * 16) {
            const float* c = reinterpret_cast<const float*>(d.vsCb.data()); float t = c[28 * 4 + 3], su = c[68 * 4] * t, sv = c[68 * 4 + 1] * t;
            if (std::isfinite(su) && std::isfinite(sv)) { su -= floorf(su); sv -= floorf(sv); for (auto& v : verts) { v.texcoord[0] += su; v.texcoord[1] += sv; } }
        }
        if (g_waterFlip) for (size_t t = 0; t + 2 < idx.size(); t += 3) std::swap(idx[t + 1], idx[t + 2]);
    }
    return nullptr;
}
static float WorldExtent(const std::vector<remixapi_HardcodedVertex>& verts, const float* xf, float* dmin = nullptr, float* dmax = nullptr) {
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (auto& v : verts)
        for (int r = 0; r < 3; r++) {
            float w = xf[r * 4] * v.position[0] + xf[r * 4 + 1] * v.position[1] + xf[r * 4 + 2] * v.position[2] + xf[r * 4 + 3];
            lo[r] = std::min(lo[r], w); hi[r] = std::max(hi[r], w);
        }
    if (dmin) memcpy(dmin, lo, 12);
    if (dmax) memcpy(dmax, hi, 12);
    return std::max(hi[0] - lo[0], std::max(hi[1] - lo[1], hi[2] - lo[2]));
}
// FFX environment World matrices scale by 10. Remix picks texture mips from object-space triangle size, so a scaled
// instance gets mips ~3 levels too coarse (blurry rock, logs at their average colour). Bake each column's scale into
// the vertices (and normals) and keep only rotation + translation in the instance transform.
static void ColumnScales(const float* xf, float s[3]) {
    for (int c = 0; c < 3; c++) { s[c] = sqrtf(xf[c] * xf[c] + xf[4 + c] * xf[4 + c] + xf[8 + c] * xf[8 + c]); if (s[c] < 1e-8f) s[c] = 1; }
}
static void BakeScale(std::vector<remixapi_HardcodedVertex>& verts, const float s[3]) {
    for (auto& v : verts) {
        float n[3];
        for (int c = 0; c < 3; c++) { v.position[c] *= s[c]; n[c] = v.normal[c] / s[c]; }
        float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]); if (l > 1e-12f) for (int c = 0; c < 3; c++) v.normal[c] = n[c] / l;
    }
}
static void UnscaleXf(float* xf, const float s[3]) { for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) xf[r * 4 + c] /= s[c]; }

// Camera from a main-pass draw's scene struct (View: out = V p; rows = right, up, back).
// ---- distance fog (NOTES 33). The game fogs per pixel in its material shaders from the scene constants:
//   f = min(FogLimit, saturate((viewZ - FogNear) / (FogFar - FogNear)) ^ FogCurve);  colour = lerp(colour, FogColor, f * fgEff)
// Remix has a distance fog in its composite pass, but takes its settings only from the Direct3D 9 fog state of a ray traced
// D3D9 draw (not from the API). So the host makes one tiny D3D9 draw per frame, with the camera's own view and projection
// (Remix ignores a second camera update in a frame) and the fog state. Remix's fog has no upper limit: it is matched to
// the game's at the distance where the game's fog reaches FogLimit, and stopped (rtx.maxFogDistance) before the sky shell.
static int g_fog = 2;                 // --fog 0|1|2: off, linear, exponential
static float g_fogStrength = 1.0f;    // --fog-strength k: fog amount at the limit distance = k x FogLimit
static float g_fogGain = 1.0f;        // --fog-gain k: fog colour brightness
static bool g_skyFog = false;        // --sky-fog: horizon fog in the baked dome sky (see BakeSkyDome); off by default with fog look 1
static float g_skyFogReach = 2.0f;   // --sky-fog-reach r: the scene's edge, r x FogFar
static float g_skyFogHeight = 0.25f; // --sky-fog-height h: fog layer thickness above the camera, h x the reach
static int g_fogLook = 1;            // --fog-look 1|2. 1 (default, user rollback 11 Dec 2026 21:06): fog colour darkened before the curve by 0.5 + 0.5 limit,
                                     // scaled by the emissive-shell gain; 2: the fog colour as is, scaled by the baked sky's gain (brighter: with --fog-match 0.8 the
                                     // ruins' tower became a grey cut-out; meant to go with --sky-fog)
static float g_fogMatch = 0.5f;      // --fog-match t: the distance (limit distance + t x (FogFar - it)) where Remix's fog equals the game's limit (0.8 washed the ruins' tower out to a grey cut-out, user 11 Dec 2026; 1.6 keeps its shading)
static float g_fogMaxDist = 0.99f;    // --fog-max k: no fog beyond k x the distance of the nearest sky vertex (the sky shell is fogged by the host, not by Remix)
struct FogInfo { bool have = false; float color[3] = {0, 0, 0}, nearZ = 0, farZ = 0, curve = 1, limit = 0; };
static bool FogFrom(const Scene& sc, const Draw& d, FogInfo& f) {
    const Shader* vs = sc.VS(d); f.have = false;
    if (!vs || vs->scene < 0 || vs->scene + 103 * 4 > (int)d.vsCb.size()) return false;
    const float* s = (const float*)(d.vsCb.data() + vs->scene);
    for (int i = 96; i < 103; i++) if (!std::isfinite(s[i])) return false;
    f.color[0] = s[96]; f.color[1] = s[97]; f.color[2] = s[98]; f.nearZ = s[99]; f.farZ = s[100]; f.curve = s[101]; f.limit = s[102];
    f.have = f.farZ > f.nearZ + 1.0f && f.nearZ >= 0 && f.limit > 0.004f && f.curve > 0.05f;
    return f.have;
}

// --cam-turn yaw,pitch[,fovY] (degrees; replays): look to the right and up of the captured camera, to see what the game drew outside its own
// view (13 Dec 2026: the Submerged Ruins' lightning sheets stand high to the right of the capture's view). What the game culled stays missing.
static float g_camYaw = 0.0f, g_camPitch = 0.0f, g_camFov = 0.0f;
static bool CameraFrom(const Scene& sc, const Draw& d, remixapi_CameraInfoParameterizedEXT& pc) {
    const Shader* vs = sc.VS(d);
    if (!vs || vs->scene < 0 || vs->scene + 85 * 4 + 8 > (int)d.vsCb.size()) return false;
    const float* s = (const float*)(d.vsCb.data() + vs->scene);
    const float* V = s + 4; const float* P = s + 20; const float* VI = s + 68; const float* nf = s + 84;
    if (P[5] == 0 || P[0] == 0) return false;
    pc.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
    pc.position = {VI[3], VI[7], VI[11]};
    pc.right = {V[0], V[1], V[2]}; pc.up = {V[4], V[5], V[6]}; pc.forward = {-V[8], -V[9], -V[10]};
    pc.fovYInDegrees = 2.0f * atanf(1.0f / P[5]) * 57.29578f; pc.aspect = P[5] / P[0];
    pc.nearPlane = nf[0] > 0 ? nf[0] : 0.1f; pc.farPlane = nf[1] > pc.nearPlane ? std::min(nf[1], 10000.0f) : 10000.0f;
    if (g_camYaw != 0 || g_camPitch != 0) {
        const float cy = cosf(g_camYaw / 57.29578f), sy = sinf(g_camYaw / 57.29578f), cp = cosf(g_camPitch / 57.29578f), sp = sinf(g_camPitch / 57.29578f);
        auto yaw = [&](remixapi_Float3D& v) { const float x = v.x * cy - v.z * sy, z = v.x * sy + v.z * cy; v.x = x; v.z = z; };   // about the world's up axis
        yaw(pc.right); yaw(pc.up); yaw(pc.forward);
        const remixapi_Float3D f = pc.forward, u = pc.up;                                                                       // about the camera's right axis
        pc.forward = {f.x * cp + u.x * sp, f.y * cp + u.y * sp, f.z * cp + u.z * sp}; pc.up = {u.x * cp - f.x * sp, u.y * cp - f.y * sp, u.z * cp - f.z * sp};
    }
    if (g_camFov > 0) pc.fovYInDegrees = g_camFov;
    return true;
}

// ------------------------------------------------------------------ renderer
struct Renderer {
    remixapi_Interface& rx; Scene& sc; std::wstring runDir;
    Renderer(remixapi_Interface& r, Scene& s, const std::wstring& dir) : rx(r), sc(s), runDir(dir) { CreateDirectoryW((runDir + L"\\tex").c_str(), nullptr); }

    struct TexFile { std::wstring path; uint64_t hash = 0; };
    std::map<uint64_t, TexFile> ddsOf;                                   // texture id -> dds file
    std::map<std::pair<uint32_t, int>, remixapi_MaterialHandle> mats;    // (tex id, mode | alphaRef << 8)
    struct Inst { remixapi_MeshHandle mesh; remixapi_Transform xf; uint32_t category; bool vertexColor, blend, effect, ui, skinned, fxBaked, oneSided, skyOpen, vcRes; int uiKind; int beamPart; };   // vcRes: --vc-blend   // beamPart: AddFxBeam
    // g_cull: is this draw sent single sided, and must its triangles be rewound for it? The game shows the clockwise side
    // (on screen) when it culls counter-clockwise ones: cull BACK (3) with clockwise fronts, or cull FRONT (2) with
    // counter-clockwise fronts. Remix's front is the clockwise side.
    // Skinned meshes stay double sided unless --cull 2: with the rule applied to them, part of Kimahri's mane went missing
    // (capture 1350) although the game shows it, so their winding needs more than the draw's state (mirrored bones?).
    static bool OneSided(const Draw& d, bool fx, bool blend, bool skinned, int mode, int alphaRef, bool& rewind) {
        rewind = false;
        if (!g_cull || fx || blend || (mode & 0x800000) || (d.r.cull != 2 && d.r.cull != 3)) return false;
        const bool hair = skinned && alphaRef > 0 && g_chrHairCull;
        if (!hair && ((skinned && g_cull < 2) || d.r.blendEnable)) return false;
        const bool shownCW = d.r.cull == 3 ? !d.r.frontCCW : d.r.frontCCW != 0;
        rewind = shownCW == (g_cullFlip != (hair && g_chrHairCull == 2));
        return true;
    }
    static void Rewind(std::vector<uint32_t>& idx) { for (size_t t = 0; t + 2 < idx.size(); t += 3) std::swap(idx[t + 1], idx[t + 2]); }
    struct FxEmit { bool on = false; float pos[3] = {}, rgb[3] = {}; float area = 0; uint32_t tex = 0; };   // a baked effect mesh's emission: centre, summed rgb x area
    FxEmit fxEmitLast; std::vector<FxEmit> fxEmits; int nFxLightLog = 0;
    // An effect light keeps its place from frame to frame (a slot, matched to this frame's clusters by position) and changes its brightness
    // smoothly (g_fxLightFade); the lights drawn are the strongest slots, the ones already drawn counted 1.5 x. With a fresh choice of
    // the strongest clusters every frame, the pulsing wall glyphs of the Besaid temple switched walls of light on and off every few
    // seconds (captures 61067 / 61157 / 61247, 3 s apart: corridor means 11 / 31 / 13).
    struct FxSlot { uint32_t id = 0; float pos[3] = {}, rad[3] = {}, target[3] = {}; float w = 0, wTarget = 0; bool matched = false, drawn = false; uint32_t tex = 0; remixapi_LightHandle h = nullptr; };
    std::vector<FxSlot> fxSlots; uint32_t fxSlotNext = 0; double fxLastT = -1; int nFxSlotLog = 0;
    void AddFxEmit(const FxEmit& e, const float* xf) {   // xf: 3 x 4 rows, local -> world
        FxEmit w = e; for (int r = 0; r < 3; r++) w.pos[r] = xf[r * 4] * e.pos[0] + xf[r * 4 + 1] * e.pos[1] + xf[r * 4 + 2] * e.pos[2] + xf[r * 4 + 3];
        const float det = xf[0] * (xf[5] * xf[10] - xf[6] * xf[9]) - xf[1] * (xf[4] * xf[10] - xf[6] * xf[8]) + xf[2] * (xf[4] * xf[9] - xf[5] * xf[8]);
        const float s2 = powf(fabsf(det), 2.0f / 3.0f); for (float& v : w.rgb) v *= s2; w.area *= s2; fxEmits.push_back(w);
    }
    // Searchlight beams (12 Dec 2026, the salvage ship's deck): the game fakes a light shaft with a long thin additive cone that
    // lights nothing. With --beam-lights each one also becomes a real spotlight at its narrow end, pointing along it.
    // part: any long thin additive shape (the 940 long cones and the 188 long bright cores along the same lines); on: long enough to be a lamp.
    struct FxBeam { bool on = false, part = false; float apex[3] = {}, dir[3] = {}, len = 0, r0 = 0, r1 = 0, rgb[3] = {1, 1, 1}; };
    std::vector<FxBeam> fxBeams; std::vector<remixapi_LightHandle> beamLightH; int nBeamLog = 0;
    static FxBeam BeamFrom(const std::vector<remixapi_HardcodedVertex>& v) {   // object space, before the effect bake adds vertices
        FxBeam b; const size_t n = v.size(); if (n < 12) return b;
        double c[3] = {0, 0, 0}; for (const auto& x : v) for (int r = 0; r < 3; r++) c[r] += x.position[r];
        for (double& x : c) x /= (double)n;
        double C[3][3] = {}; for (const auto& x : v) { const double q[3] = {x.position[0] - c[0], x.position[1] - c[1], x.position[2] - c[2]}; for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) C[i][j] += q[i] * q[j]; }
        double ax[3] = {C[0][0], C[1][1], C[2][2]}; { int m = ax[0] >= ax[1] && ax[0] >= ax[2] ? 0 : ax[1] >= ax[2] ? 1 : 2; for (int i = 0; i < 3; i++) ax[i] = i == m ? 1.0 : 0.1; }
        for (int it = 0; it < 24; it++) { double y[3]; for (int i = 0; i < 3; i++) y[i] = C[i][0] * ax[0] + C[i][1] * ax[1] + C[i][2] * ax[2]; const double l = sqrt(y[0] * y[0] + y[1] * y[1] + y[2] * y[2]); if (!(l > 1e-12)) return b; for (int i = 0; i < 3; i++) ax[i] = y[i] / l; }
        double tmin = 1e30, tmax = -1e30, rmax = 0; std::vector<float> T(n), R(n);
        for (size_t k = 0; k < n; k++) { const double q[3] = {v[k].position[0] - c[0], v[k].position[1] - c[1], v[k].position[2] - c[2]}; const double t = q[0] * ax[0] + q[1] * ax[1] + q[2] * ax[2];
            const double p[3] = {q[0] - t * ax[0], q[1] - t * ax[1], q[2] - t * ax[2]}; const double r = sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]); T[k] = (float)t; R[k] = (float)r; tmin = std::min(tmin, t); tmax = std::max(tmax, t); rmax = std::max(rmax, r); }
        const double L = tmax - tmin; if (L < kBeamPartMinLen || rmax > 0.05 * L) return b;   // long and thin
        double lo = 0, hi = 0; int nlo = 0, nhi = 0;
        for (size_t k = 0; k < n; k++) { if (T[k] < tmin + 0.15 * L) { lo += R[k]; nlo++; } else if (T[k] > tmax - 0.15 * L) { hi += R[k]; nhi++; } }
        if (!nlo || !nhi) return b; lo /= nlo; hi /= nhi;
        const double s = lo <= hi ? 1.0 : -1.0, t0 = lo <= hi ? tmin : tmax;   // the narrow end is the lamp
        for (int i = 0; i < 3; i++) { b.apex[i] = (float)(c[i] + ax[i] * t0); b.dir[i] = (float)(ax[i] * s); }
        b.len = (float)L; b.r0 = (float)std::min(lo, hi); b.r1 = (float)std::max(lo, hi);
        double rgb[3] = {0, 0, 0}; for (const auto& x : v) { rgb[0] += (x.color >> 16) & 255; rgb[1] += (x.color >> 8) & 255; rgb[2] += x.color & 255; }
        const double mx = std::max(rgb[0], std::max(rgb[1], rgb[2])); if (mx > 0) for (int i = 0; i < 3; i++) b.rgb[i] = (float)(rgb[i] / mx);
        b.part = true; b.on = L >= g_beamMinLen; return b;
    }
    int AddFxBeam(const FxBeam& e, const float* xf) {   // xf: 3 x 4 rows, local -> world. Returns the part's number in fxBeams + 1 (0: none) for Inst::beamPart.
        FxBeam w = e; float l = 0;
        for (int r = 0; r < 3; r++) { w.apex[r] = xf[r * 4] * e.apex[0] + xf[r * 4 + 1] * e.apex[1] + xf[r * 4 + 2] * e.apex[2] + xf[r * 4 + 3]; w.dir[r] = xf[r * 4] * e.dir[0] + xf[r * 4 + 1] * e.dir[1] + xf[r * 4 + 2] * e.dir[2]; l += w.dir[r] * w.dir[r]; }
        l = sqrtf(l); if (!(l > 1e-6f)) return 0; for (float& x : w.dir) x /= l; w.len *= l; w.r0 *= l; w.r1 *= l; fxBeams.push_back(w); return (int)fxBeams.size();
    }
    // The real lights replace the game's fake shafts (decided 12 Dec 2026: where a real light stands in for a beam, the game's
    // painted shape goes): leave out every beam part that lies along a lamp's line. Parts of a cylinder have no narrow end, so the test uses the
    // part's middle and takes either direction.
    bool beamNight = false; int nBeamDayLog = 0;   // this scene's sky is night; kept on frames of the same scene that draw no sky
    bool BeamsOn() const { return g_beamLights > 0 && (beamNight || g_beamDay > 0); }
    void DropBeamParts() {
        if (domeNow) beamNight = g_sunLevel < g_sunNight; else if (!sameScene) beamNight = false;
        if (g_beamLights > 0 && !BeamsOn() && !fxBeams.empty() && nBeamDayLog < 4) { nBeamDayLog++; Log("beam lights: not a night scene (%s, level %.3f, night under %.3f): the game's %zu beam shapes are drawn as they are", domeNow ? "sky" : "no sky", domeNow ? g_sunLevel : 0.0f, g_sunNight, fxBeams.size()); }
        if (!BeamsOn() || g_beamKeepCones > 0 || fxBeams.empty()) return;
        size_t kept = 0, dropped = 0;
        for (size_t i = 0; i < insts.size(); i++) {
            bool drop = false;
            if (insts[i].beamPart > 0 && (size_t)insts[i].beamPart <= fxBeams.size()) {
                const FxBeam& p = fxBeams[insts[i].beamPart - 1];
                for (const FxBeam& b : fxBeams) {
                    if (!b.on) continue;
                    float dp = 0, t = 0, q[3]; for (int r = 0; r < 3; r++) { dp += p.dir[r] * b.dir[r]; q[r] = p.apex[r] + p.dir[r] * p.len * 0.5f - b.apex[r]; t += q[r] * b.dir[r]; }
                    float d2 = 0; for (int r = 0; r < 3; r++) { const float o = q[r] - t * b.dir[r]; d2 += o * o; }
                    if (fabsf(dp) > 0.97f && d2 < 25.0f * 25.0f && t > -50.0f && t < b.len + 50.0f) { drop = true; break; }
                }
            }
            if (drop) dropped++; else insts[kept++] = insts[i];
        }
        insts.resize(kept);
        if (dropped && nBeamDropLog < 4) { nBeamDropLog++; Log("beam lights: %zu of the game's beam shapes left out (cones and cores along the lamps' lines)", dropped); }
    }
    int nBeamDropLog = 0, nSkyEntryLog = 0, nSkyStateLog = 0, skyStatePrev = -1;
    // Sums for brightness = a + b . normal over a mesh's vertices (painted light, see g_sunFit).
    struct LightFit { double n = 0, sN[3] = {0, 0, 0}, sY = 0, sNN[6] = {0, 0, 0, 0, 0, 0}, sNY[3] = {0, 0, 0};
        void Add(const LightFit& o) { n += o.n; sY += o.sY; for (int i = 0; i < 3; i++) { sN[i] += o.sN[i]; sNY[i] += o.sNY[i]; } for (int i = 0; i < 6; i++) sNN[i] += o.sNN[i]; } };
    static LightFit FitOf(const std::vector<remixapi_HardcodedVertex>& verts, const float* xf, const std::vector<float>& col) {
        LightFit f;
        for (size_t i = 0; i < verts.size(); i++) {
            const float* N = verts[i].normal; double w[3];
            for (int r = 0; r < 3; r++) w[r] = xf[r * 4] * N[0] + xf[r * 4 + 1] * N[1] + xf[r * 4 + 2] * N[2];
            const double l = sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]); if (!(l > 1e-6)) continue;
            for (double& x : w) x /= l;
            const double y = 0.2126 * col[i * 4] + 0.7152 * col[i * 4 + 1] + 0.0722 * col[i * 4 + 2];
            f.n += 1; f.sY += y; for (int r = 0; r < 3; r++) { f.sN[r] += w[r]; f.sNY[r] += w[r] * y; }
            f.sNN[0] += w[0] * w[0]; f.sNN[1] += w[0] * w[1]; f.sNN[2] += w[0] * w[2]; f.sNN[3] += w[1] * w[1]; f.sNN[4] += w[1] * w[2]; f.sNN[5] += w[2] * w[2];
        }
        return f;
    }
    std::set<uint64_t> fitKeys; LightFit fitSum; int sceneFrames = 0; bool fitFrozen = false; int nFitLog = 0;
    void SunFit() {   // once per scene, when enough of it has been seen
        if (!fitFrozen && sceneFrames == 20 && fitSum.n < 1500 && nFitLog < 40) { nFitLog++; Log("lights: painted light: only %.0f vertices of %zu meshes after 20 frames of this scene, the fit waits for 1500", fitSum.n, fitKeys.size()); sceneFrames++; }
        if (fitFrozen || (sc.live && sceneFrames < 20) || fitSum.n < 1500) return;   // a replayed capture is built once
        fitFrozen = true;
        const double n = fitSum.n, mN[3] = {fitSum.sN[0] / n, fitSum.sN[1] / n, fitSum.sN[2] / n}, mY = fitSum.sY / n;
        double C[3][3] = {{fitSum.sNN[0] / n, fitSum.sNN[1] / n, fitSum.sNN[2] / n}, {fitSum.sNN[1] / n, fitSum.sNN[3] / n, fitSum.sNN[4] / n}, {fitSum.sNN[2] / n, fitSum.sNN[4] / n, fitSum.sNN[5] / n}}, g[3];
        for (int i = 0; i < 3; i++) { g[i] = fitSum.sNY[i] / n - mN[i] * mY; for (int j = 0; j < 3; j++) C[i][j] -= mN[i] * mN[j]; C[i][i] += 1e-3; }
        const double det = C[0][0] * (C[1][1] * C[2][2] - C[1][2] * C[2][1]) - C[0][1] * (C[1][0] * C[2][2] - C[1][2] * C[2][0]) + C[0][2] * (C[1][0] * C[2][1] - C[1][1] * C[2][0]);
        double b[3] = {0, 0, 0};
        if (fabs(det) > 1e-12) for (int i = 0; i < 3; i++) {
            double M[3][3]; memcpy(M, C, sizeof(M)); for (int r = 0; r < 3; r++) M[r][i] = g[r];
            b[i] = (M[0][0] * (M[1][1] * M[2][2] - M[1][2] * M[2][1]) - M[0][1] * (M[1][0] * M[2][2] - M[1][2] * M[2][0]) + M[0][2] * (M[1][0] * M[2][1] - M[1][1] * M[2][0])) / det;
        }
        const double bl = sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]), side = sqrt(b[0] * b[0] + b[2] * b[2]);
        float d[3] = {0.35f, 0.80f, 0.49f}; const bool clear = bl > 0.01 && side > 0.15 * bl;   // else: no side stands out, the default direction
        if (clear) {
            const float lo = sinf(g_sunFitMinElev / 57.29578f), hi = sinf(g_sunFitMaxElev / 57.29578f);
            const float y = std::min(hi, std::max(lo, (float)(b[1] / bl))), k = sqrtf(1 - y * y) / (float)side;
            d[0] = (float)b[0] * k; d[1] = y; d[2] = (float)b[2] * k;
        }
        memcpy(g_sunFitDir, d, sizeof(d)); g_sunFitOn = true; g_sunFitKey++;
        if (nFitLog++ < 40) Log("lights: painted light of this scene (%.0f vertices of %zu meshes, mean brightness %.3f): brighter towards (%.3f %.3f %.3f) by %.3f -> sun direction (%.2f %.2f %.2f), %.0f deg up%s",
            n, fitKeys.size(), mY, bl > 0 ? b[0] / bl : 0.0, bl > 0 ? b[1] / bl : 0.0, bl > 0 ? b[2] / bl : 0.0, bl, d[0], d[1], d[2], asinf(d[1]) * 57.29578f, clear ? "" : " (no clear side: the default)");
    }
    struct Cached { FxEmit emit; FxBeam beam; remixapi_MeshHandle mesh = nullptr; bool sky = false, fxBaked = false; std::vector<float> skyPts; remixapi_LightHandle dome = nullptr; LightFit fit;
                    bool lb = false; float llo[3] = {0, 0, 0}, lhi[3] = {0, 0, 0}; };   // lb: llo / lhi hold the mesh's own extent (--water-hull)   // skyPts: world positions (fog stop)
    float skyNear = 1e30f;   // this frame: distance from the camera to the nearest sky vertex
    bool fxLastBaked = false;          // MakeFxMesh: the mesh it returned is baked (hue in the vertex colour)
    std::unordered_map<uint64_t, Cached> cache;                          // static draws -> mesh
    std::vector<Inst> insts;                                             // the frame being shown
    std::vector<remixapi_MeshHandle> transient, retired;                 // this frame's skinned meshes / last frame's (destroy after Present)
    FogInfo fog;   // the scene's distance fog, read with the camera
    remixapi_CameraInfoParameterizedEXT cam{}; bool haveCam = false, uiOnly = false;   // uiOnly: no 3D pass (boot notice, logo)
    // A frame whose prerendered quads are a painted background (g_bgMinDist). The live hook says so in its frame end record (bgHook 1:
    // it left them out of the 2D layer, 0: it kept them there; -1: an older hook, or a capture). Without that, the hook's own rule is
    // applied to the draws: a scene-struct draw of another shader before the first quad (the character shadow pass; the boot logo
    // and the title screen are the first draws of a frame with no 3D at all). Only captures carry the shadow pass.
    int bgHook = -1; bool bgFrame = false; float bgDepth = 0; int nBgLog = 0;
    int indoorRun = 0;   // frames in a row whose indoor state differs from g_indoorNow
    bool placeholder = false;   // this frame's 3D camera was the game's placeholder (identity view) or there was none: black
    // Remix does not ray trace with an identity-view camera (D3D9 heritage: that is how 2D/UI passes look). Instances drawn
    // in such frames before the first ray traced frame pile up and were used after their (transient) meshes were destroyed:
    // heap corruption 0xC0000374 at the first real frame (live, frame 716, credits drawn over the placeholder camera).
    // Black / overlay-only frames therefore get this camera instead: same orientation, far below the scene.
    void OverlayCamera() {
        cam = {}; cam.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
        cam.position = {0, -5000, 0}; cam.forward = {0, 0, -1}; cam.up = {0, 1, 0}; cam.right = {1, 0, 0};
        cam.fovYInDegrees = 40; cam.aspect = sc.bbh ? (float)sc.bbw / sc.bbh : 16.0f / 9.0f; cam.nearPlane = 1; cam.farPlane = 10000;
        haveCam = true;
    }
    // The intro renders its first seconds (credits on black, game frames ~470-700) through a placeholder camera: identity
    // view at the origin, inside the terrain, where the game's back-face culling leaves only black. Shown black.
    bool PlaceholderCamera() const {
        auto z = [](float a) { return fabsf(a) < 1e-4f; };
        return haveCam && z(cam.position.x) && z(cam.position.y) && z(cam.position.z) && z(cam.forward.x) && z(cam.forward.y) && z(cam.forward.z + 1)
            && z(cam.up.x) && z(cam.up.y - 1) && z(cam.up.z);
    }
    uint64_t transientHash = 0x5500000000000000ULL;
    int stretchLogs = 0; std::set<uint32_t> fxLogged;
    std::map<uint32_t, DecTex> decs;   // texId -> decoded small mip (effect bake)
    std::map<uint32_t, DecTex> decAw;  // texId -> its alpha-weighted 8 x 8 box filter (colour of the bake when tex.a stays per pixel)
    const DecTex* DecAwFor(uint32_t texId) {
        auto it = decAw.find(texId); if (it != decAw.end()) return it->second.w ? &it->second : nullptr;
        const DecTex* d = DecFor(texId); DecTex& o = decAw[texId];
        if (d) o = AlphaWeighted(*d, 8);
        return o.w ? &o : nullptr;
    }
    // phyrechrlitshader variants (same constants: Light0..2 at cb415..420, ambient cb26/30/31): campfire 58d98ca3, Yuna's
    // close-up 71e7c5c2 / 371bfa6a / 0be5180e / 8e73dd86
    static bool IsChrLit(uint64_t h) {
        return h == 0x58d98ca38ce44ecdULL || h == 0x71e7c5c23b787397ULL || h == 0x371bfa6afaac267eULL || h == 0x0be5180ec39fc11eULL || h == 0x8e73dd86edcf919cULL;
    }
    bool fxBakeNext = false;           // set by BuildFrame for the effect draw MakeFxMesh builds next
    bool fxBakeNearLimit = false;      // ... and it bakes only if far (more triangles than --fx-bake-near-tris)
    bool fxBakeFarLimit = false;       // ... and it bakes only if near (more triangles than the far limits)
    bool fxBakeSheet = false;          // ... and it is a vfxdefault sheet (--fx-bake-sheet-texels)
    double bakeMs = 0; size_t bakeVerts = 0;   // this frame's effect bake: time, grid vertices
    float fxBakeBgNext = -1;           // its background (display value) for the bake; < 0: g_fxBakeBg
    float fxBakeBgSky = -1;            // night scene: the sky's display level, the background of far effects (g_fxBakeBgNight); kept while the scene lasts
    float fxXfNext[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};   // the next effect mesh's world transform (view-plane stack sum)
    // --fx-stack: the frame's baked additive layers summed on a screen buffer as the game adds them (display values, unclipped)
    std::vector<float> fxStack; int fxStackW = 0, fxStackH = 0; bool fxStackDone = false; float fxStackKx = 1, fxStackKy = 1; int nFxStackLog = 0;
    static int FxBakeKind(uint64_t ph, uint32_t src, uint32_t dst) {   // 1: baked additive, 2: vfxdefault glitter sheet, 0: not baked
        const bool add = ((ph == 0xdcd859b2e33c28a2ULL || ph == 0x5041113418efdc4aULL || ph == 0x2bf8874965d39ec7ULL) && src == 2 && dst == 2) ||
                         (ph == 0x2bf8874965d39ec7ULL && src == 2 && dst == 6) ||   // premultiplied (the save sphere's body): baked and drawn additive, the texture gives its colour
                         (ph == 0x3ebaabd4be0633b4ULL && src == 5 && dst == 2) ||
                         (ph == 0xb08d6ba085560253ULL && src == 5 && dst == 2) ||   // rgb = t.rgb 2c.rgb, a = t.a 2c.a (no clamp), SRC_ALPHA/ONE: the bonfire's flames
                         (ph == 0xdc8d087b034b49f9ULL && src == 5 && dst == 2);     // tex 2c a: the bake's layer without the clamp
        if (add) return 1;
        return ph == 0xa7f564f9729de741ULL && src == 2 && dst == 6 ? 2 : 0;
    }
    bool FxStackAt(const float* w, float S[3]) const {
        if (fxStackW <= 0) return false;
        const float d[3] = {w[0] - cam.position.x, w[1] - cam.position.y, w[2] - cam.position.z};
        const float z = d[0] * cam.forward.x + d[1] * cam.forward.y + d[2] * cam.forward.z; if (!(z > 1e-3f)) return false;
        const float x = (d[0] * cam.right.x + d[1] * cam.right.y + d[2] * cam.right.z) / z, y = (d[0] * cam.up.x + d[1] * cam.up.y + d[2] * cam.up.z) / z;
        const float fx = (x * fxStackKx * 0.5f + 0.5f) * fxStackW, fy = (0.5f - y * fxStackKy * 0.5f) * fxStackH;
        if (!(fx >= 0) || !(fy >= 0) || fx >= fxStackW || fy >= fxStackH) return false;
        const float* s = &fxStack[((size_t)fy * fxStackW + (size_t)fx) * 3]; S[0] = s[0]; S[1] = s[1]; S[2] = s[2]; return true;
    }
    void BuildFxStack(const std::vector<Draw>& draws) {
        fxStackDone = true; fxStackW = 0;
        if (!g_fxStack || !haveCam) return;
        const double t0 = Now();
        const float ty = tanf(cam.fovYInDegrees * 0.5f / 57.29578f), tx = ty * cam.aspect; if (!(ty > 1e-4f) || !(tx > 1e-4f)) return;
        const int W = std::max(16, g_fxStackW), H = std::max(9, (int)lroundf(W / std::max(0.25f, cam.aspect)));
        fxStack.assign((size_t)W * H * 3, 0.0f); fxStackKx = 1 / tx; fxStackKy = 1 / ty;
        std::vector<remixapi_HardcodedVertex> verts; std::vector<uint32_t> idx; int nd = 0;
        for (const Draw& d : draws) {
            if (!g_hideSeq.empty() && g_hideSeq.count(d.r.seq)) continue;
            if (sc.IsMain3D(d) || sc.UiKind(d) || !sc.IsEffect(d) || !FxBakeKind(PsHash(d), d.r.srcBlend, d.r.destBlend)) continue;
            DrawMeta m; GetMeta(sc, d, m, true);
            if (BuildVerts(sc, d, m, verts, idx) || g_fxHdr.size() != verts.size() * 4) continue;
            FxAlphaFix(d, verts);
            const DecTex* dt = DecFor(m.tex); const float* X = m.xf;
            std::vector<float> P(verts.size() * 3); std::vector<uint8_t> ok(verts.size(), 0);   // buffer x, y and 1 / z
            for (size_t i = 0; i < verts.size(); i++) {
                const float* p = verts[i].position; float w[3];
                for (int r = 0; r < 3; r++) w[r] = X[r * 4] * p[0] + X[r * 4 + 1] * p[1] + X[r * 4 + 2] * p[2] + X[r * 4 + 3] - (r == 0 ? cam.position.x : r == 1 ? cam.position.y : cam.position.z);
                const float z = w[0] * cam.forward.x + w[1] * cam.forward.y + w[2] * cam.forward.z; if (!(z > 1e-3f)) continue;
                const float x = (w[0] * cam.right.x + w[1] * cam.right.y + w[2] * cam.right.z) / z, y = (w[0] * cam.up.x + w[1] * cam.up.y + w[2] * cam.up.z) / z;
                P[i * 3] = (x * fxStackKx * 0.5f + 0.5f) * W; P[i * 3 + 1] = (0.5f - y * fxStackKy * 0.5f) * H; P[i * 3 + 2] = 1 / z; ok[i] = std::isfinite(P[i * 3]) && std::isfinite(P[i * 3 + 1]);
            }
            for (size_t t = 0; t + 2 < idx.size(); t += 3) {
                const uint32_t I[3] = {idx[t], idx[t + 1], idx[t + 2]};
                if (I[0] >= verts.size() || I[1] >= verts.size() || I[2] >= verts.size() || !ok[I[0]] || !ok[I[1]] || !ok[I[2]]) continue;
                const float *A = &P[I[0] * 3], *B = &P[I[1] * 3], *C = &P[I[2] * 3];
                const float area = (B[0] - A[0]) * (C[1] - A[1]) - (C[0] - A[0]) * (B[1] - A[1]); if (fabsf(area) < 1e-9f) continue;
                const int x0 = std::max(0, (int)floorf(std::min(A[0], std::min(B[0], C[0])))), x1 = std::min(W - 1, (int)ceilf(std::max(A[0], std::max(B[0], C[0]))));
                const int y0 = std::max(0, (int)floorf(std::min(A[1], std::min(B[1], C[1])))), y1 = std::min(H - 1, (int)ceilf(std::max(A[1], std::max(B[1], C[1]))));
                for (int py = y0; py <= y1; py++) for (int px = x0; px <= x1; px++) {
                    const float sx = px + 0.5f, sy = py + 0.5f;
                    const float b0 = ((B[0] - sx) * (C[1] - sy) - (C[0] - sx) * (B[1] - sy)) / area, b1 = ((C[0] - sx) * (A[1] - sy) - (A[0] - sx) * (C[1] - sy)) / area, b2 = 1 - b0 - b1;
                    if (b0 < 0 || b1 < 0 || b2 < 0) continue;
                    const float q0 = b0 * A[2], q1 = b1 * B[2], q2 = b2 * C[2], qs = q0 + q1 + q2; if (!(qs > 0)) continue;
                    const float w0 = q0 / qs, w1 = q1 / qs, w2 = q2 / qs;
                    const float u = w0 * verts[I[0]].texcoord[0] + w1 * verts[I[1]].texcoord[0] + w2 * verts[I[2]].texcoord[0];
                    const float v = w0 * verts[I[0]].texcoord[1] + w1 * verts[I[1]].texcoord[1] + w2 * verts[I[2]].texcoord[1];
                    float c[4], tx4[4] = {1, 1, 1, 1};
                    for (int k = 0; k < 4; k++) c[k] = 2.0f * (w0 * g_fxHdr[I[0] * 4 + k] + w1 * g_fxHdr[I[1] * 4 + k] + w2 * g_fxHdr[I[2] * 4 + k]);
                    if (dt && std::isfinite(u) && std::isfinite(v)) SampleTex(*dt, u, v, tx4);
                    const float a = std::max(0.0f, tx4[3] * c[3]); if (!(a > 0)) continue;
                    float* s = &fxStack[((size_t)py * W + px) * 3];
                    for (int k = 0; k < 3; k++) s[k] += std::min(std::max(0.0f, tx4[k] * c[k]), 1.0f) * a;
                }
            }
            nd++;
        }
        fxStackW = W; fxStackH = H;
        if (nFxStackLog < 8 && nd) { nFxStackLog++; float mx[3] = {0, 0, 0}; for (size_t o = 0; o < fxStack.size(); o++) mx[o % 3] = std::max(mx[o % 3], fxStack[o]);
            Log("fx stack: %d baked additive draws on %d x %d, highest sum %.2f %.2f %.2f, %.1f ms; fog %s %.2f %.2f %.2f, effect background %.3f, night sky %.3f", nd, W, H, mx[0], mx[1], mx[2], (Now() - t0) * 1000.0,
                fog.have ? "yes" : "no", fog.color[0], fog.color[1], fog.color[2], FxBg(), fxBakeBgSky); }
    }
    void FxBackground(const std::vector<remixapi_HardcodedVertex>& verts, const float* xf) {   // near the camera: dark scenery
        memcpy(fxXfNext, xf, sizeof(fxXfNext));
        fxBakeBgNext = -1; if (!haveCam || verts.empty() || g_fxBakeBg < 0) return;
        double c[3] = {0, 0, 0}; for (const auto& v : verts) for (int k = 0; k < 3; k++) c[k] += v.position[k];
        float o[3] = {(float)(c[0] / verts.size()), (float)(c[1] / verts.size()), (float)(c[2] / verts.size())}, w[3];
        for (int r = 0; r < 3; r++) w[r] = xf[r * 4] * o[0] + xf[r * 4 + 1] * o[1] + xf[r * 4 + 2] * o[2] + xf[r * 4 + 3];
        float dx = w[0] - cam.position.x, dy = w[1] - cam.position.y, dz = w[2] - cam.position.z;
        if (dx * dx + dy * dy + dz * dz < g_fxBakeFar * g_fxBakeFar) fxBakeBgNext = g_fxBakeBgNear;
    }
    uint64_t PsHash(const Draw& d) const { auto it = sc.shaders.find(d.r.psId); return it != sc.shaders.end() ? it->second.hash : d.r.psHash; }
    bool haveChr = false; float chrSet[21] = {};   // this frame's character lights (phyrechrlit PS cb415..420: dir, colour x 3; cb26+30+31 ambient)
    std::map<uint64_t, remixapi_MaterialHandle> skyMats;   // baked sky texture hash -> emissive material
    // The blended horizon/cloud layer over the dome (same sky PS, SRC_ALPHA / INV_SRC_ALPHA, the sky texture at another u
    // offset): shaded colour and alpha in a lat-long map of directions from O, composited into the dome bake along the same
    // directions (skylayer.py, frame 1000: sky |error| 0.139 -> 0.080). Drawn on its own it showed as a hard emissive slab.
    // Sky shaders the bake knows: 1 = phyreuvanimationshader f4ee4b33 (intro dome), 2 = the default lit shader a879989d
    // (Submerged Ruins: dome + two blended haze sheets, vertex colours 0.04..0.22, fogged at FogLimit; NOTES 33).
    // e36e365d: f4ee4b33 with the scene fog (Besaid beach: the sky is four quarter domes, 3759 wide and 2121 high each; NOTES 68).
    // 4fa82b53: e36e365d with the fog amount per vertex (Besaid valley: one whole dome, alpha blended, 3990 wide and 1379 high, the scene's only sky).
    // d6287b64: e36e365d with an alpha test (discard tex.a < cb66.w); the opaque dome and horizon ring over Besaid village. Unknown, it
    // was an opaque emissive shell 2000 units across that kept out the sun and the sky light (13 Dec 2026, captures 19382, 27032, 28892).
    static bool Sky1Fog(uint64_t ps) { return ps == 0xe36e365d877d53b7ULL || ps == 0x4fa82b53c714ca0aULL || ps == 0xd6287b64cb7220e9ULL; }
    static bool Sky1Ps(uint64_t ps) { return ps == 0xf4ee4b33991208dbULL || Sky1Fog(ps); }
    // A part of a kind 1 sky: sky sized, or wide and tall (a quarter of a dome is under kSkyExtent). The shader also scrolls textures on scenery.
    static bool SkySized1(const std::vector<remixapi_HardcodedVertex>& v, const float* xf) {
        float lo[3], hi[3]; const float ext = WorldExtent(v, xf, lo, hi);
        return ext > kSkyExtent || (ext > 2500.0f && hi[1] - lo[1] > 1000.0f);
    }
    // 245ba233: a879989d with MaterialEmissiveness (x (1 + cb65)); the underwater battle backdrop off Besaid, a closed shell 2727 wide.
    static bool Sky2Emis(uint64_t ps) { return ps == 0x245ba23339ed1f58ULL; }
    static bool SkyVar(uint64_t ps) { return Sky1Fog(ps) || Sky2Emis(ps); }   // the variant flag SkyShade takes
    static int SkyKind(uint64_t ps) { return Sky1Ps(ps) ? 1 : (ps == 0xa879989d5d3dfc5fULL || ps == 0x5486d56f2a68e4acULL || Sky2Emis(ps)) ? 2 : 0; }   // 5486d56f: a879989d with the fog amount per vertex (the salvage ship's night sky)
    void SkyShade(int kind, const float* cb, const float tx[4], const float c[4], float out[4], bool fog1 = false) const {
        const float *c53 = cb + 53 * 4, *c63 = cb + 63 * 4, *c65 = cb + 65 * 4, *c66 = cb + 66 * 4;
        for (int k = 0; k < 3; k++) {
            if (kind == 1) {
                float xv = tx[k] * c63[k] * c[k] * (c65[k] + 1.0f);
                if (fog1 && fog.have) xv += c66[k] * (fog.color[k] - xv) * fog.limit;   // the sky is beyond the distance where the fog reaches its limit
                xv = std::min(std::max(xv * c53[k], 0.0f), 1.0f);
                float yv = std::min(0.3f * xv + powf(xv, 0.588235f), 1.0f);
                out[k] = 0.5f - 0.5f * cosf(3.14159f * yv);
            } else {
                float x = tx[k] * c63[k] * c[k]; if (fog1) x *= c65[k] + 1.0f;
                if (fog.have) x += c66[k] * (fog.color[k] - x) * fog.limit;   // the sky is beyond the distance where the fog reaches its limit
                x *= c53[k];
                out[k] = std::min(1.0f, std::max(0.0f, std::min(x, 0.4f) * 2.1f + std::min(std::max(x, 0.4f), 0.58f) * 1.08f - 0.47f));
            }
        }
        out[3] = std::min(std::max(tx[3] * c63[3] * c[3] * c53[3], 0.0f), 1.0f);
    }
    std::vector<const Draw*> skyLayers; uint64_t skyLayerKey = 0;
    const Draw* skyBlendDome = nullptr;   // kind 2: this frame's blended dome (see BuildFrame)
    std::vector<const Draw*> skyOpaque1; uint64_t skyDome1Key = 0;   // kind 1: the scene's opaque sky parts seen so far (upper and lower shell, quarter domes), all in one dome
    // The game leaves out the sky parts that are out of view (Besaid beach: four quarter domes). The dome is built from every part seen
    // in this scene, and stays the scene's sky light on frames that draw none. A new scene: none of a frame's static draws were in the frame before.
    std::vector<std::pair<uint64_t, Draw>> sky1Seen; uint64_t sky1BakedKey = 0; remixapi_LightHandle sky1Baked = nullptr; bool sky1Here = false;
    bool sky1Blend = false;   // this scene's kind 1 sky is alpha blended parts: it draws no opaque one (Besaid valley)
    std::set<uint64_t> prevStatic; bool sameScene = false; int nSceneLog = 0, nSky1Log = 0, nGroundLog = 0;
    void UseDome(remixapi_LightHandle h, bool kind1) {   // this frame's sky light, and what the host derives from it (sun, the dome's light in the vertex colours)
        domeNow = h;
        auto hq = domeHashOf.find(h); if (hq == domeHashOf.end()) return;
        auto s2 = sunShOf.find(hq->second);
        if (s2 != sunShOf.end()) { memcpy(g_sunSh, s2->second.data(), sizeof(g_sunSh)); g_sunShOn = true; g_sunShKey = hq->second; }
        { auto lq = domeLevelOf.find(hq->second); g_sunLevel = lq != domeLevelOf.end() ? lq->second.first : 0.0f; g_sunKind = lq != domeLevelOf.end() ? lq->second.second : (kind1 ? 1 : 2);
          // a night sky without a bright side (the same test as the sun from the sky, Lights::UpdateSun): the intro's dusk is under the night level too,
          // but its far effects stand before the sunset and keep the sunset background
          bool sunSide = false;
          if (s2 != sunShOf.end() && g_sunKind == 1) { auto lum = [](const float* c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; };
              const float l0 = lum(g_sunSh[0]), d[3] = {lum(g_sunSh[3]), lum(g_sunSh[1]) - 0.866f * l0, lum(g_sunSh[2])}, side = sqrtf(d[0] * d[0] + d[2] * d[2]);
              sunSide = l0 > 0 && sqrtf(side * side + d[1] * d[1]) >= g_sunClear * l0 && !(d[1] < 0 && side < g_sunSide * l0); }
          fxBakeBgSky = lq != domeLevelOf.end() && g_sunLevel < g_sunNight && !sunSide ? powf(std::max(0.0f, g_sunLevel), 1.0f / 2.2f) : -1.0f; }
        auto sq = domeShOf.find(hq->second);
        if (kind1 && sq != domeShOf.end()) { memcpy(g_domeSh, sq->second.data(), sizeof(g_domeSh)); g_domeShOn = true; g_domeShKey = hq->second | 1; }
    }
    std::unordered_map<uint64_t, bool> skyLayerIs;   // kind 2: static key of a blended lit draw -> it is sky sized
    std::unordered_map<uint64_t, bool> skyBase;            // kind 2: static keys of opaque lit draws that turned out to be sky domes
    uint64_t SkyKey2(uint64_t key) const {           // a kind 2 dome bake carries the layers and the fog
        int32_t q[4] = {(int32_t)lroundf(fog.color[0] * 32), (int32_t)lroundf(fog.color[1] * 32), (int32_t)lroundf(fog.color[2] * 32), fog.have ? (int32_t)lroundf(fog.limit * 32) : -1};
        return Fnv(q, sizeof(q), Fnv(&skyLayerKey, 8, key));
    }
    struct LayerMap { uint32_t w = 0, h = 0; std::vector<float> px; };
    static void DirToMap(const float w[3], uint32_t mw, uint32_t mh, float& x, float& y) {
        float l = std::max(1e-6f, sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]));
        x = (atan2f(w[2], w[0]) / 6.2831853f + 0.5f) * mw; y = (0.5f - asinf(std::min(1.0f, std::max(-1.0f, w[1] / l))) / 3.14159265f) * mh;
    }
    bool BuildLayerMap(const float O[3], LayerMap& L) {
        if (skyLayers.empty()) return false;
        L.w = 2048; L.h = 1024; L.px.assign((size_t)L.w * L.h * 4, 0.0f);
        bool any = false;
        for (const Draw* ld : skyLayers) {
            LayerMap one; if (!BuildOneLayer(*ld, O, one)) continue;
            any = true;
            for (size_t o = 0; o < one.px.size(); o += 4) {   // this layer over the ones before it
                float a = one.px[o + 3]; if (a <= 0) continue;
                float A0 = L.px[o + 3], A = a + A0 * (1 - a);
                for (int k = 0; k < 3; k++) L.px[o + k] = (one.px[o + k] * a + L.px[o + k] * A0 * (1 - a)) / std::max(A, 1e-6f);
                L.px[o + 3] = A;
            }
        }
        return any;
    }
    bool BuildOneLayer(const Draw& d, const float O[3], LayerMap& L) {
        const int kind = SkyKind(PsHash(d)); if (!kind || d.psCb.size() < 67 * 16) return false;
        DrawMeta m; GetMeta(sc, d, m);
        std::vector<remixapi_HardcodedVertex> lv; std::vector<uint32_t> li;
        std::vector<float> keep = g_fxHdr;
        const char* err = BuildVerts(sc, d, m, lv, li);
        std::vector<float> lc; lc.swap(g_fxHdr); g_fxHdr.swap(keep);
        if (err || lc.size() != lv.size() * 4 || li.size() < 3) return false;
        auto tit = sc.texs.find(m.tex); if (tit == sc.texs.end()) return false;
        DecTex dt; if (!DecodeMip(tit->second, g_skyBakeW, dt)) return false;
        const float* cb = reinterpret_cast<const float*>(d.psCb.data());
        L.w = 2048; L.h = 1024; L.px.assign((size_t)L.w * L.h * 4, 0.0f);
        std::vector<float> ax(lv.size()), ay(lv.size());
        for (size_t i = 0; i < lv.size(); i++) {
            const float* p = lv[i].position; float w[3];
            for (int r = 0; r < 3; r++) w[r] = m.xf[r * 4] * p[0] + m.xf[r * 4 + 1] * p[1] + m.xf[r * 4 + 2] * p[2] + m.xf[r * 4 + 3] - O[r];
            DirToMap(w, L.w, L.h, ax[i], ay[i]);
        }
        for (size_t t = 0; t + 2 < li.size(); t += 3) {
            float X[3], Y[3]; uint32_t I[3] = {li[t], li[t + 1], li[t + 2]};
            for (int e = 0; e < 3; e++) { X[e] = ax[I[e]]; Y[e] = ay[I[e]]; }
            if (std::max(X[0], std::max(X[1], X[2])) - std::min(X[0], std::min(X[1], X[2])) > L.w * 0.5f)   // across the seam
                for (int e = 0; e < 3; e++) if (X[e] < L.w * 0.5f) X[e] += L.w;
            float area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]); if (fabsf(area) < 1e-9f) continue;
            int x0 = (int)floorf(std::min(X[0], std::min(X[1], X[2]))), x1 = (int)ceilf(std::max(X[0], std::max(X[1], X[2])));
            int y0 = std::max(0, (int)floorf(std::min(Y[0], std::min(Y[1], Y[2])))), y1 = std::min((int)L.h - 1, (int)ceilf(std::max(Y[0], std::max(Y[1], Y[2]))));
            for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
                float px = x + 0.5f, py = y + 0.5f;
                float b0 = ((X[1] - px) * (Y[2] - py) - (X[2] - px) * (Y[1] - py)) / area, b1 = ((X[2] - px) * (Y[0] - py) - (X[0] - px) * (Y[2] - py)) / area, b2 = 1 - b0 - b1;
                if (b0 < -1e-4f || b1 < -1e-4f || b2 < -1e-4f) continue;
                float u = b0 * lv[I[0]].texcoord[0] + b1 * lv[I[1]].texcoord[0] + b2 * lv[I[2]].texcoord[0];
                float v = b0 * lv[I[0]].texcoord[1] + b1 * lv[I[1]].texcoord[1] + b2 * lv[I[2]].texcoord[1];
                float c[4], tx[4]; for (int k = 0; k < 4; k++) c[k] = b0 * lc[I[0] * 4 + k] + b1 * lc[I[1] * 4 + k] + b2 * lc[I[2] * 4 + k];
                SampleTex(dt, u, v, tx);
                float* o = &L.px[((size_t)y * L.w + ((x % (int)L.w) + L.w) % L.w) * 4];
                SkyShade(kind, cb, tx, c, o, SkyVar(PsHash(d)));
            }
        }
        return true;
    }
    static void SampleMap(const LayerMap& L, float x, float y, float o[4]) {
        x -= 0.5f; y = std::min(std::max(y - 0.5f, 0.0f), (float)L.h - 1.001f);
        int xi = (int)floorf(x), yi = (int)floorf(y); float fx = x - xi, fy = y - yi;
        for (int k = 0; k < 4; k++) o[k] = 0;
        for (int j = 0; j < 4; j++) {
            int xx = (((xi + (j & 1)) % (int)L.w) + L.w) % L.w, yy = std::min((int)L.h - 1, yi + (j >> 1));
            float wt = ((j & 1) ? fx : 1 - fx) * ((j >> 1) ? fy : 1 - fy);
            const float* q = &L.px[((size_t)yy * L.w + xx) * 4]; for (int k = 0; k < 4; k++) o[k] += wt * q[k];
        }
    }
    // Kind 2 sky: the dome and its blended haze sheets shaded into one lat-long map of directions from the camera, shown
    // as a Remix dome light in place of the dome mesh (primary rays that miss sample it). The sheets reach higher than the
    // dome (black above it otherwise) and the dome's own UVs leave a seam. As a closed emissive sphere mesh it blocked the
    // distant fill light and the scenery went dark (sph1); a dome light casts no shadow and takes no fog.
    remixapi_LightHandle fillDome = nullptr; bool fillDomeTried = false; std::wstring fillDomePath;
    remixapi_LightHandle FillDome() {   // see g_fillDome
        if (fillDomeTried) return fillDome;
        fillDomeTried = true;
        Tex t; t.w = 4; t.h = 2; t.fmt = 87; t.subs.push_back(Sub{4, 2, 16, 2, 32}); t.data.assign(32, 255); t.mips = 1;
        fillDomePath = runDir + L"\\tex\\filldome.dds";
        if (!WriteDds(fillDomePath, t)) { Log("fill dome: writing the texture failed"); return nullptr; }
        remixapi_LightInfoDomeEXT dome{}; dome.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DOME_EXT; dome.colorTexture = fillDomePath.c_str();
        const float dm[3][4] = {{0, 1, 0, 0}, {0, 0, 1, 0}, {1, 0, 0, 0}}; memcpy(dome.transform.matrix, dm, sizeof(dm));
        remixapi_LightInfo li{}; li.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO; li.hash = 0xF111D03E0001ULL; li.pNext = &dome;
        const float k = g_fillDome * g_lightScale; li.radiance = {0.60f * k, 0.56f * k, 0.50f * k};
        if (rx.CreateLight(&li, &fillDome) != REMIXAPI_ERROR_CODE_SUCCESS || !fillDome) { Log("fill dome: CreateLight failed"); fillDome = nullptr; return nullptr; }
        Log("fill dome: an even dome light for scenes without a sky, %.2f %.2f %.2f", li.radiance.x, li.radiance.y, li.radiance.z);
        return fillDome;
    }
    remixapi_LightHandle domeNow = nullptr; std::vector<remixapi_LightHandle> skyDomes; std::map<uint64_t, remixapi_LightHandle> skyDomeOf;
    std::map<uint64_t, std::array<float, 27>> domeShOf; std::map<remixapi_LightHandle, uint64_t> domeHashOf;
    std::map<uint64_t, std::array<float, 27>> sunShOf;   // every dome bake's harmonics (both sky kinds), for --sun-auto
    std::map<uint64_t, std::pair<float, int>> domeLevelOf;   // dome bake -> mean linear level of its upper half, sky kind (see g_sunFit)
    bool domeGround = false;   // the last BakeSkyDome found the draw below the horizon: ground
    remixapi_LightHandle BakeSkyDome(const Draw& d) {
        domeGround = false;
        if (!haveCam || d.psCb.size() < 67 * 16) return nullptr;
        const float O[3] = {cam.position.x, cam.position.y, cam.position.z};
        const int kind = SkyKind(PsHash(d)); LayerMap M;
        if (kind == 1 && !skyOpaque1.empty()) {   // every opaque shell part, in draw order, each where nothing is yet
            bool any = false;
            for (const Draw* od : skyOpaque1) {
                LayerMap one; if (!BuildOneLayer(*od, O, one)) continue;
                if (!any) { M = std::move(one); any = true; continue; }
                for (size_t o = 0; o < one.px.size(); o += 4) if (M.px[o + 3] <= 0 && one.px[o + 3] > 0) memcpy(&M.px[o], &one.px[o], 16);
            }
            if (!any) return nullptr;
        } else if (!BuildOneLayer(d, O, M)) return nullptr;
        LayerMap lm; const bool layer = g_skyLayerBake && BuildLayerMap(O, lm);
        const uint32_t W = M.w, H = M.h; std::vector<float> A((size_t)W * H);
        for (size_t o = 0; o < (size_t)W * H; o++) {   // premultiplied: sheets over the dome
            float ma = M.px[o * 4 + 3] > (d.r.blendEnable ? 0.5f : 0.0f) ? 1.0f : 0.0f, la = layer ? lm.px[o * 4 + 3] : 0.0f;   // the dome is opaque where it is (a blended dome: where it is more than half there)
            for (int k = 0; k < 3; k++) M.px[o * 4 + k] = (layer ? lm.px[o * 4 + k] * la : 0.0f) + M.px[o * 4 + k] * ma * (1 - la);
            A[o] = la + ma * (1 - la);
        }
        std::vector<float> rowc((size_t)H * 3, 0.0f); std::vector<uint8_t> rowok(H, 0);   // directions nothing covers: the row's own colour
        for (uint32_t y = 0; y < H; y++) {
            double acc[3] = {0, 0, 0}, wa = 0;
            for (uint32_t x = 0; x < W; x++) { size_t o = (size_t)y * W + x; if (A[o] > 0.5f) { for (int k = 0; k < 3; k++) acc[k] += M.px[o * 4 + k] / A[o]; wa += 1; } }
            if (wa > W * 0.02) { rowok[y] = 1; for (int k = 0; k < 3; k++) rowc[y * 3 + k] = (float)(acc[k] / wa); }
        }
        int first = -1, last = -1; for (uint32_t y = 0; y < H; y++) if (rowok[y]) { if (first < 0) first = (int)y; last = (int)y; }
        if (first < 0) return nullptr;
        if (kind == 2 && first >= (int)H / 2 - 4) {   // Besaid beach: the sea bed disc (7340 wide, all below eye level) was taken for the sky: a dark dome light and no sea bed
            if (nGroundLog++ < 6) Log("sky sized draw seq %u ps %016llx lies below the horizon (rows %d..%d): ground, not a sky dome%s", d.r.seq, (unsigned long long)PsHash(d), first, last,
                                      g_skyGround ? "; drawn as scenery" : "");
            domeGround = true; return nullptr;
        }
        for (int y = 0; y < (int)H; y++) if (!rowok[y]) {
            int up = y; while (up >= 0 && !rowok[up]) up--; int dn = y; while (dn < (int)H && !rowok[dn]) dn++;
            int src = up < 0 ? dn : dn >= (int)H ? up : (y - up <= dn - y ? up : dn);
            for (int k = 0; k < 3; k++) rowc[y * 3 + k] = rowc[src * 3 + k];
        }
        Tex t; t.w = W; t.h = H; t.fmt = 87; std::vector<uint8_t> lvl((size_t)W * H * 4); double mean[3] = {0, 0, 0};
        // Remix reads a dome light texture as linear (dome1: the display values showed 3 x too bright). Stored linear, scaled
        // up to use the 8 bits (a dark sky would band), the scale taken back out of the light's radiance.
        // Horizon fog. The game fogs the sky and the far scenery by the same capped amount (FogLimit). Remix's fog has no cap,
        // so far scenery gets more (FogDraw) and came out as a pale cut-out against a sky that kept the game's amount (bank4).
        // The sky takes what a surface at the scene's edge gets: the fog of a layer skyFogH thick, seen along the direction.
        float sfDens = 0, sfLim = 0, sfR = 0, sfH = 0, sfT[3] = {0, 0, 0};
        if (g_skyFog && g_fog == 2 && fog.have && fog.limit < 0.99f) {
            const float tL = powf(std::min(1.0f, fog.limit), 1.0f / fog.curve), zL = fog.nearZ + tL * (fog.farZ - fog.nearZ);
            const float a = std::min(0.97f, std::max(0.01f, fog.limit * g_fogStrength)), zM = zL + g_fogMatch * (fog.farZ - zL);
            sfDens = -logf(1.0f - a) / zM; sfLim = fog.limit; sfR = g_skyFogReach * fog.farZ; sfH = g_skyFogHeight * sfR;
            for (int k = 0; k < 3; k++) { float x = std::max(0.0f, fog.color[k]); sfT[k] = std::min(1.0f, std::max(0.0f, std::min(x, 0.4f) * 2.1f + std::min(std::max(x, 0.4f), 0.58f) * 1.08f - 0.47f)); }
        }
        float linMax = 1e-6f; double sh[9][3] = {}, lev = 0, levW = 0;
        for (uint32_t y = 0; y < H; y++) {
            float wFog = 0;
            if (sfDens > 0) {
                const float lat = (0.5f - (y + 0.5f) / H) * 3.14159265f, sinE = sinf(std::max(0.0f, lat));
                const float fS = 1.0f - expf(-sfDens * std::min(sfR, sfH / std::max(sinE, 1e-4f)));
                wFog = fS > sfLim ? (fS - sfLim) / (1.0f - sfLim) : 0.0f;   // the bake already holds the game's own amount
            }
            for (uint32_t x = 0; x < W; x++) {
                size_t o = (size_t)y * W + x;
                for (int k = 0; k < 3; k++) { float v = std::min(1.0f, std::max(0.0f, M.px[o * 4 + k] + rowc[y * 3 + k] * (1 - A[o]))); v += wFog * (sfT[k] - v); mean[k] += v; v = powf(v, 2.2f); M.px[o * 4 + k] = v; linMax = std::max(linMax, v); }
                if (y * 2 < H) {   // the dome's light on the scene: upper hemisphere only, the ground hides the rest
                    const float lat = (0.5f - (y + 0.5f) / H) * 3.14159265f, az = ((x + 0.5f) / W - 0.5f) * 6.2831853f, cl = cosf(lat);
                    const float dx = cl * cosf(az), dy = sinf(lat), dz = cl * sinf(az), dw = cl * (6.2831853f / W) * (3.14159265f / H);
                    const float b[9] = {0.282095f, 0.488603f * dy, 0.488603f * dz, 0.488603f * dx, 1.092548f * dx * dy, 1.092548f * dy * dz, 0.315392f * (3 * dz * dz - 1), 1.092548f * dx * dz, 0.546274f * (dx * dx - dy * dy)};
                    for (int i = 0; i < 9; i++) for (int k = 0; k < 3; k++) sh[i][k] += (double)M.px[o * 4 + k] * b[i] * dw;
                    lev += (0.2126 * M.px[o * 4] + 0.7152 * M.px[o * 4 + 1] + 0.0722 * M.px[o * 4 + 2]) * dw; levW += dw;
                }
            }
        }
        const float linScale = 0.98f / linMax;
        for (size_t o = 0; o < (size_t)W * H; o++) { uint8_t* q = &lvl[o * 4]; for (int k = 0; k < 3; k++) q[2 - k] = (uint8_t)lroundf(M.px[o * 4 + k] * linScale * 255); q[3] = 255; }
        uint32_t w = W, h = H;
        while (true) {
            t.subs.push_back(Sub{w, h, w * 4, h, w * h * 4}); t.data.insert(t.data.end(), lvl.begin(), lvl.end());
            if (w == 1 && h == 1) break;
            uint32_t nw = std::max(1u, w / 2), nh = std::max(1u, h / 2); std::vector<uint8_t> nl2((size_t)nw * nh * 4);
            for (uint32_t y = 0; y < nh; y++) for (uint32_t x = 0; x < nw; x++) for (int k = 0; k < 4; k++) {
                uint32_t xa = std::min(w - 1, x * 2), xb = std::min(w - 1, x * 2 + 1), ya = std::min(h - 1, y * 2), yb = std::min(h - 1, y * 2 + 1);
                nl2[((size_t)y * nw + x) * 4 + k] = (uint8_t)((lvl[((size_t)ya * w + xa) * 4 + k] + lvl[((size_t)ya * w + xb) * 4 + k] + lvl[((size_t)yb * w + xa) * 4 + k] + lvl[((size_t)yb * w + xb) * 4 + k] + 2) / 4);
            }
            lvl.swap(nl2); w = nw; h = nh;
        }
        t.mips = (uint32_t)t.subs.size();
        uint64_t hsh = Fnv(t.data.data(), t.data.size(), 0xd03eULL + W);
        { const float rad2 = g_skyBakeGain * g_skyDomeGain * (kind == 1 ? g_skyDome1Gain : 1.0f); std::array<float, 27> s2;
          for (int i = 0; i < 9; i++) for (int k = 0; k < 3; k++) s2[i * 3 + k] = (float)sh[i][k] * rad2;
          sunShOf[hsh] = s2; domeLevelOf[hsh] = {levW > 0 ? (float)(lev / levW) : 0.0f, kind}; }
        if (kind == 1) {
            const float rad = g_skyBakeGain * g_skyDomeGain * g_skyDome1Gain; std::array<float, 27> s;
            for (int i = 0; i < 9; i++) for (int k = 0; k < 3; k++) s[i * 3 + k] = (float)sh[i][k] * rad;
            domeShOf[hsh] = s;
        }
        auto mit = skyDomeOf.find(hsh); if (mit != skyDomeOf.end()) return mit->second;
        wchar_t name[64]; swprintf(name, 64, L"\\tex\\skydome-%016llx.dds", (unsigned long long)hsh);
        static std::wstring keep[16]; static int nkeep = 0; std::wstring& path = keep[nkeep++ % 16]; path = runDir + name;
        if (!WriteDds(path, t)) { Log("sky dome: writing %ls failed", name); return nullptr; }
        // Remix: uv = (0.5 + atan2(x, y) / 2pi, acos(z) / pi) in dome space; the map: u = 0.5 + atan2(wz, wx) / 2pi, v = acos(wy) / pi.
        // So dome x = world z, dome y = world x, dome z = world y; the transform is dome -> world.
        remixapi_LightInfoDomeEXT dome{}; dome.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DOME_EXT; dome.colorTexture = path.c_str();
        const float dm[3][4] = {{0, 1, 0, 0}, {0, 0, 1, 0}, {1, 0, 0, 0}}; memcpy(dome.transform.matrix, dm, sizeof(dm));
        remixapi_LightInfo li{}; li.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO; li.hash = hsh; li.pNext = &dome;
        const float domeRad = g_skyBakeGain * g_skyDomeGain * (kind == 1 ? g_skyDome1Gain : 1.0f) / linScale; li.radiance = {domeRad, domeRad, domeRad};
        remixapi_LightHandle lh = nullptr;
        if (rx.CreateLight(&li, &lh) != REMIXAPI_ERROR_CODE_SUCCESS || !lh) { Log("sky dome: CreateLight failed"); return nullptr; }
        skyDomes.push_back(lh); skyDomeOf[hsh] = lh; domeHashOf[lh] = hsh; const double n = (double)W * H;
        if (kind == 1) { const float up[3] = {0, 1, 0}, side[3] = {0, 0, -1}; float eu[3], es[3]; const auto& s = domeShOf[hsh]; float keep[9][3]; memcpy(keep, g_domeSh, sizeof(keep)); memcpy(g_domeSh, s.data(), sizeof(keep)); DomeIrr(up, eu); DomeIrr(side, es); memcpy(g_domeSh, keep, sizeof(keep));
            Log("sky dome light on the scene: facing up %.3f %.3f %.3f, facing -z %.3f %.3f %.3f (white surface shows)", eu[0], eu[1], eu[2], es[0], es[1], es[2]); }
        Log("sky dome (kind %d sky, fog limit %.2f, %zu sheets%s): %ux%u %ls from %.0f %.0f %.0f, rows %d..%d covered, mean %.3f %.3f %.3f, radiance %.2f, level %.3f", kind,
            fog.have ? fog.limit : 0.0f, skyLayers.size(), layer ? "" : " not composited", W, H, name, O[0], O[1], O[2], first, last, mean[0] / n, mean[1] / n, mean[2] / n, domeRad, levW > 0 ? lev / levW : 0.0);
        return lh;
    }
    remixapi_MaterialHandle BakeSky(const Draw& d, std::vector<remixapi_HardcodedVertex>& verts, std::vector<uint32_t>& idx, uint32_t texId, const float* xf) {
        const int kind = SkyKind(PsHash(d));
        if (!g_skyBake || !kind || d.r.blendEnable || g_fxHdr.size() != verts.size() * 4 || idx.size() < 3) return nullptr;
        if (d.psCb.size() < 67 * 16) return nullptr;
        auto tit = sc.texs.find(texId); if (tit == sc.texs.end()) return nullptr;
        DecTex dt; if (!DecodeMip(tit->second, g_skyBakeW, dt)) return nullptr;
        float umin = 1e30f, umax = -1e30f;
        for (uint32_t i : idx) { umin = std::min(umin, verts[i].texcoord[0]); umax = std::max(umax, verts[i].texcoord[0]); }
        const float ur = umax - umin; if (!(ur > 1e-4f) || ur > 8.0f) return nullptr;
        float vmin = 0, vr = 1;   // kind 1: v is 0..1 (as before); kind 2: whatever the dome uses
        if (kind == 2) {
            float vmax = -1e30f; vmin = 1e30f;
            for (uint32_t i : idx) { vmin = std::min(vmin, verts[i].texcoord[1]); vmax = std::max(vmax, verts[i].texcoord[1]); }
            vr = vmax - vmin; if (!(vr > 1e-4f) || vr > 8.0f) return nullptr;
        }
        const uint32_t W = std::min<uint32_t>(kind == 2 ? 4096 : 8192, ((uint32_t)ceilf(dt.w * ur) + 3) & ~3u), H = kind == 2 ? std::min<uint32_t>(2048, ((uint32_t)ceilf(dt.h * vr) + 3) & ~3u) : dt.h;
        std::vector<float> vc((size_t)W * H * 3, 0.0f), wp((size_t)W * H * 3, 0.0f); std::vector<uint8_t> cov((size_t)W * H, 0);
        for (size_t t = 0; t + 2 < idx.size(); t += 3) {   // dome in texel space, raw COLOR and world position interpolated
            float X[3], Y[3], P[3][3]; const float* C[3];
            for (int e = 0; e < 3; e++) {
                X[e] = (verts[idx[t + e]].texcoord[0] - umin) / ur * W; Y[e] = (verts[idx[t + e]].texcoord[1] - vmin) / vr * H; C[e] = &g_fxHdr[idx[t + e] * 4];
                const float* p = verts[idx[t + e]].position;
                for (int r = 0; r < 3; r++) P[e][r] = xf[r * 4] * p[0] + xf[r * 4 + 1] * p[1] + xf[r * 4 + 2] * p[2] + xf[r * 4 + 3];
            }
            float area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]); if (fabsf(area) < 1e-9f) continue;
            int x0 = std::max(0, (int)floorf(std::min(X[0], std::min(X[1], X[2])))), x1 = std::min((int)W - 1, (int)ceilf(std::max(X[0], std::max(X[1], X[2]))));
            int y0 = std::max(0, (int)floorf(std::min(Y[0], std::min(Y[1], Y[2])))), y1 = std::min((int)H - 1, (int)ceilf(std::max(Y[0], std::max(Y[1], Y[2]))));
            for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
                float px = x + 0.5f, py = y + 0.5f;
                float b0 = ((X[1] - px) * (Y[2] - py) - (X[2] - px) * (Y[1] - py)) / area, b1 = ((X[2] - px) * (Y[0] - py) - (X[0] - px) * (Y[2] - py)) / area, b2 = 1 - b0 - b1;
                if (b0 < -1e-4f || b1 < -1e-4f || b2 < -1e-4f) continue;
                size_t o = (size_t)y * W + x; cov[o] = 1;
                for (int k = 0; k < 3; k++) { vc[o * 3 + k] = b0 * C[0][k] + b1 * C[1][k] + b2 * C[2][k]; wp[o * 3 + k] = b0 * P[0][k] + b1 * P[1][k] + b2 * P[2][k]; }
            }
        }
        size_t ncov = 0; double mean[3] = {0, 0, 0};
        for (size_t o = 0; o < cov.size(); o++) if (cov[o]) { ncov++; for (int k = 0; k < 3; k++) mean[k] += vc[o * 3 + k]; }
        if (!ncov) return nullptr;
        for (int pass = 0; pass < 4; pass++) {   // grow the covered area a few texels (filtering at triangle / seam edges)
            std::vector<uint8_t> nc = cov;
            for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
                size_t o = (size_t)y * W + x; if (cov[o]) continue;
                float acc[3] = {0, 0, 0}, accp[3] = {0, 0, 0}; int n = 0;
                for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
                    int xx = (int)x + dx, yy = (int)y + dy; if (xx < 0 || yy < 0 || xx >= (int)W || yy >= (int)H) continue;
                    size_t q = (size_t)yy * W + xx; if (!cov[q]) continue; for (int k = 0; k < 3; k++) { acc[k] += vc[q * 3 + k]; accp[k] += wp[q * 3 + k]; } n++; }
                if (n) { for (int k = 0; k < 3; k++) { vc[o * 3 + k] = acc[k] / n; wp[o * 3 + k] = accp[k] / n; } nc[o] = 1; }
            }
            cov.swap(nc);
        }
        for (size_t o = 0; o < cov.size(); o++) if (!cov[o]) for (int k = 0; k < 3; k++) vc[o * 3 + k] = (float)(mean[k] / ncov);
        LayerMap lm; float O[3] = {0, 0, 0};
        if (haveCam) { O[0] = cam.position.x; O[1] = cam.position.y; O[2] = cam.position.z; }
        const bool layer = g_skyLayerBake && BuildLayerMap(O, lm);
        double layerA = 0; size_t layerN = 0;
        const float* cb = reinterpret_cast<const float*>(d.psCb.data());
        const float *c53 = cb + 53 * 4, *c63 = cb + 63 * 4, *c65 = cb + 65 * 4;
        Tex t; t.w = W; t.h = H; t.fmt = 87;
        std::vector<uint8_t> lvl((size_t)W * H * 4);
        for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
            size_t o = (size_t)y * W + x; float tx[4];
            SampleTex(dt, umin + (x + 0.5f) / W * ur, vmin + (y + 0.5f) / H * vr, tx);
            float out[4], vcol[4] = {vc[o * 3], vc[o * 3 + 1], vc[o * 3 + 2], 1.0f};
            SkyShade(kind, cb, tx, vcol, out, SkyVar(PsHash(d)));
            if (layer && cov[o]) {
                float w[3] = {wp[o * 3] - O[0], wp[o * 3 + 1] - O[1], wp[o * 3 + 2] - O[2]}, mx, my, l[4];
                DirToMap(w, lm.w, lm.h, mx, my); SampleMap(lm, mx, my, l);
                for (int k = 0; k < 3; k++) out[k] = l[k] * l[3] + out[k] * (1 - l[3]);
                layerA += l[3]; layerN++;
            }
            uint8_t* q = &lvl[o * 4]; q[0] = (uint8_t)lroundf(out[2] * 255); q[1] = (uint8_t)lroundf(out[1] * 255); q[2] = (uint8_t)lroundf(out[0] * 255); q[3] = 255;
        }
        uint32_t w = W, h = H;   // mip chain, 2 x 2 box
        while (true) {
            t.subs.push_back(Sub{w, h, w * 4, h, w * h * 4}); t.data.insert(t.data.end(), lvl.begin(), lvl.end());
            if (w == 1 && h == 1) break;
            uint32_t nw = std::max(1u, w / 2), nh = std::max(1u, h / 2); std::vector<uint8_t> nl((size_t)nw * nh * 4);
            for (uint32_t y = 0; y < nh; y++) for (uint32_t x = 0; x < nw; x++) for (int k = 0; k < 4; k++) {
                uint32_t xa = std::min(w - 1, x * 2), xb = std::min(w - 1, x * 2 + 1), ya = std::min(h - 1, y * 2), yb = std::min(h - 1, y * 2 + 1);
                nl[((size_t)y * nw + x) * 4 + k] = (uint8_t)((lvl[((size_t)ya * w + xa) * 4 + k] + lvl[((size_t)ya * w + xb) * 4 + k] + lvl[((size_t)yb * w + xa) * 4 + k] + lvl[((size_t)yb * w + xb) * 4 + k] + 2) / 4);
            }
            lvl.swap(nl); w = nw; h = nh;
        }
        t.mips = (uint32_t)t.subs.size();
        uint64_t hsh = Fnv(t.data.data(), t.data.size(), 0x5c7ULL + W);
        for (size_t i = 0; i < verts.size(); i++) { verts[i].texcoord[0] = (verts[i].texcoord[0] - umin) / ur; verts[i].texcoord[1] = (verts[i].texcoord[1] - vmin) / vr; }
        if (kind == 2) for (auto& v : verts) v.color = 0xFFFFFFFF;   // the vertex colour is in the bake; Remix would multiply it in again (dark, panel edges)
        auto mit = skyMats.find(hsh); if (mit != skyMats.end()) return mit->second;
        wchar_t name[64]; swprintf(name, 64, L"\\tex\\sky-%016llx.dds", (unsigned long long)hsh);
        static std::wstring keep[64]; static int nkeep = 0; std::wstring& path = keep[nkeep++ % 64]; path = runDir + name;
        if (!WriteDds(path, t)) { Log("sky bake: writing %ls failed", name); return nullptr; }
        remixapi_MaterialInfoOpaqueEXT op{}; op.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
        op.albedoConstant = {0, 0, 0}; op.opacityConstant = 1; op.roughnessConstant = 1; op.metallicConstant = 0; op.alphaTestType = 7;
        if (g_skyOpen) { op.blendType_hasvalue = 1; op.blendType_value = g_skyOpen > 1 ? g_skyOpen - 2 : 1; }
        remixapi_MaterialInfo mi{}; mi.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO; mi.pNext = &op; mi.hash = hsh + (uint64_t)g_skyOpen * 0x0b3e;
        mi.emissiveTexture = path.c_str(); mi.emissiveIntensity = g_skyBakeGain; mi.emissiveColorConstant = {0, 0, 0};
        mi.spriteSheetRow = 1; mi.spriteSheetCol = 1; mi.filterMode = 1; mi.wrapModeU = 1; mi.wrapModeV = 1;
        remixapi_MaterialHandle mh = nullptr;
        if (rx.CreateMaterial(&mi, &mh) != REMIXAPI_ERROR_CODE_SUCCESS) { nMatFail++; Log("sky bake: CreateMaterial failed"); return nullptr; }
        nMat++; skyMats[hsh] = mh;
        Log("sky bake (kind %d, fog limit %.2f, v %.3f..%.3f, %zu layers): tex %u (%ux%u) u %.3f..%.3f -> %ux%u %ls, COLOR mean %.2f %.2f %.2f, cb63 %.2f cb65 %.2f cb53 %.2f, layer %s (from %.0f %.0f %.0f, mean alpha %.3f)", kind, fog.have ? fog.limit : 0.0f, vmin, vmin + vr, skyLayers.size(), texId, tit->second.w, tit->second.h,
            umin, umax, W, H, name, mean[0] / ncov, mean[1] / ncov, mean[2] / ncov, c63[0], c65[0], c53[0], layer ? "yes" : "no", O[0], O[1], O[2], layerN ? layerA / layerN : 0.0);
        return mh;
    }
    const DecTex* DecFor(uint32_t texId) {
        auto it = decs.find(texId); if (it != decs.end()) return it->second.w ? &it->second : nullptr;
        DecTex& d = decs[texId]; auto t = sc.texs.find(texId);
        if (t == sc.texs.end() || !DecodeMip(t->second, 256, d)) { d = DecTex{}; return nullptr; }
        return &d;
    }
    // stats
    int nDds = 0, nDdsFail = 0, nTexMissing = 0, nFxSurfLog = 0, nMat = 0, nMatFail = 0, nMeshFail = 0, nInsane = 0;
    // Geometry sanity before it reaches Remix: a non-finite or absurd vertex / transform can hang BVH traversal (the GPU
    // crash, VK_ERROR_DEVICE_LOST, 16:21 in the first play-through past the intro, right at a scene fade).
    static constexpr float kSaneLimit = 1.0e6f;   // world units (1 ~ 10 cm): 100 km
    bool SaneVerts(const std::vector<remixapi_HardcodedVertex>& verts, const char* what) {
        for (const auto& v : verts) for (int k = 0; k < 3; k++)
            if (!std::isfinite(v.position[k]) || fabsf(v.position[k]) > kSaneLimit) {
                if (nInsane++ < 20) Log("insane %s vertex (%g %g %g) of %zu: mesh dropped", what, v.position[0], v.position[1], v.position[2], verts.size());
                return false;
            }
        return true;
    }
    std::map<std::string, int> skipReasons;
    int lastStatic = 0, lastSkinned = 0, lastSky = 0, lastAlpha = 0, lastSkip = 0, lastFx = 0, lastUi = 0; size_t lastTris = 0;
    int waterBelowNow = 0, waterBelowLogged = 0, nWaterBelowLog = 0;   // water sheets seen from below this frame; the count last logged
    std::vector<remixapi_HardcodedVertex> floorV; std::vector<uint32_t> floorI; float floorTop = 1e30f; int nFloorLog = 0;   // --water-floor
    remixapi_MaterialHandle floorMat = nullptr;
    struct BgMesh { remixapi_MeshHandle h = nullptr; uint64_t last = 0; }; std::map<uint64_t, BgMesh> bgMeshes; uint64_t bgFrameNo = 0; int nBgCutLog = 0;   // --bg-cutout
    std::map<uint32_t, TexFile> cutDds; std::map<uint32_t, remixapi_MaterialHandle> bgCutMats;
    struct WaterBox { float y, lo[2], hi[2]; }; std::vector<WaterBox> waterBoxes;   // --water-hull: this frame's flat water seen from above (y, x / z extent)
    struct HullCand { size_t i; float lo[3], hi[3]; uint32_t seq; }; std::vector<HullCand> hullCand; int hullLogged = -1, nHullLog = 0;
    struct FlatSea { bool have = false; float y = 0, k = 0.1f, wind = 1; uint32_t tex = 0; int mode = 0, alphaRef = 0; Inst in{}; } flatSea;   // --water-horizon
    std::vector<HullCand> skirtCand; int nHorizonLog = 0;
    float bmin[3] = {1e30f, 1e30f, 1e30f}, bmax[3] = {-1e30f, -1e30f, -1e30f};

    const TexFile* DdsFor(uint32_t texId, float scale = 1.0f) {
        uint64_t dkey = texId | (scale != 1.0f ? (uint64_t)lroundf(scale * 1000.0f) << 32 : 0);
        auto di = ddsOf.find(dkey); if (di != ddsOf.end()) return &di->second;
        TexFile tf;
        auto tit = sc.texs.find(texId);
        if (tit != sc.texs.end()) {
            const Tex& t = tit->second;
            tf.hash = Fnv(t.data.data(), t.data.size(), t.fmt * 31ULL + t.w);
            if (scale != 1.0f) { int32_t sk = (int32_t)lroundf(scale * 1000.0f); tf.hash = Fnv(&sk, sizeof(sk), tf.hash); }
            wchar_t name[64];
            if (g_texMips < 99) swprintf(name, 64, L"\\tex\\%016llx-m%d.dds", (unsigned long long)tf.hash, g_texMips);
            else swprintf(name, 64, L"\\tex\\%016llx.dds", (unsigned long long)tf.hash);
            std::wstring p = runDir + name;
            if (WriteDds(p, t, scale)) { tf.path = p; nDds++; } else nDdsFail++;
            if (t.w >= 1024 || t.h >= 1024) Log("texture %u: %ux%u fmt %u mips %u subs %zu data %zu -> %ls", texId, t.w, t.h, t.fmt, t.mips, t.subs.size(), t.data.size(), name);
        } else if (texId && nTexMissing++ < 12) Log("texture %u: not in the scene (material gets a white albedo)", texId);
        return &(ddsOf[dkey] = tf);
    }
    // PBR maps of a texture (see g_pbrDir), found by the hash of its unscaled content: the name pbr_export.py gave its picture.
    struct PbrFiles { std::wstring n, r, m; };
    std::map<uint32_t, PbrFiles> pbrOf; int nPbr = 0; bool pbrDirFull = false;
    const PbrFiles* PbrFor(uint32_t texId) {
        auto pi = pbrOf.find(texId); if (pi != pbrOf.end()) return &pi->second;
        PbrFiles pf; auto tit = sc.texs.find(texId);
        if (tit != sc.texs.end() && !g_pbrDir.empty()) {
            const Tex& t = tit->second; wchar_t name[40]; swprintf(name, 40, L"\\%016llx_", (unsigned long long)Fnv(t.data.data(), t.data.size(), t.fmt * 31ULL + t.w));
            if (!pbrDirFull) {   // once: a full path without ".." (a relative folder is under the run folder); Remix crashed on "host\..\pbr\dds" (12 Dec 2026)
                std::wstring p = g_pbrDir.size() > 1 && g_pbrDir[1] == L':' ? g_pbrDir : runDir + L"\\" + g_pbrDir; wchar_t full[1024];
                DWORD k = GetFullPathNameW(p.c_str(), 1024, full, nullptr); if (k > 0 && k < 1024) p = full;
                g_pbrDir = p; pbrDirFull = true; Log("pbr maps folder: %ls", g_pbrDir.c_str());
            }
            const std::wstring base = g_pbrDir + name; std::wstring* slot[3] = {&pf.n, &pf.r, &pf.m}; const wchar_t* ext[3] = {L"n.dds", L"r.dds", L"m.dds"};
            for (int k = 0; k < 3; k++) { std::wstring p = base + ext[k]; if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) *slot[k] = p; }
            if (!pf.n.empty() || !pf.r.empty() || !pf.m.empty()) nPbr++;
        }
        return &(pbrOf[texId] = pf);
    }
    static constexpr uint32_t kProbeBandsTex = 0xFFFFFFF0u;
    // Emission mask copy of an effect texture (see WriteMaskDds) for the baked pieces.
    const TexFile* MaskDdsFor(uint32_t texId) {
        uint64_t dkey = texId | (2ULL << 48);
        auto di = ddsOf.find(dkey); if (di != ddsOf.end()) return &di->second;
        TexFile tf;
        if (texId == kProbeBandsTex) {   // --fx-probe flag 16: 64 x 16 white, alpha bands 255 / 128 / 64 / 32 (16 texels each)
            std::wstring p = runDir + L"\\tex\\probe-bands.dds";
            if (FILE* f = _wfopen(p.c_str(), L"wb")) {
                uint32_t h[31] = {};
                h[0] = 124; h[1] = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000; h[2] = 16; h[3] = 64; h[4] = 64 * 4; h[6] = 1;
                h[18] = 32; h[19] = 0x41; h[21] = 32; h[22] = 0xff0000; h[23] = 0xff00; h[24] = 0xff; h[25] = 0xff000000; h[26] = 0x1000;
                fwrite("DDS ", 1, 4, f); fwrite(h, 4, 31, f);
                for (int y = 0; y < 16; y++) for (int x = 0; x < 64; x++) { static const uint8_t ab[4] = {255, 128, 64, 32}; uint8_t px[4] = {255, 255, 255, ab[x / 16]}; fwrite(px, 1, 4, f); }
                fclose(f); tf.path = p; tf.hash = 0x70726f6265ULL;
            }
            return &(ddsOf[dkey] = tf);
        }
        auto tit = sc.texs.find(texId);
        if (tit != sc.texs.end()) {
            const Tex& t = tit->second;
            tf.hash = Fnv(t.data.data(), t.data.size(), t.fmt * 31ULL + t.w) ^ 0x6d61736bULL;
            wchar_t name[64]; swprintf(name, 64, g_fxMaskOneMip ? L"\\tex\\%016llx-mask3s.dds" : g_fxMaskLinear ? L"\\tex\\%016llx-mask2.dds" : L"\\tex\\%016llx-mask3.dds", (unsigned long long)tf.hash);
            std::wstring p = runDir + name;
            if (WriteMaskDds(p, t)) { tf.path = p; nDds++; } else nDdsFail++;
        }
        return &(ddsOf[dkey] = tf);
    }
    // Water ripples: the game's tangent-space normal map (NormalMapSampler; it adds a second, scrolling one) converted to the
    // unsigned octahedral hemisphere encoding Remix reads (hemisphereDirectionToUnsignedOctahedral in its packing.slangh).
    std::map<std::pair<uint32_t, float>, TexFile> waterNormals;   // by texture and ripple strength (from above, from below)
    const TexFile* WaterNormalFor(uint32_t texId, float ripple) {
        const auto wk = std::make_pair(texId, ripple);
        auto it = waterNormals.find(wk); if (it != waterNormals.end()) return it->second.path.empty() ? nullptr : &it->second;
        TexFile& tf = waterNormals[wk];
        auto tit = sc.texs.find(texId); if (tit == sc.texs.end()) { Log("water normal map: tex %u not there", texId); return nullptr; }
        DecTex dt; if (!DecodeMip(tit->second, 1024, dt)) { Log("water normal map: tex %u (fmt %u) not decodable", texId, tit->second.fmt); return nullptr; }
        Tex t; t.w = dt.w; t.h = dt.h; t.fmt = 87; std::vector<uint8_t> lvl((size_t)dt.w * dt.h * 4); double mean[3] = {0, 0, 0};
        for (size_t o = 0; o < (size_t)dt.w * dt.h; o++) {
            float nx = (dt.px[o * 4] * 2 - 1) * ripple, ny = (dt.px[o * 4 + 1] * 2 - 1) * ripple, nz = std::max(dt.px[o * 4 + 2] * 2 - 1, 0.02f);
            float l = sqrtf(nx * nx + ny * ny + nz * nz); nx /= l; ny /= l; nz /= l; mean[0] += nx; mean[1] += ny; mean[2] += nz;
            float k = 1.0f / (fabsf(nx) + fabsf(ny) + nz), px = nx * k, py = ny * k;
            uint8_t* q = &lvl[o * 4]; q[2] = (uint8_t)lroundf(((px + py) * 0.5f + 0.5f) * 255); q[1] = (uint8_t)lroundf(((px - py) * 0.5f + 0.5f) * 255); q[0] = 0; q[3] = 255;
        }
        uint32_t w = dt.w, h = dt.h;
        while (true) {
            t.subs.push_back(Sub{w, h, w * 4, h, w * h * 4}); t.data.insert(t.data.end(), lvl.begin(), lvl.end());
            if (w == 1 && h == 1) break;
            uint32_t nw = std::max(1u, w / 2), nh = std::max(1u, h / 2); std::vector<uint8_t> nl((size_t)nw * nh * 4);
            for (uint32_t y = 0; y < nh; y++) for (uint32_t x = 0; x < nw; x++) for (int c = 0; c < 4; c++) {
                uint32_t xa = std::min(w - 1, x * 2), xb = std::min(w - 1, x * 2 + 1), ya = std::min(h - 1, y * 2), yb = std::min(h - 1, y * 2 + 1);
                nl[((size_t)y * nw + x) * 4 + c] = (uint8_t)((lvl[((size_t)ya * w + xa) * 4 + c] + lvl[((size_t)ya * w + xb) * 4 + c] + lvl[((size_t)yb * w + xa) * 4 + c] + lvl[((size_t)yb * w + xb) * 4 + c] + 2) / 4);
            }
            lvl.swap(nl); w = nw; h = nh;
        }
        t.mips = (uint32_t)t.subs.size();
        uint64_t hsh = Fnv(t.data.data(), t.data.size(), 0x77a7e2ULL);
        wchar_t name[64]; swprintf(name, 64, L"\\tex\\waternrm-%016llx.dds", (unsigned long long)hsh);
        std::wstring path = runDir + name;
        if (!WriteDds(path, t)) { Log("water normal map: writing %ls failed", name); return nullptr; }
        tf.path = path; tf.hash = hsh; size_t n = (size_t)dt.w * dt.h;
        Log("water normal map: tex %u (%ux%u fmt %u) -> %ls, mean normal %.3f %.3f %.3f, ripple x %.2f", texId, tit->second.w, tit->second.h, tit->second.fmt, name, mean[0] / n, mean[1] / n, mean[2] / n, ripple);
        return &tf;
    }
    const TexFile* CutDdsFor(uint32_t texId) {   // --bg-cutout: the texture's alpha with black colour, or nullptr when no texel is see-through
        auto it = cutDds.find(texId); if (it != cutDds.end()) return it->second.path.empty() ? nullptr : &it->second;
        TexFile& tf = cutDds[texId];
        auto tit = sc.texs.find(texId); if (tit == sc.texs.end()) return nullptr;
        DecTex dt; if (!DecodeMip(tit->second, 4096, dt)) return nullptr;
        const size_t n = (size_t)dt.w * dt.h; size_t clear = 0; for (size_t o = 0; o < n; o++) clear += dt.px[o * 4 + 3] < 0.5f;
        if (!clear) return nullptr;
        Tex t; t.w = dt.w; t.h = dt.h; t.fmt = 87; t.mips = 1; std::vector<uint8_t> lvl(n * 4, 0);
        for (size_t o = 0; o < n; o++) lvl[o * 4 + 3] = (uint8_t)lroundf(std::min(1.0f, std::max(0.0f, dt.px[o * 4 + 3])) * 255);
        t.subs.push_back(Sub{dt.w, dt.h, dt.w * 4, dt.h, (uint32_t)(n * 4)}); t.data = lvl;
        tf.hash = Fnv(lvl.data(), lvl.size(), 0x637574ULL); wchar_t name[64]; swprintf(name, 64, L"\\tex\\%016llx-cut.dds", (unsigned long long)tf.hash);
        const std::wstring p = runDir + name; if (WriteDds(p, t)) tf.path = p;
        Log("painted background: tex %u (%ux%u) has see-through texels (%.0f%%): alpha tested%s", texId, dt.w, dt.h, 100.0 * clear / n, tf.path.empty() ? ", writing FAILED" : "");
        return tf.path.empty() ? nullptr : &tf;
    }
    remixapi_MaterialHandle BgCutMaterial(uint32_t texId, const TexFile* cut) {   // emits the picture, black albedo for its alpha test
        auto it = bgCutMats.find(texId); if (it != bgCutMats.end()) return it->second;
        const TexFile* tf = DdsFor(texId);
        remixapi_MaterialInfoOpaqueEXT op{}; op.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
        op.albedoConstant = {0, 0, 0}; op.opacityConstant = 1; op.roughnessConstant = 1; op.metallicConstant = 0; op.alphaTestType = 6; op.alphaReferenceValue = 128;
        remixapi_MaterialInfo mi{}; mi.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO; mi.pNext = &op; mi.hash = Fnv(&cut->hash, 8, tf->hash ^ 0x6267637574ULL);
        mi.albedoTexture = cut->path.c_str(); mi.emissiveTexture = tf->path.empty() ? nullptr : tf->path.c_str(); mi.emissiveIntensity = g_uiIntensity; mi.emissiveColorConstant = {0, 0, 0};
        mi.spriteSheetRow = 1; mi.spriteSheetCol = 1; mi.spriteSheetFps = 0; mi.filterMode = 1; mi.wrapModeU = 1; mi.wrapModeV = 1;
        remixapi_MaterialHandle h = nullptr; if (rx.CreateMaterial(&mi, &h) != REMIXAPI_ERROR_CODE_SUCCESS) h = nullptr;
        return bgCutMats[texId] = h;
    }
    remixapi_MaterialHandle FloorMaterial() {   // --water-floor: dark, rough, no texture
        if (floorMat) return floorMat;
        remixapi_MaterialInfoOpaqueEXT op{}; op.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
        op.albedoConstant = {0.02f, 0.03f, 0.04f}; op.opacityConstant = 1; op.roughnessConstant = 1; op.metallicConstant = 0; op.alphaTestType = 7;
        remixapi_MaterialInfo mi{}; mi.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO; mi.pNext = &op; mi.hash = 0x3A7EF1003A7EF100ULL;
        mi.emissiveIntensity = 0; mi.emissiveColorConstant = {0, 0, 0}; mi.spriteSheetRow = 1; mi.spriteSheetCol = 1; mi.spriteSheetFps = 0; mi.filterMode = 1; mi.wrapModeU = 1; mi.wrapModeV = 1;
        if (rx.CreateMaterial(&mi, &floorMat) != REMIXAPI_ERROR_CODE_SUCCESS) floorMat = nullptr;
        return floorMat;
    }
    remixapi_MaterialHandle MaterialFor(uint32_t texId, int mode, int alphaRef) {
        auto key = std::make_pair(texId, mode | (alphaRef << 8));
        auto it = mats.find(key); if (it != mats.end()) return it->second;
        if (mode & 0x800000) {   // water (see g_water); 0x200000: seen from below (see g_waterRippleBelow)
            const bool below = (mode & 0x200000) != 0; const float ripple = below ? g_waterRippleBelow : g_waterRipple;
            remixapi_MaterialInfoTranslucentEXT tr{}; tr.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
            tr.refractiveIndex = g_waterIor; tr.transmittanceColor = {g_waterColor[0], g_waterColor[1], g_waterColor[2]};
            tr.transmittanceMeasurementDistance = g_waterDist; tr.thinWallThickness_hasvalue = 0; tr.useDiffuseLayer = 0;
            remixapi_MaterialInfo mi{}; mi.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO; mi.pNext = &tr;
            const TexFile* nf = ripple > 0 ? WaterNormalFor(texId, ripple) : nullptr;
            if (nf) mi.normalTexture = nf->path.c_str();
            float pk[6] = {g_waterColor[0], g_waterColor[1], g_waterColor[2], g_waterDist, g_waterIor, ripple}; mi.hash = Fnv(pk, sizeof(pk), (nf ? nf->hash : 0x3A7E2000ULL) + texId + (below ? 0x200000ULL : 0));
            mi.spriteSheetRow = 1; mi.spriteSheetCol = 1; mi.spriteSheetFps = 0; mi.filterMode = 1; mi.wrapModeU = 1; mi.wrapModeV = 1;
            remixapi_MaterialHandle h = nullptr; remixapi_ErrorCode e = rx.CreateMaterial(&mi, &h);
            if (e != REMIXAPI_ERROR_CODE_SUCCESS) { nMatFail++; h = nullptr; } else nMat++;
            Log("water material (normal map tex %u%s): colour %.2f %.2f %.2f at %.0f units, ior %.2f, ripple x %.2f -> %d", texId, below ? ", seen from below" : "", g_waterColor[0], g_waterColor[1], g_waterColor[2], g_waterDist, g_waterIor, ripple, (int)e);
            mats[key] = h; return h;
        }
        const TexFile* tf = DdsFor(texId, ((mode & 0x100000) && !(mode & 4)) ? g_chrTex : 1.0f);   // 0x100000: character (skinned)
        remixapi_MaterialInfoOpaqueEXT op{}; op.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
        op.albedoConstant = {1, 1, 1}; op.opacityConstant = 1; op.roughnessConstant = g_roughness; op.metallicConstant = 0;
        op.alphaTestType = alphaRef > 0 ? 6 : 7; op.alphaReferenceValue = (uint8_t)alphaRef;   // 6 = greater or equal, 7 = always
        if (mode & 1) { op.blendType_hasvalue = 1; op.blendType_value = 0; }
        if (mode & 2) { op.albedoConstant = {0, 0, 0}; op.roughnessConstant = 1; }
        if (mode & 4) { op.blendType_hasvalue = 1; op.blendType_value = 1; if (g_fxUnlit && !(mode & 8)) { op.metallicConstant = 1; op.roughnessConstant = 1; } }   // AlphaEmissive: dst + src * alpha (additive light)
        op.enableDlssControlMask = 1; op.dlssControlMaskIntensity = 1; op.dlssControlMaskToneStrength = 0.3f; op.dlssControlMaskStructuralStrength = 0.7f;
        remixapi_MaterialInfo mi{}; mi.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO; mi.pNext = &op;
        int mk = key.second; mi.hash = Fnv(&mk, sizeof(mk), tf->hash ? tf->hash : 0xFF0000ULL + texId);   // content based: stable across runs
        mi.albedoTexture = tf->path.empty() ? nullptr : tf->path.c_str();
        mi.emissiveIntensity = (mode & 2) ? ((mode & 0x10000) ? g_uiIntensity : g_skyEmissive) : 0; mi.emissiveColorConstant = {0, 0, 0};   // 0x10000: opaque overlay
        if (!g_pbrDir.empty() && !(mode & (2 | 4 | 8 | 0x10000))) {   // not sky, effects, 2D layer, overlay
            const PbrFiles* pf = PbrFor(texId);
            if (!pf->n.empty()) mi.normalTexture = pf->n.c_str();
            if (!pf->r.empty()) op.roughnessTexture = pf->r.c_str();
            if (!pf->m.empty()) { op.metallicTexture = pf->m.c_str(); op.metallicConstant = 1; }
            const uint32_t pk = 0x50425200u | (!pf->n.empty() ? 1 : 0) | (!pf->r.empty() ? 2 : 0) | (!pf->m.empty() ? 4 : 0); mi.hash = Fnv(&pk, sizeof(pk), mi.hash);
        }
        if (mode & 2) { mi.emissiveTexture = mi.albedoTexture; mi.albedoTexture = nullptr; }   // emissive only: the albedo texture
                                                                                             // overrode the black constant (lit sky)
        if (mode & 4) {   // effect: emissive = constant colour (from COLOR0, see MakeFxMesh) masked by the blend opacity
            uint32_t q = (uint32_t)(mode >> 4) & 0xFFF;   // Remix ignores emissiveColorConstant when an emissive texture is set
            mi.emissiveTexture = (g_fxMode == 1 || g_fxMode == 2 || ((mode & 8) && g_uiMode == 1)) ? mi.albedoTexture : nullptr; mi.emissiveIntensity = g_fxMode == 0 ? 0.0f : (mode & 8) ? g_uiIntensity : g_fxIntensity;
            if (g_fxHue && !(mode & 8)) mi.emissiveIntensity *= ((mode >> 16) & 15) * (2.0f / 15.0f) * 0.5f;   // game: tex x 2c = tex x hue x max
            float tint[3] = {1, 1, 1};
            auto tit = sc.texs.find(texId); if (tit != sc.texs.end() && (g_fxMode == 3 || (g_fxTint && !(mode & 8)))) TexTint(tit->second, tint);
            mi.emissiveColorConstant = {((q >> 8) & 15) / 15.0f * tint[0], ((q >> 4) & 15) / 15.0f * tint[1], (q & 15) / 15.0f * tint[2]};
            if (g_fxDebugColor[0] >= 0 && !(mode & 8)) mi.emissiveColorConstant = {g_fxDebugColor[0], g_fxDebugColor[1], g_fxDebugColor[2]};
            if (fxLogged.insert(texId).second) Log("fx material tex %u (%ux%u fmt %u): tint %.2f %.2f %.2f, colour %.2f %.2f %.2f", texId, tit != sc.texs.end() ? tit->second.w : 0,
                                     tit != sc.texs.end() ? tit->second.h : 0, tit != sc.texs.end() ? tit->second.fmt : 0, tint[0], tint[1], tint[2],
                                     mi.emissiveColorConstant.x, mi.emissiveColorConstant.y, mi.emissiveColorConstant.z);
        }
        if ((mode & 0x100000) && !(mode & 6) && g_chrAmbient > 0 && mi.albedoTexture) {   // character ambient (see g_chrAmbient)
            mi.emissiveTexture = mi.albedoTexture; mi.emissiveIntensity = g_chrAmbient; mi.emissiveColorConstant = {1, 1, 1};
            if (g_chrLight) { mi.emissiveIntensity = g_chrLightGain * powf(g_chrLightMax, g_chrLightGamma); const float hk[2] = {mi.emissiveIntensity, (float)g_chrLight}; mi.hash = Fnv(hk, sizeof(hk), mi.hash); }
        }
        const float amb = std::max(g_envAmbient, (mode & 0x1000000) ? g_indoorAmbient : 0.0f);
        if (!(mode & 0x900007) && amb > 0 && mi.albedoTexture) {   // opaque scenery: not character, water, blend, sky, effect
            mi.emissiveTexture = mi.albedoTexture; mi.emissiveIntensity = amb; mi.emissiveColorConstant = {1, 1, 1}; mi.hash = Fnv(&amb, 4, mi.hash);
        }
        if ((mode & 4) && (mode & 0x400000)) {   // baked effect piece (MakeFxMesh): hue x level, brightness in vertex alpha, no texture
            uint32_t q = (uint32_t)(mode >> 4) & 0xFFF;
            float hue[3] = {((q >> 8) & 15) / 15.0f, ((q >> 4) & 15) / 15.0f, (q & 15) / 15.0f};
            if (!g_fxBakeTex) mi.albedoTexture = nullptr;   // else the emission mask (WriteMaskDds): Remix emits the albedo, so the
            else {                                           // original colour came through instead of the hue (pink/cyan speckle,
                const TexFile* tt = MaskDdsFor(texId);       // the beige puff live-v22); the hue rides in the vertex colour
                mi.albedoTexture = tt->path.empty() ? nullptr : tt->path.c_str();
            }
            mi.emissiveTexture = nullptr;
            op.albedoConstant = {hue[0], hue[1], hue[2]}; op.opacityConstant = 1;
            mi.emissiveColorConstant = {hue[0], hue[1], hue[2]};
            mi.emissiveIntensity = BakeLevel((mode >> 16) & 15) * g_fxBakeGain;
        }
        mi.spriteSheetRow = 1; mi.spriteSheetCol = 1; mi.spriteSheetFps = 0;
        mi.filterMode = 1; mi.wrapModeU = 1; mi.wrapModeV = 1;
        remixapi_MaterialHandle h = nullptr;
        remixapi_ErrorCode e = rx.CreateMaterial(&mi, &h);
        if (e != REMIXAPI_ERROR_CODE_SUCCESS) { nMatFail++; Log("CreateMaterial(tex %u) -> %d", texId, (int)e); h = nullptr; } else nMat++;
        mats[key] = h;
        return h;
    }
    // Additive effect mesh: one surface per quantised vertex colour, rgb = min(2 COLOR0.rgb, 1) in 1/15 steps (material key
    // mode = 4 | q << 4); the colour becomes the material's emissive constant, alpha stays per vertex through the blend.
    bool fxAlphaBlendNext = false; int nFogBankLog = 0; std::map<uint32_t, float> fxTexLevel;
    float FxTexLevel(uint32_t texId) {   // alpha-weighted mean of the texture's brightest channel (display values)
        auto it = fxTexLevel.find(texId); if (it != fxTexLevel.end()) return it->second;
        float lv = 1.0f; const DecTex* dt = DecFor(texId);
        if (dt && dt->w) { double sa = 0, sc2 = 0; for (size_t o = 0; o + 3 < dt->px.size(); o += 4) { double a = dt->px[o + 3]; sa += a; sc2 += a * std::max(dt->px[o], std::max(dt->px[o + 1], dt->px[o + 2])); } if (sa > 1e-6) lv = (float)(sc2 / sa); }
        Log("fx texture %u: mean level %.3f", texId, lv);
        return fxTexLevel[texId] = lv;
    }
    float FxBg() const {   // display level behind the scene's effects: from its fog colour through the lit shader's curve
        if (g_fxBg > -1.5f) return std::max(0.0f, g_fxBg);
        if (!fog.have) return 0.0f;
        float l = 0.3f * fog.color[0] + 0.59f * fog.color[1] + 0.11f * fog.color[2];
        float t = std::min(l, 0.4f) * 2.1f + std::min(std::max(l, 0.4f), 0.58f) * 1.08f - 0.47f;
        return std::min(0.25f, std::max(0.0f, 0.65f * t));
    }
    remixapi_MeshHandle MakeFxMesh(uint64_t hash, std::vector<remixapi_HardcodedVertex>& verts, const std::vector<uint32_t>& idx, uint32_t texId, bool ui = false) {
        // The game adds a x colour in display (gamma) space; Remix adds linear light. Over black that is alpha' = a^g. Over a
        // background of display level B the same display step S = a C is worth (B + S)^g - B^g of linear light, far more than
        // S^g when S is small: the ruins' mist (a 0.03..0.11 over B ~ 0.17) rounded to nothing. Un-baked effects use B from the
        // scene (FxBg); an alpha-blended one (fog banks) steps by a (C - B). Faint uniform-colour meshes move brightness from
        // the colour level into the alpha (8 bits of alpha held 1..5 steps).
        fxEmitLast.on = false;
        const float fxB = (!ui && !fxBakeNext) ? FxBg() : 0.0f; const bool fxBlendA = fxAlphaBlendNext; fxAlphaBlendNext = false;
        const float fxT = fxB > 0 ? FxTexLevel(texId) : 1.0f;   // the material emits the colour level whatever the texture's rgb: fold its mean in here
        if (!ui && g_fxAlphaGamma != 1.0f) {
            std::vector<float> A(verts.size()); float amax = 0;
            for (size_t i = 0; i < verts.size(); i++) {
                const uint32_t c = verts[i].color; float a = std::min(1.0f, 2.0f * (c >> 24) / 255.0f), mx = 0;
                for (int j = 0; j < 3; j++) mx = std::max(mx, 2.0f * ((c >> (16 - 8 * j)) & 255) / 255.0f);
                if (fxB > 0 && mx > 1e-3f) {
                    float Cv = std::min(1.0f, mx), S = a * (fxBlendA ? std::max(0.0f, Cv * fxT - fxB) : Cv * fxT) * (fxBlendA ? g_fogBankGain : 1.0f);
                    A[i] = S > 1e-5f ? (powf(fxB + S, g_fxAlphaGamma) - powf(fxB, g_fxAlphaGamma)) / powf(Cv, g_fxAlphaGamma) : 0.0f;
                } else A[i] = powf(a, g_fxAlphaGamma);
                A[i] = std::min(1.0f, A[i]); amax = std::max(amax, A[i]);
            }
            // 8 bits of alpha hold a faint mesh in 1..5 steps: round each vertex up or down by a fixed per-vertex dither so the
            // mean is kept (many sheets overlap). Moving brightness into the vertex rgb instead is not an option: Remix's
            // emission follows the vertex rgb non-linearly (see g_fxHueLum; a 5 x darker colour came out ~40 x dimmer, bank2).
            const float f = 1.0f; const bool dither = fxB > 0 && amax > 0 && amax < 0.08f;
            for (size_t i = 0; i < verts.size(); i++) {
                float q = std::min(1.0f, A[i]) * 0.5f * 255.0f, r = 0.5f;
                if (dither) { uint32_t hsh = (uint32_t)i * 2654435761u; hsh ^= hsh >> 15; hsh *= 2246822519u; hsh ^= hsh >> 13; r = 1.0f - (hsh & 0xFFFF) / 65536.0f; }
                uint32_t na = (uint32_t)std::min(255.0f, floorf(q + r));
                verts[i].color = (verts[i].color & 0x00FFFFFFu) | na << 24;
            }
            if (fxBlendA && amax > 0 && nFogBankLog < 3) { nFogBankLog++; Log("fog bank: %zu vertices, background %.2f, texture level %.2f, alpha' max %.3f%s", verts.size(), fxB, fxT, amax, dither ? ", dithered" : ""); (void)f; }
        }
        std::map<uint32_t, std::vector<uint32_t>> groups;
        auto qOf = [](const float x2c[3]) -> uint32_t {   // hue (4 bits per channel) | level << 12 (max in 2/15 steps, up to 2)
            float mx = std::max(x2c[0], std::max(x2c[1], x2c[2])); uint32_t b = (uint32_t)std::min(15L, lroundf(mx * 7.5f)), q = 0;
            if (!b) return 0;
            for (int j = 0; j < 3; j++) q = (q << 4) | (uint32_t)lroundf(std::max(0.0f, x2c[j]) / mx * 15.0f);
            return q | b << 12;
        };
        const bool bake = !ui && fxBakeNext && g_fxBakeN > 0 && g_fxHdr.size() == verts.size() * 4 && !(fxBakeNearLimit && fxBakeBgNext >= 0) && !(fxBakeFarLimit && fxBakeBgNext < 0);
        const bool sheetBake = fxBakeSheet; fxLastBaked = false;
        fxBakeNext = false; fxBakeNearLimit = false; fxBakeFarLimit = false; fxBakeSheet = false;
        const double tBake = bake ? Now() : 0;
        if (bake) {   // the game per grid vertex (VS: o1 = 2 COLOR0; PS dcd859b2: rgb = min(t.rgb o1.rgb, 1) a, a = t.a o1.a; ONE/ONE)
            const DecTex* dt = DecFor(texId);
            const DecTex* dc = g_fxBakeTex ? DecAwFor(texId) : dt;   // colour source
            const size_t nt = idx.size() / 3;
            std::vector<remixapi_HardcodedVertex> nv; std::vector<float> E; std::vector<uint32_t> triN(nt, 0), triO(nt, 0);
            float emax = 0; size_t ndegen = 0;
            // Stack-sum acceleration (live: the glitter sheets re-bake every frame): per triangle its uv basis, size and quad
            // partner; triangles binned by uv bounding box into a G x G grid, lists in ascending order (pair skip below).
            // Screen mode (g_fxBakeScreen, camera known): the same in view-plane coordinates (x / z, y / z from the camera), where
            // the game adds the layers; each covering triangle contributes its own texel there.
            struct TriUv { float u0, v0, ax, ay, bx, by, den, sz; bool ok, pairNext; };
            const bool scr = g_fxBakeScreen && haveCam;
            const float* XF = fxXfNext;
            auto project = [&](const float* p, float* o) -> bool {
                float w[3], d[3];
                for (int r = 0; r < 3; r++) w[r] = XF[r * 4] * p[0] + XF[r * 4 + 1] * p[1] + XF[r * 4 + 2] * p[2] + XF[r * 4 + 3];
                d[0] = w[0] - cam.position.x; d[1] = w[1] - cam.position.y; d[2] = w[2] - cam.position.z;
                float z = d[0] * cam.forward.x + d[1] * cam.forward.y + d[2] * cam.forward.z; if (!(z > 1e-3f)) return false;
                o[0] = (d[0] * cam.right.x + d[1] * cam.right.y + d[2] * cam.right.z) / z; o[1] = (d[0] * cam.up.x + d[1] * cam.up.y + d[2] * cam.up.z) / z;
                return std::isfinite(o[0]) && std::isfinite(o[1]);
            };
            std::vector<float> pj; std::vector<uint8_t> pjOk;
            if (scr) { pj.resize(verts.size() * 2); pjOk.resize(verts.size()); for (size_t i = 0; i < verts.size(); i++) pjOk[i] = project(verts[i].position, &pj[i * 2]); }
            auto crd = [&](uint32_t vi, int k) -> float { return scr ? pj[vi * 2 + k] : verts[vi].texcoord[k]; };
            std::vector<TriUv> tu(nt); float gmin[2] = {1e30f, 1e30f}, gmax[2] = {-1e30f, -1e30f};
            for (size_t t2 = 0; t2 < nt; t2++) {
                const remixapi_HardcodedVertex* U[3] = {&verts[idx[t2 * 3]], &verts[idx[t2 * 3 + 1]], &verts[idx[t2 * 3 + 2]]};
                const uint32_t I0 = idx[t2 * 3], I1 = idx[t2 * 3 + 1], I2 = idx[t2 * 3 + 2];
                TriUv& r = tu[t2]; r.u0 = crd(I0, 0); r.v0 = crd(I0, 1);
                r.ax = crd(I1, 0) - r.u0; r.ay = crd(I1, 1) - r.v0; r.bx = crd(I2, 0) - r.u0; r.by = crd(I2, 1) - r.v0;
                r.den = r.ax * r.by - r.ay * r.bx; r.ok = fabsf(r.den) >= 1e-12f && std::isfinite(r.den);
                if (scr) r.ok &= pjOk[I0] && pjOk[I1] && pjOk[I2] && fabsf(r.den) >= 1e-14f;
                for (int e = 0; e < 3 && r.ok; e++) for (int k = 0; k < 2; k++) r.ok &= fabsf(U[e]->texcoord[k]) <= 1e4f;
                r.sz = 0; for (int e = 0; e < 3; e++) { float l2 = 0; for (int k = 0; k < 3; k++) { float q = U[(e + 1) % 3]->position[k] - U[e]->position[k]; l2 += q * q; } r.sz = std::max(r.sz, l2); }
                r.pairNext = false;
                if (t2 + 1 < nt) { int sh = 0; for (int e = 0; e < 3; e++) for (int e2 = 0; e2 < 3; e2++) sh += idx[t2 * 3 + e] == idx[(t2 + 1) * 3 + e2]; r.pairNext = sh >= 2; }
                if (r.ok) for (int e = 0; e < 3; e++) for (int k = 0; k < 2; k++) { float x = crd(idx[t2 * 3 + e], k); gmin[k] = std::min(gmin[k], x); gmax[k] = std::max(gmax[k], x); }
            }
            bool stackUse = true;   // --fx-stack-max-share: the draw's share of the screen (view-plane area over the screen's)
            if (fxStackW > 0 && scr && fxStackKx > 0 && fxStackKy > 0) { double ar = 0; for (size_t t2 = 0; t2 < nt; t2++) if (tu[t2].ok) ar += 0.5 * fabs(tu[t2].den);
                stackUse = ar * fxStackKx * fxStackKy / 4.0 <= g_fxStackMaxShare; }
            const int G = nt <= 4 ? 1 : nt <= 48 ? 8 : 32;   // a lone quad needs no grid: 32 x 32 cells cost it 1024 small allocations
            std::vector<std::vector<uint32_t>> grid(G * G);
            float gs[2] = {gmax[0] > gmin[0] ? G / (gmax[0] - gmin[0]) : 0.0f, gmax[1] > gmin[1] ? G / (gmax[1] - gmin[1]) : 0.0f};
            auto cellOf = [&](float x, int k) { return std::min(G - 1, std::max(0, (int)floorf((x - gmin[k]) * gs[k]))); };
            for (size_t t2 = 0; t2 < nt; t2++) {
                if (!tu[t2].ok) continue;
                float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
                for (int e = 0; e < 3; e++) for (int k = 0; k < 2; k++) { float x = crd(idx[t2 * 3 + e], k); lo[k] = std::min(lo[k], x); hi[k] = std::max(hi[k], x); }
                const float eps = scr ? 1e-6f : 1e-4f;
                for (int gy = cellOf(lo[1] - eps, 1); gy <= cellOf(hi[1] + eps, 1); gy++) for (int gx = cellOf(lo[0] - eps, 0); gx <= cellOf(hi[0] + eps, 0); gx++) grid[gy * G + gx].push_back((uint32_t)t2);
            }
            // Pass 1 (serial): subdivision and output slot per triangle. Pass 2 fills the slots; each triangle writes only its
            // own range, so large bakes run over the cores (the campfire re-bakes 20..36 thousand grid vertices every frame,
            // 15..21 ms on one core: more than half of a 33 ms game frame, and game frames were dropped).
            size_t npair = 0; for (size_t t2 = 0; t2 < nt; t2++) npair += tu[t2].pairNext;
            const float nudge = npair * 4 < nt ? g_fxBakeNudge : 0.0f;   // see g_fxBakeNudge
            auto triNOf = [&](size_t t) -> int {
                const remixapi_HardcodedVertex* V[3] = {&verts[idx[t * 3]], &verts[idx[t * 3 + 1]], &verts[idx[t * 3 + 2]]};
                const float* C[3] = {&g_fxHdr[idx[t * 3] * 4], &g_fxHdr[idx[t * 3 + 1] * 4], &g_fxHdr[idx[t * 3 + 2] * 4]};
                float e1[3], e2[3], cr[3], uvext = 0; bool bad = false;
                for (int k = 0; k < 3; k++) { e1[k] = V[1]->position[k] - V[0]->position[k]; e2[k] = V[2]->position[k] - V[0]->position[k]; }
                cr[0] = e1[1] * e2[2] - e1[2] * e2[1]; cr[1] = e1[2] * e2[0] - e1[0] * e2[2]; cr[2] = e1[0] * e2[1] - e1[1] * e2[0];
                for (int e = 0; e < 3; e++) {
                    for (int k = 0; k < 2; k++) bad |= !std::isfinite(V[e]->texcoord[k]) || fabsf(V[e]->texcoord[k]) > 1e4f;
                    for (int k = 0; k < 4; k++) bad |= !std::isfinite(C[e][k]);
                    const remixapi_HardcodedVertex* W = V[(e + 1) % 3];
                    float du = (W->texcoord[0] - V[e]->texcoord[0]) * (dt ? dt->w : 64), dv = (W->texcoord[1] - V[e]->texcoord[1]) * (dt ? dt->h : 64);
                    uvext = std::max(uvext, sqrtf(du * du + dv * dv));
                }
                if (bad || cr[0] * cr[0] + cr[1] * cr[1] + cr[2] * cr[2] < 1e-12f) return 0;   // e.g. [0,0,0] on a 0xCDCDCDCD vertex
                return std::max(1, std::min(g_fxBakeN, (int)ceilf(uvext / std::max(1, sheetBake ? g_fxBakeSheetTexels : g_fxBakeTexels))));
            };
            size_t nvTotal = 0;
            for (size_t t = 0; t < nt; t++) {
                const int N = triNOf(t); if (!N) { ndegen++; continue; }
                triN[t] = (uint32_t)N; triO[t] = (uint32_t)nvTotal; nvTotal += (size_t)(N + 1) * (N + 2) / 2;
            }
            nv.resize(nvTotal); E.resize(nvTotal * 3);
            auto bakeTri = [&](size_t t) {
                const int N = (int)triN[t]; if (!N) return;
                const remixapi_HardcodedVertex* V[3] = {&verts[idx[t * 3]], &verts[idx[t * 3 + 1]], &verts[idx[t * 3 + 2]]};
                const float* C[3] = {&g_fxHdr[idx[t * 3] * 4], &g_fxHdr[idx[t * 3 + 1] * 4], &g_fxHdr[idx[t * 3 + 2] * 4]};
                size_t o = triO[t];
                for (int i = 0; i <= N; i++) for (int j = 0; j <= N - i; j++, o++) {
                    float w[3] = {(float)i / N, (float)j / N, 0}; w[2] = 1 - w[0] - w[1];
                    remixapi_HardcodedVertex v{}; float c[4], uv[2], tx[4] = {1, 1, 1, 1};
                    for (int k = 0; k < 3; k++) { v.position[k] = w[0] * V[0]->position[k] + w[1] * V[1]->position[k] + w[2] * V[2]->position[k];
                                                  v.normal[k] = w[0] * V[0]->normal[k] + w[1] * V[1]->normal[k] + w[2] * V[2]->normal[k]; }
                    float nl = sqrtf(v.normal[0] * v.normal[0] + v.normal[1] * v.normal[1] + v.normal[2] * v.normal[2]);
                    if (nl > 1e-6f && std::isfinite(nl)) for (float& x : v.normal) x /= nl; else { v.normal[0] = v.normal[2] = 0; v.normal[1] = 1; }
                    for (int k = 0; k < 2; k++) v.texcoord[k] = uv[k] = w[0] * V[0]->texcoord[k] + w[1] * V[1]->texcoord[k] + w[2] * V[2]->texcoord[k];
                    for (int k = 0; k < 4; k++) c[k] = 2.0f * (w[0] * C[0][k] + w[1] * C[1][k] + w[2] * C[2][k]);
                    if (dc) SampleTex(*dc, uv[0], uv[1], tx);
                    float a = std::max(0.0f, (g_fxBakeTex && dt ? 1.0f : tx[3]) * c[3]);   // tex.a: Remix, per pixel
                    float lay[3], f[3] = {1, 1, 1}, txh[3] = {tx[0], tx[1], tx[2]};
                    if (g_fxBakeTex && dt) {   // the mask carries tex.a x max(rgb) per texel: here only the hue of the colour
                        float mx = std::max(tx[0], std::max(tx[1], tx[2]));
                        for (int k = 0; k < 3; k++) txh[k] = mx > 1e-4f ? tx[k] / mx : 1.0f;
                    }
                    for (int k = 0; k < 3; k++) lay[k] = std::min(std::max(0.0f, txh[k] * c[k]), 1.0f) * a;
                    if (g_fxBakeBg >= 0 || g_fxBakeClip > 0 || g_fxBakeGamma != 1.0f) {   // stack sum at this uv (layers of this draw at about this place), in game units with tex.a
                        float S[3] = {0, 0, 0}, ta = (g_fxBakeTex && dt) ? tx[3] : 1.0f, q[2] = {uv[0], uv[1]};
                        float qp[3]; for (int k = 0; k < 3; k++) qp[k] = v.position[k] + nudge * ((V[0]->position[k] + V[1]->position[k] + V[2]->position[k]) / 3.0f - v.position[k]);
                        if (!scr) for (int k = 0; k < 2; k++) q[k] += nudge * ((V[0]->texcoord[k] + V[1]->texcoord[k] + V[2]->texcoord[k]) / 3.0f - q[k]);
                        bool qok = !scr || project(qp, q);
                        static const std::vector<uint32_t> kNone;
                        const std::vector<uint32_t>& cand = qok ? grid[cellOf(q[1], 1) * G + cellOf(q[0], 0)] : kNone;
                        size_t skip = (size_t)-1;   // the other half of a quad that already counted
                        for (uint32_t t2 : cand) {
                            if (t2 == skip) continue;
                            const TriUv& r = tu[t2];
                            const remixapi_HardcodedVertex* U[3] = {&verts[idx[t2 * 3]], &verts[idx[t2 * 3 + 1]], &verts[idx[t2 * 3 + 2]]};
                            float px = q[0] - r.u0, py = q[1] - r.v0;
                            float b1 = (px * r.by - py * r.bx) / r.den, b2 = (r.ax * py - r.ay * px) / r.den, b0 = 1 - b1 - b2;
                            if (b0 < -1e-4f || b1 < -1e-4f || b2 < -1e-4f) continue;
                            const float* tk = tx; float ta2 = ta, tx2[4];
                            if (scr) {   // this triangle's own texel at the point
                                float u2 = b0 * U[0]->texcoord[0] + b1 * U[1]->texcoord[0] + b2 * U[2]->texcoord[0];
                                float v2 = b0 * U[0]->texcoord[1] + b1 * U[1]->texcoord[1] + b2 * U[2]->texcoord[1];
                                tx2[0] = tx2[1] = tx2[2] = tx2[3] = 1; if (dc) SampleTex(*dc, u2, v2, tx2);
                                tk = tx2; ta2 = (g_fxBakeTex && dt) ? tx2[3] : 1.0f;
                            } else {
                                float P[3], d2 = 0;
                                for (int k = 0; k < 3; k++) { P[k] = b0 * U[0]->position[k] + b1 * U[1]->position[k] + b2 * U[2]->position[k]; d2 += (P[k] - v.position[k]) * (P[k] - v.position[k]); }
                                if (d2 > 0.35f * 0.35f * r.sz) continue;   // another particle with the same sprite elsewhere
                            }
                            const float* D[3] = {&g_fxHdr[idx[t2 * 3] * 4], &g_fxHdr[idx[t2 * 3 + 1] * 4], &g_fxHdr[idx[t2 * 3 + 2] * 4]};
                            float c2[4]; for (int k = 0; k < 4; k++) c2[k] = 2.0f * (b0 * D[0][k] + b1 * D[1][k] + b2 * D[2][k]);
                            for (int k = 0; k < 3; k++) S[k] += std::min(std::max(0.0f, tk[k] * c2[k]), 1.0f) * std::max(0.0f, c2[3]) * ta2;
                            if (r.pairNext) skip = t2 + 1;   // the other half of this quad shares the diagonal: do not count it twice
                        }
                        if (fxStackW > 0 && stackUse) {   // --fx-stack: every baked additive layer of the frame at this point, not this draw's alone
                            float wq[3], Sb[3]; for (int r = 0; r < 3; r++) wq[r] = XF[r * 4] * qp[0] + XF[r * 4 + 1] * qp[1] + XF[r * 4 + 2] * qp[2] + XF[r * 4 + 3];
                            if (FxStackAt(wq, Sb)) for (int k = 0; k < 3; k++) S[k] = std::max(S[k], Sb[k]);
                        }
                        for (int k = 0; k < 3; k++) if (S[k] > 1e-6f) {
                            float T;
                            if (g_fxBakeBg >= 0) { float B = std::min(fxBakeBgNext >= 0 ? fxBakeBgNext : (g_fxBakeBgNight > 0 && fxBakeBgSky >= 0) ? fxBakeBgSky : g_fxBakeBgRgb[0] >= 0 ? g_fxBakeBgRgb[k] : g_fxBakeBg, 0.99f); T = g_pow22(B + std::min(S[k], 1 - B)) - g_pow22(B); }
                            else { T = g_fxBakeClip > 0 ? std::min(S[k], g_fxBakeClip) : S[k]; if (g_fxBakeGamma != 1.0f) T = powf(T, g_fxBakeGamma); }
                            f[k] = T / S[k];
                        }
                    }
                    // per-channel clipping may desaturate a layer towards white but never lift a channel above the layer's
                    // strongest one: with the red of the 1000 sun halo (10 concentric quads, red with rising green) clipped
                    // and the green not, the outer yellow rings turned green
                    const int mk = lay[0] >= lay[1] ? (lay[0] >= lay[2] ? 0 : 2) : (lay[1] >= lay[2] ? 1 : 2);
                    const float top = lay[mk] * f[mk];
                    if (g_fxBakeDebug == texId && (o % 97) == 0)
                        Log("fx bake debug tex %u: uv %.3f %.3f tx %.2f %.2f %.2f %.2f c %.2f %.2f %.2f %.2f lay %.3f %.3f %.3f f %.3f %.3f %.3f", texId, uv[0], uv[1],
                            tx[0], tx[1], tx[2], tx[3], c[0], c[1], c[2], c[3], lay[0], lay[1], lay[2], f[0], f[1], f[2]);
                    for (int k = 0; k < 3; k++) {
                        E[o * 3 + k] = std::min(lay[k] * f[k], top);   // x g_fxBakeGain in the material
                    }
                    nv[o] = v;
                }
            };
            if (g_fxBakePar && nvTotal >= 600 && nt >= 4 && g_fxBakeDebug != texId) {
                std::vector<uint32_t> order(nt); std::iota(order.begin(), order.end(), 0u);
                std::for_each(std::execution::par, order.begin(), order.end(), [&](uint32_t t) { bakeTri(t); });
            } else for (size_t t = 0; t < nt; t++) bakeTri(t);
            if (g_fxGlyphGain != 1.0f) {   // --fx-glyph-gain: the temple wall words
                const TexFile* gt = DdsFor(texId); bool glyph = false;
                if (gt) for (uint64_t h : kGlyphTex) glyph |= gt->hash == h;
                if (glyph) for (float& g : E) g *= g_fxGlyphGain;
            }
            for (float g : E) emax = std::max(emax, g);
            std::vector<float> bright(nv.size(), 0.0f); std::vector<uint32_t> hueRgb(nv.size(), 0xFFFFFFu);
            if (emax > 0) {   // per vertex: hue (max channel 1) and the brightness Remix needs for it
                emax = 0;
                for (size_t k = 0; k < nv.size(); k++) {
                    float m = std::max(E[k * 3], std::max(E[k * 3 + 1], E[k * 3 + 2])); if (!(m > 0)) continue;
                    float v[3]; uint32_t rgb = 0;
                    for (int c = 0; c < 3; c++) {
                        float h = std::min(1.0f, std::max(0.0f, E[k * 3 + c] / m));
                        v[c] = g_fxHueLum ? (h <= 0.0031308f ? h * 12.92f : 1.055f * powf(h, 1.0f / 2.4f) - 0.055f) : h;
                        uint32_t b = (uint32_t)std::min(255.0f, v[c] * 255.0f + 0.5f); v[c] = b / 255.0f; rgb = rgb << 8 | b;
                    }
                    float y = g_fxHueLum ? std::max(0.05f, 0.2126f * v[0] + 0.7152f * v[1] + 0.0722f * v[2]) : 1.0f;
                    bright[k] = m / y; hueRgb[k] = rgb; emax = std::max(emax, bright[k]);
                }
            }
            if (emax > 0) {
                const float am2 = std::max(0.01f, g_fxBakeAlphaMax * g_fxBakeAlphaMax);
                uint32_t L = 0; while (L < 15 && BakeLevel(L) * am2 < emax) L++;
                const float inv = 1.0f / BakeLevel(L);   // vertex alpha = sqrt(brightness / level); Remix emits alpha^2 x level x gain
                for (size_t k = 0; k < nv.size(); k++) {   // rgb = hue (sRGB, max channel 255)
                    uint32_t al = (uint32_t)std::min(255.0f, sqrtf(std::min(1.0f, bright[k] * inv)) * 255.0f + 0.5f);
                    nv[k].color = al << 24 | hueRgb[k];
                }
                const uint32_t base = (uint32_t)verts.size(); size_t npiece = 0; float emRgb[3] = {}, emPos[3] = {}, emW = 0, emArea = 0;
                verts.insert(verts.end(), nv.begin(), nv.end());
                for (size_t t = 0; t < nt; t++) {
                    const int N = (int)triN[t]; if (!N) continue;
                    const uint32_t o = triO[t];
                    auto gi = [N](int i, int j) { return i * (N + 1) - i * (i - 1) / 2 + j; };   // row i holds N + 1 - i points
                    auto piece = [&](int a0, int a1, int a2) {
                        uint32_t ia[3] = {o + (uint32_t)a0, o + (uint32_t)a1, o + (uint32_t)a2};
                        uint32_t amax = 0;
                        for (uint32_t x : ia) amax = std::max(amax, nv[x].color >> 24);
                        if (amax == 0) return;
                        if (g_fxLights > 0) {   // emission of this piece: area x mean emitted rgb
                            const float* p0 = nv[ia[0]].position; const float* p1 = nv[ia[1]].position; const float* p2 = nv[ia[2]].position; float e1[3], e2[3];
                            for (int r = 0; r < 3; r++) { e1[r] = p1[r] - p0[r]; e2[r] = p2[r] - p0[r]; }
                            const float cx = e1[1] * e2[2] - e1[2] * e2[1], cy = e1[2] * e2[0] - e1[0] * e2[2], cz = e1[0] * e2[1] - e1[1] * e2[0];
                            const float ar = 0.5f * sqrtf(cx * cx + cy * cy + cz * cz); float w = 0;
                            for (int c = 0; c < 3; c++) { const float m = (E[ia[0] * 3 + c] + E[ia[1] * 3 + c] + E[ia[2] * 3 + c]) / 3; emRgb[c] += m * ar; w += m; }
                            w *= ar; for (int r = 0; r < 3; r++) emPos[r] += w * (p0[r] + p1[r] + p2[r]) / 3; emW += w; emArea += ar;
                        }
                        auto& g = groups[0xFFFu | L << 12 | 1u << 18];   // white material (hue per vertex) at level L; bit 18 -> mode 0x400000
                        g.push_back(base + ia[0]); g.push_back(base + ia[1]); g.push_back(base + ia[2]); npiece++;
                    };
                    for (int i = 0; i < N; i++) for (int j = 0; j < N - i; j++) {
                        piece(gi(i, j), gi(i + 1, j), gi(i, j + 1));
                        if (j < N - i - 1) piece(gi(i + 1, j), gi(i + 1, j + 1), gi(i, j + 1));
                    }
                }
                if (emW > 0) { fxEmitLast.on = true; fxEmitLast.area = emArea; fxEmitLast.tex = texId; for (int r = 0; r < 3; r++) { fxEmitLast.pos[r] = emPos[r] / emW; fxEmitLast.rgb[r] = emRgb[r]; } }
                if (nFxSurfLog++ < 60) Log("fx bake: tex %u, %zu triangles (%zu degenerate) -> %zu pieces, max %.2f -> level %u (%.2f), %zu surfaces%s", texId, nt,
                                           ndegen, npiece, emax, L, BakeLevel(L), groups.size(), dt ? "" : " (no texture)");
            }
            if (g_fxBakeDebug == texId && !nv.empty()) {
                float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, ulo[2] = {1e30f, 1e30f}, uhi[2] = {-1e30f, -1e30f}; int hist[5] = {};
                for (const auto& v : nv) {
                    float w[3]; for (int r = 0; r < 3; r++) w[r] = fxXfNext[r * 4] * v.position[0] + fxXfNext[r * 4 + 1] * v.position[1] + fxXfNext[r * 4 + 2] * v.position[2] + fxXfNext[r * 4 + 3];
                    for (int r = 0; r < 3; r++) { lo[r] = std::min(lo[r], w[r]); hi[r] = std::max(hi[r], w[r]); }
                    for (int k = 0; k < 2; k++) { ulo[k] = std::min(ulo[k], v.texcoord[k]); uhi[k] = std::max(uhi[k], v.texcoord[k]); }
                    hist[std::min(4u, (v.color >> 24) / 52)]++;
                }
                Log("fx bake debug tex %u mesh: %zu verts world %.0f..%.0f %.0f..%.0f %.0f..%.0f uv %.3f..%.3f %.3f..%.3f alpha hist %d %d %d %d %d (0..255 / 52)", texId, nv.size(),
                    lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], ulo[0], uhi[0], ulo[1], uhi[1], hist[0], hist[1], hist[2], hist[3], hist[4]);
            }
            g_fxHdr.clear();
            bakeVerts += nv.size();
            // Each surface gets only its own vertices: sharing the whole array handed Remix (surfaces x all grid vertices)
            std::vector<remixapi_MeshInfoSurfaceTriangles> surfs;
            std::vector<std::vector<remixapi_HardcodedVertex>> gv(groups.size()); std::vector<std::vector<uint32_t>> gix(groups.size());
            size_t gk = 0;
            for (auto& g : groups) {
                if (g.second.size() < 3) { gk++; continue; }
                auto& V = gv[gk]; auto& I = gix[gk]; I.reserve(g.second.size());
                // Compact the vertices this surface uses. All pieces index the grid vertices appended after the draw's own
                // (base .. base + nv), so a flat table replaces the hash map this used (it was a large part of the bake time).
                const uint32_t gb = (uint32_t)(verts.size() - nv.size());
                std::vector<uint32_t> slot(nv.size(), 0xFFFFFFFFu); bool flat = true;
                for (uint32_t x : g.second) if (x < gb || x - gb >= slot.size()) { flat = false; break; }
                if (flat) {
                    for (uint32_t x : g.second) { uint32_t& s = slot[x - gb]; if (s == 0xFFFFFFFFu) { s = (uint32_t)V.size(); V.push_back(verts[x]); } I.push_back(s); }
                } else {
                    std::unordered_map<uint32_t, uint32_t> remap; remap.reserve(g.second.size());
                    for (uint32_t x : g.second) {
                        auto it = remap.find(x);
                        if (it == remap.end()) { it = remap.emplace(x, (uint32_t)V.size()).first; V.push_back(verts[x]); }
                        I.push_back(it->second);
                    }
                }
                remixapi_MeshInfoSurfaceTriangles st{}; st.vertices_values = V.data(); st.vertices_count = V.size();
                st.indices_values = I.data(); st.indices_count = I.size(); st.skinning_hasvalue = 0;
                st.material = MaterialFor(texId, 4 | (int)(g.first << 4), 0);
                surfs.push_back(st); gk++;
            }
            bakeMs += (Now() - tBake) * 1000.0; fxLastBaked = !surfs.empty();
            if (surfs.empty()) return nullptr;
            if (!SaneVerts(verts, "fx bake")) return nullptr;
            remixapi_MeshInfo mi{}; mi.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO; mi.hash = hash; mi.surfaces_values = surfs.data(); mi.surfaces_count = surfs.size();
            remixapi_MeshHandle mh = nullptr;
            remixapi_ErrorCode e = rx.CreateMesh(&mi, &mh);
            if (e != REMIXAPI_ERROR_CODE_SUCCESS) { if (nMeshFail++ < 10) Log("CreateMesh(fx bake) -> %d", (int)e); return nullptr; }
            return mh;
        }
        g_fxHdr.clear();   // consumed: never reused by a later draw of the same size
        for (size_t t = 0; t + 2 < idx.size(); t += 3) {
            uint32_t c = verts[idx[t]].color, q = 0;
            if (g_fxHue) {   // q = hue (4 bits per channel) | brightness level << 12 (max of 2 COLOR0 in 2/15 steps)
                float x[3], mx = 0; for (int j = 0; j < 3; j++) { x[j] = 2.0f * ((c >> (16 - 8 * j)) & 255) / 255.0f; mx = std::max(mx, x[j]); }
                uint32_t b = (uint32_t)std::min(15L, lroundf(mx * 7.5f));
                if (b) for (int j = 0; j < 3; j++) q = (q << 4) | (uint32_t)lroundf(x[j] / mx * 15.0f);
                q |= b << 12; if (!b) q = 0;
            } else
                for (int sh = 16; sh >= 0; sh -= 8) { float x = std::min(1.0f, 2.0f * ((c >> sh) & 255) / 255.0f); q = (q << 4) | (uint32_t)lroundf(x * 15.0f); }
            auto& g = groups[q]; g.insert(g.end(), idx.begin() + t, idx.begin() + t + 3);
        }
        std::vector<remixapi_MeshInfoSurfaceTriangles> surfs;
        for (auto& g : groups) {
            if (g.first == 0 || g.second.size() < 3) continue;   // black adds nothing; an empty surface crashes Remix
            remixapi_MeshInfoSurfaceTriangles st{}; st.vertices_values = verts.data(); st.vertices_count = verts.size();
            st.indices_values = g.second.data(); st.indices_count = g.second.size(); st.skinning_hasvalue = 0;
            if (st.indices_count == 0 || st.indices_count % 3 || nFxSurfLog < 20) {
                uint32_t mxi = 0; for (uint32_t x : g.second) mxi = std::max(mxi, x);
                if (st.indices_count == 0 || st.indices_count % 3 || mxi >= verts.size()) { nFxSurfLog++; Log("fx surface q %08x: %zu indices, max index %u, %zu vertices", g.first, g.second.size(), mxi, verts.size()); }
            }
            st.material = MaterialFor(texId, 4 | (ui ? 8 : 0) | (int)(g.first << 4), 0);   // bit 3: overlay
            surfs.push_back(st);
        }
        if (surfs.empty() || !SaneVerts(verts, "fx")) return nullptr;
        remixapi_MeshInfo mi{}; mi.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO; mi.hash = hash; mi.surfaces_values = surfs.data(); mi.surfaces_count = surfs.size();
        remixapi_MeshHandle mh = nullptr;
        remixapi_ErrorCode e = rx.CreateMesh(&mi, &mh);
        if (e != REMIXAPI_ERROR_CODE_SUCCESS) { if (nMeshFail++ < 10) Log("CreateMesh(fx) -> %d", (int)e); return nullptr; }
        return mh;
    }
    remixapi_MeshHandle MakeMesh(uint64_t hash, const std::vector<remixapi_HardcodedVertex>& verts, const std::vector<uint32_t>& idx, remixapi_MaterialHandle mat) {
        if (verts.empty() || idx.size() < 3 || !SaneVerts(verts, "mesh")) return nullptr;
        for (uint32_t x : idx) if (x >= verts.size()) { if (nInsane++ < 20) Log("mesh index %u >= %zu vertices: dropped", x, verts.size()); return nullptr; }
        remixapi_MeshInfoSurfaceTriangles surf{}; surf.vertices_values = verts.data(); surf.vertices_count = verts.size();
        surf.indices_values = idx.data(); surf.indices_count = idx.size(); surf.skinning_hasvalue = 0; surf.material = mat;
        remixapi_MeshInfo mi{}; mi.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO; mi.hash = hash; mi.surfaces_values = &surf; mi.surfaces_count = 1;
        remixapi_MeshHandle mh = nullptr;
        remixapi_ErrorCode e = rx.CreateMesh(&mi, &mh);
        if (e != REMIXAPI_ERROR_CODE_SUCCESS) { if (nMeshFail++ < 10) Log("CreateMesh -> %d", (int)e); return nullptr; }
        return mh;
    }
    static uint64_t StaticKey(const Scene& sc, const Draw& d, const DrawMeta& m) {
        uint64_t h = Fnv(&d.r.layoutId, 4);
        auto lit = sc.layouts.find(d.r.layoutId);
        if (lit != sc.layouts.end()) for (auto& e : lit->second) if (e.slot < 8) {
            uint32_t k[4] = {d.r.vb[e.slot], sc.live ? 0 : d.r.vbVer[e.slot], d.r.stride[e.slot], d.r.vbOff[e.slot]};
            h = Fnv(k, sizeof(k), h);
        }
        uint32_t k[9] = {d.r.ib, sc.live ? 0 : d.r.ibVer, d.r.ibFmt, d.r.ibOff, d.r.start, d.r.count, (uint32_t)d.r.base, m.tex, (uint32_t)(m.mode | (m.alphaRef << 8) | (m.vertexColor << 16))};
        return Fnv(k, sizeof(k), h);
    }
    static bool UsesDynamic(const Scene& sc, const Draw& d) {   // contents change between frames: never cache
        auto lit = sc.layouts.find(d.r.layoutId); if (lit == sc.layouts.end()) return false;
        for (auto& e : lit->second) if (e.slot < 8) { const Buf* b = sc.FindBuf(d.r.vb[e.slot], d.r.vbVer[e.slot]); if (b && b->usage == 2) return true; }
        const Buf* ib = sc.FindBuf(d.r.ib, d.r.ibVer);
        return ib && ib->usage == 2;
    }
    // Turn a frame's draws into instances. Previous frame's skinned meshes are retired (destroyed after the next Present).
    // Vertex alpha of an effect draw as the bakes and the blend expect it (a = tex.a x 2 COLOR.a): the untextured shaders use COLOR.a
    // itself; a premultiplied "over" layer (ONE / INV_SRC_ALPHA: the save sphere's two shells) is drawn additive, so stacked layers
    // add up where the game lets the front one cover the rest: --fx-prem-gain scales them down (white, blown out sphere at 1).
    void FxAlphaFix(const Draw& d, std::vector<remixapi_HardcodedVertex>& verts) {
        const uint64_t ph = PsHash(d); float k = Scene::FxNoTex(ph) ? 0.5f : 1.0f;
        if (d.r.srcBlend == 2 && d.r.destBlend == 6 && (ph == 0x2bf8874965d39ec7ULL || ph == 0x7e584a6cb520a0c0ULL)) k *= g_fxPremGain;
        if (k == 1.0f) return;
        for (auto& v : verts) v.color = (v.color & 0x00FFFFFFu) | (uint32_t)lroundf((v.color >> 24) * k) << 24;
        if (g_fxHdr.size() == verts.size() * 4) for (size_t i = 3; i < g_fxHdr.size(); i += 4) g_fxHdr[i] *= k;
    }
    void DrawFxLights(bool hidden) {   // see g_fxLights and FxSlot
        const double now = Now(); const float dt = fxLastT < 0 ? 0.0f : (float)std::min(0.25, std::max(0.0, now - fxLastT)); fxLastT = now;
        auto lumOf = [](const float* c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; };
        auto undraw = [&](FxSlot& s) { if (s.h) { rx.DestroyLight(s.h); s.h = nullptr; } s.drawn = false; };
        if (g_fxLights <= 0) { for (FxSlot& s : fxSlots) undraw(s); fxSlots.clear(); }
        else if (!haveCam || hidden) { for (FxSlot& s : fxSlots) undraw(s); }   // the slots wait for the next frame that shows the scene
        else {
            struct Cl { float pos[3], rgb[3], w; uint32_t tex[3]; int nt; }; std::vector<Cl> cl;
            for (const FxEmit& e : fxEmits) {
                const float dx = e.pos[0] - cam.position.x, dy = e.pos[1] - cam.position.y, dz = e.pos[2] - cam.position.z;
                if (dx * dx + dy * dy + dz * dz > g_fxLightMaxDist * g_fxLightMaxDist || e.area > g_fxLightMaxArea) continue;
                const float w = 0.2126f * e.rgb[0] + 0.7152f * e.rgb[1] + 0.0722f * e.rgb[2]; if (!(w > 0)) continue;
                Cl* best = nullptr;
                for (Cl& c : cl) { float q = 0; for (int r = 0; r < 3; r++) { const float t = c.pos[r] / c.w - e.pos[r]; q += t * t; } if (q < g_fxLightMerge * g_fxLightMerge) { best = &c; break; } }
                if (!best) { cl.push_back(Cl{}); best = &cl.back(); }
                for (int r = 0; r < 3; r++) { best->pos[r] += e.pos[r] * w; best->rgb[r] += e.rgb[r]; } best->w += w;
                if (best->nt < 3 && std::find(best->tex, best->tex + best->nt, e.tex) == best->tex + best->nt) best->tex[best->nt++] = e.tex;
            }
            std::sort(cl.begin(), cl.end(), [](const Cl& a, const Cl& b) { return a.w > b.w; });   // the strongest claim the nearest slot first
            const float r = g_fxLightRadius, k = g_fxLights * g_lightScale / (4.0f * 3.14159265f * r * r), m2 = 4.0f * g_fxLightMerge * g_fxLightMerge;
            for (FxSlot& s : fxSlots) { s.matched = false; s.wTarget = 0; for (float& v : s.target) v = 0; }
            const size_t nOld = fxSlots.size();
            for (const Cl& c : cl) {
                const float p[3] = {c.pos[0] / c.w, c.pos[1] / c.w, c.pos[2] / c.w}; float rad[3] = {c.rgb[0] * k, c.rgb[1] * k, c.rgb[2] * k};
                const float lum = lumOf(rad); if (g_fxLightCap > 0 && lum > g_fxLightCap) for (float& v : rad) v *= g_fxLightCap / lum;   // --fx-light-cap
                size_t bi = SIZE_MAX; float bq = m2;   // a slot follows its cluster up to two merge radii a frame
                for (size_t i = 0; i < nOld; i++) if (!fxSlots[i].matched) { float q = 0; for (int a = 0; a < 3; a++) q += (fxSlots[i].pos[a] - p[a]) * (fxSlots[i].pos[a] - p[a]); if (q < bq) { bq = q; bi = i; } }
                if (bi == SIZE_MAX) { FxSlot n; n.id = fxSlotNext++; n.w = c.w; n.tex = c.tex[0]; if (dt == 0 || g_fxLightFade <= 0) memcpy(n.rad, rad, sizeof(rad)); fxSlots.push_back(n); bi = fxSlots.size() - 1;
                    if (nFxSlotLog < 40) { nFxSlotLog++; Log("fx light slot %u: new at %.1f %.1f %.1f, radiance %.1f %.1f %.1f (tex %u %u %u)", n.id, p[0], p[1], p[2], rad[0], rad[1], rad[2], c.tex[0], c.nt > 1 ? c.tex[1] : 0, c.nt > 2 ? c.tex[2] : 0); } }
                FxSlot& s = fxSlots[bi]; s.matched = true; memcpy(s.pos, p, sizeof(p)); memcpy(s.target, rad, sizeof(rad)); s.wTarget = c.w;
            }
            for (FxSlot& s : fxSlots) {   // brighter: in about 0.15 s; darker or gone: over g_fxLightFade
                const bool up = lumOf(s.target) > lumOf(s.rad); const float tau = g_fxLightFade <= 0 ? 0.0f : up ? std::min(0.15f, g_fxLightFade) : g_fxLightFade;
                const float a = tau <= 0 ? 1.0f : 1.0f - expf(-dt / tau);
                for (int i = 0; i < 3; i++) s.rad[i] += (s.target[i] - s.rad[i]) * a;
                s.w = (s.wTarget >= s.w || tau <= 0) ? s.wTarget : s.w + (s.wTarget - s.w) * (1.0f - expf(-dt / g_fxLightFade));
            }
            const float gone = 1e-3f * (g_fxLightCap > 0 ? g_fxLightCap : 400.0f);
            for (size_t i = 0; i < fxSlots.size();) {
                if (!fxSlots[i].matched && lumOf(fxSlots[i].rad) < gone) { if (nFxSlotLog < 40) { nFxSlotLog++; Log("fx light slot %u: gone", fxSlots[i].id); } undraw(fxSlots[i]); fxSlots.erase(fxSlots.begin() + i); }
                else i++;
            }
            std::vector<size_t> order(fxSlots.size()); for (size_t i = 0; i < order.size(); i++) order[i] = i;
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return fxSlots[a].w * (fxSlots[a].drawn ? 1.5f : 1.0f) > fxSlots[b].w * (fxSlots[b].drawn ? 1.5f : 1.0f); });
            size_t used = 0;
            for (size_t oi = 0; oi < order.size(); oi++) {
                FxSlot& s = fxSlots[order[oi]];
                if (used >= (size_t)std::max(0, g_fxLightMax) || !(lumOf(s.rad) > gone)) { undraw(s); continue; }
                remixapi_LightInfoSphereEXT sl{}; sl.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT; sl.position = {s.pos[0], s.pos[1], s.pos[2]};
                sl.radius = r; sl.shaping_hasvalue = 0; sl.volumetricRadianceScale = 1;
                remixapi_LightInfo li{}; li.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO; li.hash = 0xF1A3E00000000000ULL + s.id; li.pNext = &sl;
                li.radiance = {s.rad[0], s.rad[1], s.rad[2]};
                remixapi_LightHandle h = nullptr;
                if (rx.CreateLight(&li, &h) != REMIXAPI_ERROR_CODE_SUCCESS || !h) { undraw(s); continue; }
                rx.DrawLightInstance(h); s.h = h; s.drawn = true; used++;
                if (nFxLightLog < 16) { nFxLightLog++; Log("fx light %zu of %zu slots (%zu clusters, %zu effects): slot %u at %.1f %.1f %.1f, radiance %.3f %.3f %.3f (tex %u)", used, fxSlots.size(), cl.size(), fxEmits.size(), s.id, sl.position.x, sl.position.y, sl.position.z, li.radiance.x, li.radiance.y, li.radiance.z, s.tex); }
            }
        }
        size_t usedB = 0;
        if (BeamsOn() && haveCam && !hidden && !fxBeams.empty()) {
            std::vector<FxBeam> keep;   // one light per lamp: the game draws a long faint cone and a short bright core along the same line
            for (const FxBeam& b : fxBeams) {
                if (!b.on) continue;
                bool dup = false;
                for (FxBeam& k : keep) { float dd = 0, dp = 0; for (int r = 0; r < 3; r++) { dd += (k.apex[r] - b.apex[r]) * (k.apex[r] - b.apex[r]); dp += k.dir[r] * b.dir[r]; }
                    if (dd < 25.0f * 25.0f && dp > 0.97f) { dup = true; if (b.len > k.len) k = b; break; } }
                if (!dup) keep.push_back(b);
            }
            if (beamLightH.size() < (size_t)g_beamMax) beamLightH.resize(g_beamMax, nullptr);
            for (size_t i = 0; i < keep.size() && usedB < (size_t)g_beamMax; i++) {
                const FxBeam& b = keep[i]; const float r = g_beamRadius, k = g_beamLights * g_lightScale / (3.14159265f * r * r);
                remixapi_LightInfoSphereEXT sl{}; sl.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
                sl.position = {b.apex[0] + b.dir[0] * g_beamOffset, b.apex[1] + b.dir[1] * g_beamOffset, b.apex[2] + b.dir[2] * g_beamOffset}; sl.radius = r;
                sl.shaping_hasvalue = 1; sl.shaping_value.direction = {b.dir[0], b.dir[1], b.dir[2]};
                sl.shaping_value.coneAngleDegrees = std::max(g_beamCone, atanf(b.r1 / std::max(1.0f, b.len)) * 57.29578f);
                sl.shaping_value.coneSoftness = std::min(1.0f, std::max(0.0f, g_beamSoft)) * (1.0f - cosf(sl.shaping_value.coneAngleDegrees / 57.29578f)); sl.shaping_value.focusExponent = 0;
                sl.volumetricRadianceScale = g_beamVol;
                remixapi_LightInfo li{}; li.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO; li.hash = 0xBEA3000000ULL + usedB; li.pNext = &sl;
                li.radiance = {b.rgb[0] * k, b.rgb[1] * k, b.rgb[2] * k};
                remixapi_LightHandle h = nullptr;
                if (rx.CreateLight(&li, &h) != REMIXAPI_ERROR_CODE_SUCCESS || !h) continue;
                rx.DrawLightInstance(h); beamLightH[usedB++] = h;
                if (nBeamLog < 12) { nBeamLog++; Log("beam light %zu of %zu (%zu cones): at %.0f %.0f %.0f towards %.2f %.2f %.2f, cone %.1f deg, beam %.0f long, radius %.0f -> %.0f, radiance %.1f %.1f %.1f", usedB, keep.size(), fxBeams.size(),
                    sl.position.x, sl.position.y, sl.position.z, b.dir[0], b.dir[1], b.dir[2], sl.shaping_value.coneAngleDegrees, b.len, b.r0, b.r1, li.radiance.x, li.radiance.y, li.radiance.z); }
            }
        }
        for (size_t i = usedB; i < beamLightH.size(); i++) if (beamLightH[i]) { rx.DestroyLight(beamLightH[i]); beamLightH[i] = nullptr; }
    }
    void BuildFrame(const std::vector<Draw>& draws) {
        for (auto h : transient) retired.push_back(h);
        fxStackDone = false; fxStackW = 0;
        transient.clear(); insts.clear(); haveCam = false; uiOnly = false; placeholder = false; haveChr = false; skyNear = 1e30f; domeNow = nullptr; g_sunShOn = false; fxEmits.clear(); fxBeams.clear();
        for (const Draw& d : draws)
            if (IsChrLit(PsHash(d)) && d.psCb.size() >= 421 * 16) {
                const float* cb = reinterpret_cast<const float*>(d.psCb.data());
                for (int i = 0; i < 6; i++) memcpy(&chrSet[i * 3], cb + (415 + i) * 4, 12);
                for (int k = 0; k < 3; k++) chrSet[18 + k] = cb[26 * 4 + k] + cb[30 * 4 + k] + cb[31 * 4 + k] * cb[31 * 4 + 3];
                haveChr = true; break;
            }
        lastStatic = lastSkinned = lastSky = lastAlpha = lastSkip = lastFx = lastUi = 0; lastTris = 0; bakeMs = 0; bakeVerts = 0; waterBelowNow = 0;
        bgFrame = bgHook > 0; bgDepth = 0;
        if (bgHook < 0) { bool world = false; for (const Draw& d : draws) { const Shader* v = sc.VS(d); if (!v) continue; if (v->hash == kPrerenderedVs) { bgFrame = world; break; } if (v->scene >= 0) world = true; } }
        {   // a new scene: none of this frame's static scenery was in the last frame that had some
            std::vector<uint64_t> nowKeys;
            for (const Draw& d : draws) { if (!sc.IsMain3D(d)) continue; DrawMeta lm; GetMeta(sc, d, lm); if (lm.skinned || UsesDynamic(sc, d)) continue; nowKeys.push_back(StaticKey(sc, d, lm)); }
            sameScene = false;
            if (nowKeys.size() >= 8) {
                for (uint64_t k : nowKeys) if (prevStatic.count(k)) { sameScene = true; break; }
                if (!sameScene && !prevStatic.empty()) {
                    if (nSceneLog++ < 40) Log("scene change (%zu static draws, none known): %zu sky parts dropped", nowKeys.size(), sky1Seen.size());
                    sky1Seen.clear(); sky1Baked = nullptr; sky1BakedKey = 0; sky1Blend = false; fxBakeBgSky = -1;
                    fitKeys.clear(); fitSum = LightFit(); sceneFrames = 0; fitFrozen = false; g_sunFitOn = false;
                }
                sceneFrames++;
                prevStatic.clear(); prevStatic.insert(nowKeys.begin(), nowKeys.end());
            }
        }
        skyLayers.clear(); skyLayerKey = 0;
        if (g_skyBake && g_skyLayerBake)
            for (const Draw& d : draws) {
                const int lk = SkyKind(PsHash(d));
                if (lk != 2 || !d.r.blendEnable || !sc.IsMain3D(d) || d.psCb.size() < 67 * 16) continue;
                DrawMeta lm; GetMeta(sc, d, lm); if (lm.skinned || UsesDynamic(sc, d)) continue;
                uint64_t sk = StaticKey(sc, d, lm);
                auto e = skyLayerIs.find(sk);
                if (e == skyLayerIs.end()) {   // the lit shader draws everything: only sky sized sheets are layers
                    std::vector<remixapi_HardcodedVertex> lv; std::vector<uint32_t> li; std::vector<float> keep = g_fxHdr;
                    const char* err = BuildVerts(sc, d, lm, lv, li); g_fxHdr.swap(keep);
                    e = skyLayerIs.emplace(sk, !err && WorldExtent(lv, lm.xf) > kSkyExtent).first;
                }
                if (!e->second) continue;
                skyLayers.push_back(&d);
                skyLayerKey = Fnv(d.psCb.data() + 53 * 16, 14 * 16, Fnv(&sk, 8, skyLayerKey)) | 1;
            }
        if (g_skyBake && g_skyLayerBake && skyLayers.empty())
            for (const Draw& d : draws)
                if (PsHash(d) == 0xf4ee4b33991208dbULL && d.r.blendEnable && sc.IsMain3D(d) && d.psCb.size() >= 66 * 16) {
                    DrawMeta lm; GetMeta(sc, d, lm); skyLayers.push_back(&d);
                    skyLayerKey = Fnv(d.psCb.data() + 53 * 16, 13 * 16, StaticKey(sc, d, lm)) | 1; break;   // cb53..65 + buffers
                }
        skyOpaque1.clear(); skyDome1Key = 0; const bool hadDomeSh = g_domeShOn; sky1Here = false;
        if (g_skyBake && g_skyDome && g_skyDome1) {
            // Opaque parts first. A scene that draws no opaque part takes its alpha blended sky sized draws as the sky (Besaid valley: seen
            // 12 Dec 2026 with an even grey fill light and no sun). The intro's blended cloud sheet is a layer over its opaque dome, never a part.
            for (int pass = 0; pass < 2; pass++) {
                if (pass == 1 && (sky1Here || (!sky1Seen.empty() && !sky1Blend))) break;
                for (const Draw& d : draws) {
                    if (!Sky1Ps(PsHash(d)) || (pass == 1) != (d.r.blendEnable != 0) || !sc.IsMain3D(d) || d.psCb.size() < 67 * 16) continue;
                    if (pass == 1 && std::find(skyLayers.begin(), skyLayers.end(), &d) != skyLayers.end()) continue;
                    DrawMeta lm; GetMeta(sc, d, lm); if (lm.skinned || UsesDynamic(sc, d)) continue;
                    uint64_t sk = StaticKey(sc, d, lm);
                    auto e = skyLayerIs.find(sk);
                    if (e == skyLayerIs.end()) {   // the shader also scrolls textures on ordinary scenery: only sky sized draws
                        std::vector<remixapi_HardcodedVertex> lv; std::vector<uint32_t> li; std::vector<float> keep = g_fxHdr;
                        const char* err = BuildVerts(sc, d, lm, lv, li); g_fxHdr.swap(keep);
                        e = skyLayerIs.emplace(sk, !err && SkySized1(lv, lm.xf)).first;
                    }
                    if (!e->second) continue;
                    if (pass == 0 && sky1Blend) { sky1Seen.clear(); sky1Blend = false; sky1Baked = nullptr; sky1BakedKey = 0; }   // an opaque part after all
                    if (pass == 1) sky1Blend = true;
                    sky1Here = true; bool known = false;
                    for (auto& s : sky1Seen) if (s.first == sk) { s.second = d; known = true; break; }
                    if (!known) { sky1Seen.emplace_back(sk, d); if (nSky1Log++ < 40) Log("sky part %zu of this scene: draw seq %u ps %016llx%s (the dome light is rebuilt from all of them)", sky1Seen.size(), d.r.seq, (unsigned long long)PsHash(d), pass ? ", alpha blended" : ""); }
                }
            }
            if (sky1Here) for (auto& s : sky1Seen) { skyOpaque1.push_back(&s.second); skyDome1Key = Fnv(&s.first, 8, skyDome1Key) | 1; }
        }
        // Kind 2: a scene whose only sky sized lit draw is alpha blended (the salvage ship's deck: a dome that fades out at the horizon and the
        // top). It was left out as a haze layer and the scene had no sky: the fill dome's even pale light showed as the sky and lit the night.
        skyBlendDome = nullptr;
        if (g_skyBake && g_skyDome && g_skyBlendDome) {
            bool opaqueSky = false; const Draw* cand = nullptr;
            for (int pass = 0; pass < 2 && !opaqueSky; pass++) {   // blended ones first: without one there is nothing to decide
                for (const Draw& d : draws) {
                    if (SkyKind(PsHash(d)) != 2 || (pass == 0) != (d.r.blendEnable != 0) || !sc.IsMain3D(d) || d.psCb.size() < 67 * 16) continue;
                    DrawMeta lm; GetMeta(sc, d, lm); if (lm.skinned || UsesDynamic(sc, d)) continue;
                    uint64_t sk = StaticKey(sc, d, lm);
                    auto e = skyLayerIs.find(sk);
                    if (e == skyLayerIs.end()) {
                        std::vector<remixapi_HardcodedVertex> lv; std::vector<uint32_t> li; std::vector<float> keep = g_fxHdr;
                        const char* err = BuildVerts(sc, d, lm, lv, li); g_fxHdr.swap(keep);
                        e = skyLayerIs.emplace(sk, !err && WorldExtent(lv, lm.xf) > kSkyExtent).first;
                    }
                    if (!e->second) continue;
                    if (pass == 0) { if (!cand) cand = &d; } else { opaqueSky = true; break; }
                }
                if (pass == 0 && !cand) break;
            }
            if (!opaqueSky) skyBlendDome = cand;
        }
        if (skyOpaque1.empty() || !hadDomeSh) { g_domeShOn = false; g_domeShKey = 0; }   // kept from the frame before while the same kind of sky is drawn
        if (!sky1Here && sameScene && sky1Baked && !sky1Seen.empty()) UseDome(sky1Baked, true);   // every sky part is out of view: the scene keeps its sky light
        std::vector<const Draw*> ui, bg;
        std::vector<remixapi_HardcodedVertex> verts; std::vector<uint32_t> idx;
        for (const Draw& d : draws) {
            bool fx = false;
            if (!g_hideSeq.empty() && g_hideSeq.count(d.r.seq)) continue;
            if (!sc.IsMain3D(d)) {
                const int uk = sc.UiKind(d);
                if (uk == 2 && bgFrame) { bg.push_back(&d); continue; }   // painted background: after the loop, behind the 3D draws
                if (uk && (g_ui || g_uiFromGame)) { if (!g_uiFromGame && (g_uiKinds >> uk & 1)) ui.push_back(&d); continue; }   // after the loop: needs the camera
                if (!g_effects || !sc.IsEffect(d)) continue;
                fx = true;
                {   // baked: vfxadditive ONE/ONE, and the vfxdefault glitter sheets (ONE/INV_SRC_ALPHA, same 2 COLOR math, VS
                    uint64_t ph = PsHash(d);   // fe917e83: their tint is what makes the 1820 shimmer gold; drawn additive)
                    const int bk = FxBakeKind(ph, d.r.srcBlend, d.r.destBlend); const bool add = bk == 1, sheet = bk == 2;
                    if (!fxStackDone && haveCam) BuildFxStack(draws);   // --fx-stack: once a frame, with the camera
                    uint32_t nt = d.r.count / 3; fxAlphaBlendNext = ph == 0xa377bbac22c47c36ULL;
                    const uint32_t farMax = (uint32_t)std::max(g_fxBakeTris, std::max(g_fxBakeFarTris, fxBakeBgSky >= 0 ? g_fxBakeNightTris : 0));
                    fxBakeNext = g_fxBake && ((add && nt <= std::max(farMax, (uint32_t)g_fxBakeNearTris)) || (sheet && nt <= (uint32_t)g_fxBakeSheetTris));
                    fxBakeNearLimit = add && nt > (uint32_t)g_fxBakeNearTris; fxBakeFarLimit = add && nt > farMax; fxBakeSheet = sheet;
                }
            }
            if (!haveCam && !fx) { haveCam = CameraFrom(sc, d, cam); if (haveCam) FogFrom(sc, d, fog); else fog.have = false; }
            DrawMeta m; GetMeta(sc, d, m, fx);
            Inst in{}; in.vertexColor = m.vertexColor; in.blend = (m.mode & 1) != 0; in.effect = fx; lastFx += fx; in.skinned = m.skinned; in.vcRes = (m.mode & 0x2000000) != 0;
            float scl[3] = {1, 1, 1};
            if (!m.skinned) { ColumnScales(m.xf, scl); UnscaleXf(m.xf, scl); memcpy(m.scl, scl, sizeof(scl)); }
            bool rewind = false; const bool oneSided = OneSided(d, fx, in.blend, m.skinned, m.mode, m.alphaRef, rewind);
            if (!m.skinned && !UsesDynamic(sc, d) && !(m.mode & 0x800000)) {   // water is built every frame: UV scroll, side of the camera
                uint64_t key = StaticKey(sc, d, m);
                { int32_t q[3]; for (int c = 0; c < 3; c++) q[c] = (int32_t)lroundf(scl[c] * 1024.0f); key = Fnv(q, sizeof(q), key); }
                if (rewind) { const uint8_t w = 1; key = Fnv(&w, 1, key); }
                bool part1 = false;   // a part of the kind 1 sky (found before the loop)
                if (sky1Here && !fx && (!d.r.blendEnable || sky1Blend) && Sky1Ps(PsHash(d))) { auto e1 = skyLayerIs.find(StaticKey(sc, d, m)); part1 = e1 != skyLayerIs.end() && e1->second; }
                if (skyLayerKey && !fx && !d.r.blendEnable && Sky1Ps(PsHash(d))) key = Fnv(&skyLayerKey, 8, key);   // dome bakes carry the layer
                if (skyDome1Key && !fx && (!d.r.blendEnable || part1) && Sky1Ps(PsHash(d))) key = Fnv(&skyDome1Key, 8, key);
                if (g_domeShOn && g_vcDome > 0 && !fx && !Sky1Ps(PsHash(d))) { uint64_t q = g_domeShKey + (uint64_t)lroundf(g_vcDome * 4096); key = Fnv(&q, 8, key); }   // the residual holds the dome's light
                const uint64_t baseKey = key; const bool sky2 = !fx && (!d.r.blendEnable || &d == skyBlendDome) && SkyKind(PsHash(d)) == 2;
                // The blended dome has its own entry whenever it is this frame's dome: the deck draws an opaque dome on some frames and only
                // the blended one on others. Under the plain key the blended draw is cached as a layer (no dome) from a frame with both,
                // and that entry then hid the sky for as long as the opaque dome stayed away (seen live 12 Dec 2026: flat grey sky in turns).
                if (sky2 && (skyBase.count(baseKey) || &d == skyBlendDome)) key = SkyKey2(baseKey);
                auto it = cache.find(key);
                if (it == cache.end()) {
                    if (const char* err = BuildVerts(sc, d, m, verts, idx)) { skipReasons[err]++; lastSkip++; continue; }
                    if (fx) FxAlphaFix(d, verts);
                    BakeScale(verts, scl);
                    Cached c; bool shell = false;   // a closed backdrop round the camera, under the sky size (battle arenas: the underwater shell is 2727 wide)
                    if (sky2 && !d.r.blendEnable && haveCam) {
                        float lo[3], hi[3]; const float ext = WorldExtent(verts, m.xf, lo, hi), cp[3] = {cam.position.x, cam.position.y, cam.position.z};
                        shell = ext > 1500.0f && hi[1] - lo[1] > 0.5f * ext;
                        for (int r = 0; r < 3 && shell; r++) { const float mg = 0.1f * (hi[r] - lo[r]); shell = cp[r] > lo[r] + mg && cp[r] < hi[r] - mg; }
                    }
                    c.sky = !fx && !(m.mode & 0x800000) && (part1 || shell || WorldExtent(verts, m.xf) > kSkyExtent);
                    if (!fx && !c.sky && !in.blend && !(m.mode & 0x800000) && m.vertexColor && g_fxHdr.size() == verts.size() * 4) c.fit = FitOf(verts, m.xf, g_fxHdr);
                    if (c.sky && sky2 && g_skyBake && !skyBase.count(baseKey)) { skyBase[baseKey] = true; key = SkyKey2(baseKey); }
                    if (c.sky && sky2 && g_skyBake && g_skyDome) c.dome = BakeSkyDome(d);
                    if (c.sky && sky2 && !c.dome && domeGround && g_skyGround && !part1 && !shell) {   // ground under the sky size: ordinary scenery
                        c.sky = false;
                        if (!in.blend && !(m.mode & 0x800000) && m.vertexColor && g_fxHdr.size() == verts.size() * 4) c.fit = FitOf(verts, m.xf, g_fxHdr);
                    }
                    if (c.sky && !skyOpaque1.empty() && !fx && (!d.r.blendEnable || part1) && SkyKind(PsHash(d)) == 1) {   // one bake for all the parts
                        const uint64_t bk = Fnv(&skyLayerKey, 8, skyDome1Key);
                        if (sky1Baked && sky1BakedKey == bk) c.dome = sky1Baked;
                        else { c.dome = BakeSkyDome(d); if (c.dome) { sky1Baked = c.dome; sky1BakedKey = bk; } }
                    }
                    if (c.sky && nSkyEntryLog < 60) { nSkyEntryLog++; Log("sky sized draw seq %u ps %016llx blend %d: new cache entry %016llx (base %016llx), this frame's blended dome %d, dome light %s; fog %s limit %.3f, layer key %016llx",
                        d.r.seq, (unsigned long long)PsHash(d), (int)d.r.blendEnable, (unsigned long long)key, (unsigned long long)baseKey, (int)(&d == skyBlendDome), c.dome ? "yes" : "no", fog.have ? "yes" : "no", fog.limit, (unsigned long long)skyLayerKey); }
                    remixapi_MaterialHandle skyMat = (c.sky && !c.dome) ? BakeSky(d, verts, idx, m.tex, m.xf) : nullptr;
                    if (c.sky && !c.dome) { c.skyPts.reserve(verts.size() * 3); for (const auto& v : verts) for (int r = 0; r < 3; r++) c.skyPts.push_back(m.xf[r * 4] * v.position[0] + m.xf[r * 4 + 1] * v.position[1] + m.xf[r * 4 + 2] * v.position[2] + m.xf[r * 4 + 3]); }
                    if (fx) FxBackground(verts, m.xf);
                    if (fx && d.r.destBlend == 2) c.beam = BeamFrom(verts);   // always: --beam-lights can be turned on while running (live.conf)
                    if (rewind && !c.sky) Rewind(idx);
                    c.mesh = c.dome ? nullptr : fx ? MakeFxMesh(key, verts, idx, m.tex) : MakeMesh(key, verts, idx, skyMat ? skyMat : MaterialFor(m.tex, m.mode | (c.sky ? 2 : 0), m.alphaRef));
                    c.fxBaked = fx && fxLastBaked; if (c.fxBaked) c.emit = fxEmitLast;
                    if (!c.sky && !fx && !verts.empty()) { c.lb = true; for (int r = 0; r < 3; r++) { c.llo[r] = 1e30f; c.lhi[r] = -1e30f; }
                        for (const auto& v : verts) for (int r = 0; r < 3; r++) { c.llo[r] = std::min(c.llo[r], v.position[r]); c.lhi[r] = std::max(c.lhi[r], v.position[r]); } }
                    it = cache.emplace(key, c).first;
                    if (!c.sky && !fx) { float lo[3], hi[3]; WorldExtent(verts, m.xf, lo, hi); for (int r = 0; r < 3; r++) { bmin[r] = std::min(bmin[r], lo[r]); bmax[r] = std::max(bmax[r], hi[r]); } }
                }
                if (!fitFrozen && it->second.fit.n > 0 && fitKeys.insert(key).second) fitSum.Add(it->second.fit);
                if (it->second.dome) {   // the sky is a dome light: no mesh
                    UseDome(it->second.dome, SkyKind(PsHash(d)) == 1); lastSky++;
                    continue;
                }
                if (!it->second.mesh) { lastSkip++; continue; }
                if (it->second.sky && (m.mode & 1) && !g_skyLayers) continue;
                if (it->second.sky && haveCam) { const std::vector<float>& q = it->second.skyPts; float best = skyNear * skyNear;
                    for (size_t k = 0; k + 2 < q.size(); k += 3) { float dx = q[k] - cam.position.x, dy = q[k + 1] - cam.position.y, dz = q[k + 2] - cam.position.z; best = std::min(best, dx * dx + dy * dy + dz * dz); }
                    skyNear = sqrtf(best); }
                in.mesh = it->second.mesh; memcpy(in.xf.matrix, m.xf, 48); in.fxBaked = it->second.fxBaked;
                if (bgFrame && haveCam && !it->second.sky) BgDepthAdd(m.xf[3], m.xf[7], m.xf[11]);
                if (g_fxLights > 0 && it->second.emit.on) AddFxEmit(it->second.emit, m.xf);
                if (g_beamLights > 0 && it->second.beam.part) in.beamPart = AddFxBeam(it->second.beam, m.xf);
                if (g_waterHull && !fx && !it->second.sky && it->second.lb) {   // the world extent from the mesh's own (after the loop: under water?)
                    HullCand h{insts.size(), {1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}, d.r.seq}; const float* lo = it->second.llo; const float* hi = it->second.lhi; const float* X = m.xf;
                    for (int c = 0; c < 8; c++) { const float p[3] = {(c & 1) ? hi[0] : lo[0], (c & 2) ? hi[1] : lo[1], (c & 4) ? hi[2] : lo[2]};
                        for (int r = 0; r < 3; r++) { const float w = X[r * 4] * p[0] + X[r * 4 + 1] * p[1] + X[r * 4 + 2] * p[2] + X[r * 4 + 3]; h.lo[r] = std::min(h.lo[r], w); h.hi[r] = std::max(h.hi[r], w); } }
                    hullCand.push_back(h);
                }
                in.category = (it->second.sky && g_skyCamera) ? REMIXAPI_INSTANCE_CATEGORY_BIT_SKY : 0;
                in.oneSided = oneSided && !it->second.sky; in.skyOpen = g_skyOpen && it->second.sky;
                lastSky += it->second.sky; lastStatic++;
            } else {
                if (const char* err = BuildVerts(sc, d, m, verts, idx)) { skipReasons[err]++; lastSkip++; continue; }
                if (fx) FxAlphaFix(d, verts);
                if (!m.skinned) BakeScale(verts, scl);
                if (bgFrame && haveCam) for (const auto& v : verts) { const float* p = v.position; const float* X = m.xf;
                    BgDepthAdd(X[0] * p[0] + X[1] * p[1] + X[2] * p[2] + X[3], X[4] * p[0] + X[5] * p[1] + X[6] * p[2] + X[7], X[8] * p[0] + X[9] * p[1] + X[10] * p[2] + X[11]); }
                int mode = m.mode;
                if (!m.skinned && !fx && !(m.mode & 0x800000) && WorldExtent(verts, m.xf) > kSkyExtent) { mode |= 2; lastSky++; }
                int waterKind = 0; float wlo[3] = {0, 0, 0}, whi[3] = {0, 0, 0};   // 1: flat, seen from above; 2: not flat, camera above its bottom
                if ((mode & 0x800000) && haveCam) {   // water seen from below: the camera under a flat sheet, inside its outline (g_waterRippleBelow).
                    float lo[3], hi[3]; const float ext = WorldExtent(verts, m.xf, lo, hi);   // Curved sea meshes (Besaid beach: y -834..46, camera
                    const float cx = cam.position.x, cy = cam.position.y, cz = cam.position.z;   // at 38) are never "below"
                    if (hi[1] - lo[1] <= 0.01f * ext && cy < lo[1] && cx > lo[0] && cx < hi[0] && cz > lo[2] && cz < hi[2]) { mode |= 0x200000; waterBelowNow++; }
                    memcpy(wlo, lo, 12); memcpy(whi, hi, 12);
                    if (hi[1] - lo[1] <= 0.01f * ext) { if (cy > hi[1]) waterKind = 1; } else if (cy > lo[1]) waterKind = 2;
                    if ((g_waterHull || g_waterHorizon > 0) && hi[1] - lo[1] <= 0.01f * ext && cy > hi[1]) {   // --water-hull: sheets at one height share one outline
                        bool joined = false;
                        for (WaterBox& b : waterBoxes) if (fabsf(b.y - lo[1]) < 1.0f) { b.y = std::min(b.y, lo[1]); b.lo[0] = std::min(b.lo[0], lo[0]); b.lo[1] = std::min(b.lo[1], lo[2]);
                            b.hi[0] = std::max(b.hi[0], hi[0]); b.hi[1] = std::max(b.hi[1], hi[2]); joined = true; break; }
                        if (!joined) waterBoxes.push_back({lo[1], {lo[0], lo[2]}, {hi[0], hi[2]}});
                    }
                }
                if (m.skinned && stretchLogs < 40) {   // diagnostic: skinned triangles should be small (characters ~ 20 units tall)
                    float worst = 0;
                    for (size_t t = 0; t + 2 < idx.size(); t += 3)
                        for (int e = 0; e < 3; e++) {
                            const float* a = verts[idx[t + e]].position; const float* b = verts[idx[t + (e + 1) % 3]].position;
                            worst = std::max(worst, sqrtf((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2])));
                        }
                    if (worst > 30) { stretchLogs++; Log("stretched skinned draw seq %u vs %u (cloth %d, bones %d): longest edge %.0f", d.r.seq, d.r.vsId, m.vs->cloth, m.vs->bonesSize / 64, worst); }
                }
                if (fx) FxBackground(verts, m.xf);
                if (fx && g_beamLights > 0 && d.r.destBlend == 2) { FxBeam bm = BeamFrom(verts); if (bm.part) in.beamPart = AddFxBeam(bm, m.xf); }
                in.oneSided = oneSided && !(mode & 2);
                if (in.oneSided && rewind) Rewind(idx);
                if (g_waterFloor > 0 && (mode & 0x800000) && !fx && !m.skinned && !(mode & 0x200000)) {   // --water-floor: the outline of flat water
                    float lo[3], hi[3]; const float ext = WorldExtent(verts, m.xf, lo, hi);
                    if (hi[1] - lo[1] <= 0.01f * ext) {
                        const uint32_t base = (uint32_t)floorV.size(); const float* X = m.xf;
                        for (const auto& v : verts) { remixapi_HardcodedVertex f = v; const float* p = v.position;
                            f.position[0] = X[0] * p[0] + X[1] * p[1] + X[2] * p[2] + X[3]; f.position[1] = 0; f.position[2] = X[8] * p[0] + X[9] * p[1] + X[10] * p[2] + X[11];
                            f.normal[0] = 0; f.normal[1] = 1; f.normal[2] = 0; f.color = 0xFFFFFFFF; floorV.push_back(f); }
                        for (uint32_t k : idx) floorI.push_back(base + k);
                        floorTop = std::min(floorTop, lo[1]);
                    }
                }
                remixapi_MeshHandle mh = fx ? MakeFxMesh(transientHash++, verts, idx, m.tex) : MakeMesh(transientHash++, verts, idx, MaterialFor(m.tex, mode | (m.skinned ? 0x100000 : 0), m.alphaRef));
                in.fxBaked = fx && fxLastBaked;
                if (!mh) { lastSkip++; continue; }
                transient.push_back(mh);
                in.mesh = mh; memcpy(in.xf.matrix, m.xf, 48);
                if (g_waterHorizon > 0 && waterKind == 2) { HullCand s{insts.size(), {}, {}, d.r.seq}; memcpy(s.lo, wlo, 12); memcpy(s.hi, whi, 12); skirtCand.push_back(s); }
                if (g_waterHorizon > 0 && waterKind == 1 && !flatSea.have && idx.size() >= 3) {   // the sea the ring is replaced by: material, height, uv scale, winding
                    const float* X = m.xf; auto W = [&](const float* p, int r) { return X[r * 4] * p[0] + X[r * 4 + 1] * p[1] + X[r * 4 + 2] * p[2] + X[r * 4 + 3]; };
                    float xmin = 1e30f, xmax = -1e30f, umin = 1e30f, umax = -1e30f;
                    for (const auto& v : verts) { const float wx = W(v.position, 0); xmin = std::min(xmin, wx); xmax = std::max(xmax, wx); umin = std::min(umin, v.texcoord[0]); umax = std::max(umax, v.texcoord[0]); }
                    float wind = 0;
                    for (size_t t = 0; t + 2 < idx.size() && fabsf(wind) < 1e-6f; t += 3) { const float* a = verts[idx[t]].position; const float* b = verts[idx[t + 1]].position; const float* c = verts[idx[t + 2]].position;
                        wind = (W(b, 2) - W(a, 2)) * (W(c, 0) - W(a, 0)) - (W(b, 0) - W(a, 0)) * (W(c, 2) - W(a, 2)); }
                    flatSea.wind = wind; flatSea.k = xmax > xmin ? (umax - umin) / (xmax - xmin) : 0.1f; flatSea.y = wlo[1];
                    flatSea.tex = m.tex; flatSea.mode = mode; flatSea.alphaRef = m.alphaRef; flatSea.in = in; flatSea.have = fabsf(wind) >= 1e-6f;
                }
                if (g_fxLights > 0 && in.fxBaked && fxEmitLast.on) AddFxEmit(fxEmitLast, m.xf);
                (m.skinned ? lastSkinned : lastStatic)++; lastTris += idx.size() / 3;
            }
            lastAlpha += m.alphaRef > 0;
            insts.push_back(in);
        }
        std::vector<char> drop(insts.size(), 0); bool anyDrop = false;   // --water-hull and --water-horizon drop instances; the list is compacted once
        if (!hullCand.empty() && !waterBoxes.empty()) {   // --water-hull: drop the instances wholly under the water, inside its outline
            int n = 0, under = 0; uint32_t firstSeq = 0; float coverMax = 0;
            for (const WaterBox& b : waterBoxes) {   // how much of the outline has scenery under it: a 64 x 64 grid of the boxes' footprints
                const int G = 64; std::vector<char> cell(G * G, 0); std::vector<size_t> in; const float sx = (b.hi[0] - b.lo[0]) / G, sz = (b.hi[1] - b.lo[1]) / G;
                if (sx <= 0 || sz <= 0) continue;
                for (size_t k = 0; k < hullCand.size(); k++) { const HullCand& h = hullCand[k];
                    if (!(h.i < drop.size() && h.hi[1] < b.y && h.lo[0] >= b.lo[0] && h.hi[0] <= b.hi[0] && h.lo[2] >= b.lo[1] && h.hi[2] <= b.hi[1])) continue;
                    in.push_back(k);
                    const int x0 = std::max(0, (int)((h.lo[0] - b.lo[0]) / sx)), x1 = std::min(G - 1, (int)((h.hi[0] - b.lo[0]) / sx));
                    const int z0 = std::max(0, (int)((h.lo[2] - b.lo[1]) / sz)), z1 = std::min(G - 1, (int)((h.hi[2] - b.lo[1]) / sz));
                    for (int z = z0; z <= z1; z++) for (int x = x0; x <= x1; x++) cell[z * G + x] = 1; }
                int c = 0; for (char v : cell) c += v; const float cover = c / (float)(G * G); coverMax = std::max(coverMax, cover); under += (int)in.size();
                if (cover < g_waterHullCover) for (size_t k : in) { const HullCand& h = hullCand[k]; if (!drop[h.i]) { drop[h.i] = 1; if (!n++) firstSeq = h.seq; } }
            }
            anyDrop |= n > 0;
            if (n != hullLogged && nHullLog < 20) { nHullLog++; hullLogged = n; Log("water hull: %d of %d draw(s) wholly under the water left out (first seq %u; %zu water outline(s), covered up to %.2f, open sea under %.2f)",
                n, under, firstSeq, waterBoxes.size(), coverMax, g_waterHullCover); }
        }
        const WaterBox* hb = nullptr; int nSkirt = 0;
        if (g_waterHorizon > 0 && flatSea.have && !skirtCand.empty()) {   // a non-flat water mesh round the flat sea's outline: the game's horizon ring
            for (const WaterBox& b : waterBoxes) if (fabsf(b.y - flatSea.y) < 1.0f) hb = &b;
            if (hb) { const float ex = std::max(hb->hi[0] - hb->lo[0], hb->hi[1] - hb->lo[1]), tol = 0.05f * ex;
                for (const HullCand& s : skirtCand)
                    if (s.i < drop.size() && !drop[s.i] && s.lo[1] < hb->y && s.lo[0] <= hb->lo[0] + tol && s.hi[0] >= hb->hi[0] - tol && s.lo[2] <= hb->lo[1] + tol && s.hi[2] >= hb->hi[1] - tol) {
                        drop[s.i] = 1; nSkirt++; anyDrop = true; } }
        }
        if (anyDrop) { size_t w = 0; for (size_t k = 0; k < insts.size(); k++) if (!drop[k]) insts[w++] = insts[k]; insts.resize(w); }
        if (nSkirt && hb) {   // --water-horizon: the flat sea goes on to the horizon instead, a ring of 8 triangles round its outline
            const float x0 = hb->lo[0], z0 = hb->lo[1], x1 = hb->hi[0], z1 = hb->hi[1], mx = 0.5f * (x0 + x1), mz = 0.5f * (z0 + z1);
            const float R = g_waterHorizon * std::max(x1 - x0, z1 - z0), y = flatSea.y;
            const float P[8][2] = {{x0, z0}, {x1, z0}, {x1, z1}, {x0, z1}, {mx - R, mz - R}, {mx + R, mz - R}, {mx + R, mz + R}, {mx - R, mz + R}};
            std::vector<remixapi_HardcodedVertex> hv(8); std::vector<uint32_t> hix;
            for (int k = 0; k < 8; k++) { remixapi_HardcodedVertex& v = hv[k]; v = {}; v.position[0] = P[k][0]; v.position[1] = y; v.position[2] = P[k][1]; v.normal[1] = 1;
                v.texcoord[0] = P[k][0] * flatSea.k; v.texcoord[1] = P[k][1] * flatSea.k; v.color = 0xFFFFFFFF; }
            for (uint32_t e = 0; e < 4; e++) { const uint32_t a = e, b = (e + 1) % 4, A = 4 + e, B = 4 + (e + 1) % 4; const uint32_t t[6] = {a, A, B, a, B, b};
                for (int q = 0; q < 6; q += 3) {   // the winding of the game's sea as the host sends it
                    const float* p0 = hv[t[q]].position; const float* p1 = hv[t[q + 1]].position; const float* p2 = hv[t[q + 2]].position;
                    const float ny = (p1[2] - p0[2]) * (p2[0] - p0[0]) - (p1[0] - p0[0]) * (p2[2] - p0[2]);
                    hix.push_back(t[q]); if ((ny > 0) == (flatSea.wind > 0)) { hix.push_back(t[q + 1]); hix.push_back(t[q + 2]); } else { hix.push_back(t[q + 2]); hix.push_back(t[q + 1]); } } }
            remixapi_MeshHandle mh = MakeMesh(transientHash++, hv, hix, MaterialFor(flatSea.tex, flatSea.mode, flatSea.alphaRef));
            if (mh) { transient.push_back(mh); Inst hi = flatSea.in; hi.mesh = mh; const float I[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}; memcpy(hi.xf.matrix, I, 48); insts.push_back(hi); }
            if (g_waterFloor > 0) { const uint32_t base = (uint32_t)floorV.size(); for (const auto& v : hv) floorV.push_back(v); for (uint32_t k : hix) floorI.push_back(base + k); }
            if (nHorizonLog < 6) { nHorizonLog++; Log("water horizon: %d ring mesh(es) replaced by the flat sea out to %.0f units (sea at y %.1f, outline %.0f x %.0f)%s", nSkirt, R, y, x1 - x0, z1 - z0, mh ? "" : " FAILED"); }
        }
        hullCand.clear(); skirtCand.clear(); waterBoxes.clear(); flatSea.have = false;
        if (!floorV.empty()) {   // --water-floor: below the water and below all scenery built so far
            const float y = std::min(floorTop - g_waterFloor, bmin[1] - 1.0f);
            for (auto& v : floorV) v.position[1] = y;
            remixapi_MeshHandle mh = FloorMaterial() ? MakeMesh(transientHash++, floorV, floorI, FloorMaterial()) : nullptr;
            if (mh) { transient.push_back(mh); Inst fi{}; fi.mesh = mh; const float I[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}; memcpy(fi.xf.matrix, I, 48); insts.push_back(fi); }
            if (nFloorLog < 4) { nFloorLog++; Log("water floor: %zu triangles at y %.1f (water %.1f, scenery bottom %.1f)%s", floorI.size() / 3, y, floorTop, bmin[1], mh ? "" : " FAILED"); }
            floorV.clear(); floorI.clear(); floorTop = 1e30f;
        }
        if (waterBelowNow != waterBelowLogged && nWaterBelowLog < 40) {
            nWaterBelowLog++; waterBelowLogged = waterBelowNow;
            Log("water seen from below: %d sheet(s) this frame (ripple x %.2f; from above x %.2f)", waterBelowNow, g_waterRippleBelow, g_waterRipple);
        }
        DropBeamParts(); SunFit();
        if (haveCam && insts.size() > 8) {   // diagnostic (12 Dec 2026): the deck's sky dome came and went in the live game
            const int now = domeNow ? 1 : 0;
            if (now != skyStatePrev && nSkyStateLog < 40) { nSkyStateLog++; Log("sky state: dome light %s (blended dome draw %s, fog %s limit %.3f colour %.3f %.3f %.3f, %zu layers, layer key %016llx, %zu draws)", now ? "on" : "OFF",
                skyBlendDome ? "found" : "none", fog.have ? "yes" : "no", fog.limit, fog.color[0], fog.color[1], fog.color[2], skyLayers.size(), (unsigned long long)skyLayerKey, draws.size()); }
            skyStatePrev = now;
        }
        placeholder = !haveCam || PlaceholderCamera();
        uiOnly = !haveCam && !ui.empty();
        {   // indoors: no sky this frame, as the fill dome's test in Submit. Switched after 30 frames in a row, as it rebuilds the scenery
            const bool in = g_indoorAmbient > 0 && haveCam && !placeholder && !uiOnly && !domeNow && g_fillDome > 0 && insts.size() > 8;
            if (g_indoorAmbient <= 0) { g_indoorNow = false; indoorRun = 0; }
            else if (in != g_indoorNow) { if (++indoorRun >= 30) { g_indoorNow = in; indoorRun = 0; Log("indoor ambient %s (x %.2f)", in ? "on" : "off", g_indoorAmbient); } }
            else indoorRun = 0;
        }
        if (!bg.empty()) {   // with no 3D camera (the shadow pass but no character in view): the overlay camera, and not shown black
            if (!haveCam || placeholder) { OverlayCamera(); placeholder = false; }
            BuildUI(bg, verts, idx, true);
        }
        if (haveCam && placeholder) OverlayCamera();
        if (g_fxProbeL >= 0 && haveCam) {   // probe: baked-effect material at the 2116 mask's opaque texel, white hue, level L.
            static remixapi_MeshHandle probe[3] = {};   // NDC x -0.7: 1 quad alpha a; -0.4: 10 quads alpha a; -0.1: 1 quad alpha 255
            static const int nq0[3] = {1, 10, 1}; int nq[3]; for (int k = 0; k < 3; k++) nq[k] = (g_fxProbeCol[k] || (g_fxProbeFlip & 16)) ? 1 : nq0[k];
            for (int pi = 0; pi < 3; pi++) {
                if (!probe[pi]) {
                    const float D = g_fxProbeD, tH = 1.0f / 3.0f, tW = tH * 16.0f / 9.0f, hs = 3.0f * D / 60.0f;
                    const float nx = -0.7f + 0.3f * pi, ny = 0.55f;
                    const uint32_t al = (pi == 2 && !g_fxProbeCol[2] && !(g_fxProbeFlip & 16)) ? 255u : (uint32_t)std::min(255, std::max(0, g_fxProbeA));
                    std::vector<remixapi_HardcodedVertex> V; std::vector<uint32_t> I;
                    for (int q = 0; q < nq[pi]; q++) {
                        float d = D + 0.5f * q * D / 60.0f, c[3];
                        c[0] = cam.position.x + cam.forward.x * d + cam.right.x * nx * d * tW + cam.up.x * ny * d * tH;
                        c[1] = cam.position.y + cam.forward.y * d + cam.right.y * nx * d * tW + cam.up.y * ny * d * tH;
                        c[2] = cam.position.z + cam.forward.z * d + cam.right.z * nx * d * tW + cam.up.z * ny * d * tH;
                        const float sx[4] = {-1, 1, 1, -1}, sy[4] = {-1, -1, 1, 1};
                        uint32_t b = (uint32_t)V.size();
                        for (int k = 0; k < 4; k++) {
                            remixapi_HardcodedVertex v{};
                            v.position[0] = c[0] + (cam.right.x * sx[k] + cam.up.x * sy[k]) * hs;
                            v.position[1] = c[1] + (cam.right.y * sx[k] + cam.up.y * sy[k]) * hs;
                            v.position[2] = c[2] + (cam.right.z * sx[k] + cam.up.z * sy[k]) * hs;
                            const float ns = (g_fxProbeFlip & 1) ? 1.0f : -1.0f;   // flip 1: normal away from the camera; 2: winding reversed
                            v.normal[0] = ns * cam.forward.x; v.normal[1] = ns * cam.forward.y; v.normal[2] = ns * cam.forward.z;
                            v.texcoord[0] = 0.125f; v.texcoord[1] = 0.4685f; v.color = al << 24 | 0xFFFFFFu;
                            if (g_fxProbeFlip & 8) v.color = al << 24 | 0xFF2000u;   // 8: red hue (the halo's)
                            if (g_fxProbeCol[pi]) v.color = al << 24 | (g_fxProbeCol[pi] & 0xFFFFFFu);
                            if (g_fxProbeFlip & 4) { v.texcoord[0] = sx[k] < 0 ? 0.004f : 0.246f; v.texcoord[1] = sy[k] < 0 ? 0.499f : 0.438f; }   // 4: the halo sprite
                            if (g_fxProbeFlip & 16) { v.texcoord[0] = ((pi + 1) * 16 + 8) / 64.0f; v.texcoord[1] = 0.5f; }   // 16: texture alpha 128 / 64 / 32
                            V.push_back(v);
                        }
                        uint32_t ix[6] = {b, b + 1, b + 2, b, b + 2, b + 3};
                        if (g_fxProbeFlip & 2) { std::swap(ix[1], ix[2]); std::swap(ix[4], ix[5]); }
                        I.insert(I.end(), ix, ix + 6);
                    }
                    remixapi_MeshInfoSurfaceTriangles st{}; st.vertices_values = V.data(); st.vertices_count = V.size();
                    st.indices_values = I.data(); st.indices_count = I.size(); st.skinning_hasvalue = 0;
                    st.material = MaterialFor((g_fxProbeFlip & 16) ? kProbeBandsTex : 2116, 4 | (int)((0xFFFu | (uint32_t)g_fxProbeL << 12 | 1u << 18) << 4), 0);
                    remixapi_MeshInfo mi{}; mi.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO; mi.hash = 0x9b0be0000ULL + pi; mi.surfaces_values = &st; mi.surfaces_count = 1;
                    if (rx.CreateMesh(&mi, &probe[pi]) != REMIXAPI_ERROR_CODE_SUCCESS) probe[pi] = nullptr;
                    Log("fx probe %d: %d quads alpha %u level %d (%.2f x gain %.2f) -> %p", pi, nq[pi], al, g_fxProbeL, BakeLevel(g_fxProbeL), g_fxBakeGain, (void*)probe[pi]);
                }
                if (!probe[pi]) continue;
                Inst in{}; in.mesh = probe[pi]; in.xf.matrix[0][0] = in.xf.matrix[1][1] = in.xf.matrix[2][2] = 1;
                in.effect = true; in.fxBaked = true; in.vertexColor = true; in.blend = true; lastFx++;
                insts.push_back(in);
            }
        }
        if (!ui.empty()) BuildUI(ui, verts, idx);
    }
    // Overlay quads -> world-space quads on a plane g_uiDistance in front of the camera, at the same screen position
    // (NDC from the draw's own orthographic WVP). Rendered like the additive effects (texture albedo x COLOR0 emission).
    void BgDepthAdd(float x, float y, float z) { bgDepth = std::max(bgDepth, (x - cam.position.x) * cam.forward.x + (y - cam.position.y) * cam.forward.y + (z - cam.position.z) * cam.forward.z); }
    void BuildUI(const std::vector<const Draw*>& ui, std::vector<remixapi_HardcodedVertex>& verts, std::vector<uint32_t>& idx, bool background = false) {
        if (!haveCam) OverlayCamera();   // no 3D pass this frame (boot notice, logo)
        const float bgDist = std::max(g_bgMinDist, 1.5f * bgDepth);
        if (background && nBgLog < 20) { nBgLog++; Log("painted background: %zu prerendered quads behind the 3D draws, at %.0f (farthest 3D vertex %.0f)", ui.size(), bgDist, bgDepth); }
        if (background) { bgFrameNo++;   // --bg-cutout: kept pieces not drawn for 300 painted frames go
            for (auto it = bgMeshes.begin(); it != bgMeshes.end();) { if (it->second.last + 300 < bgFrameNo) { if (it->second.h) retired.push_back(it->second.h); it = bgMeshes.erase(it); } else ++it; } }
        float th = tanf(cam.fovYInDegrees * 0.5f / 57.29578f), tw = th * cam.aspect;
        const remixapi_Float3D& P = cam.position; const remixapi_Float3D& F = cam.forward; const remixapi_Float3D& U = cam.up; const remixapi_Float3D& R = cam.right;
        int layer = 0;
        for (const Draw* dp : ui) {
            const Draw& d = *dp;
            int kind = sc.UiKind(d);
            float dist = background ? bgDist * (1.0f - 0.0004f * layer++) : g_uiDistance - 0.002f * layer++;   // later draws slightly nearer (layered logo quads)
            DrawMeta m; GetMeta(sc, d, m, true);
            uint32_t col = 0;   // kinds 2/3: no COLOR0 in the layout; colour (x 0.5, PS2 scale) from the PS constants
            if (kind != 1) {
                m.tex = d.r.srv[0]; m.vertexColor = true;
                const float* pc = (const float*)d.psCb.data(); size_t npc = d.psCb.size() / 4;
                float c[4] = {1, 1, 1, 1};
                if (kind == 3 && npc >= 4) for (int i = 0; i < 4; i++) c[i] = pc[i];
                if (kind == 2 && npc >= 85 * 4) for (int i = 0; i < 4; i++) c[i] = pc[84 * 4 + i] * pc[63 * 4 + i];
                auto b8 = [](float x) { return (uint32_t)std::min(255.0f, std::max(0.0f, x * 127.5f + 0.5f)); };
                col = (b8(c[3]) << 24) | (b8(c[0]) << 16) | (b8(c[1]) << 8) | b8(c[2]);
            }
            if (const char* err = BuildVerts(sc, d, m, verts, idx)) { skipReasons[std::string("ui: ") + err]++; continue; }
            const float* M = kind == 3 ? (const float*)d.vsCb.data() : (const float*)(d.vsCb.data() + m.vs->wvp);
            for (auto& v : verts) {
                float x = v.position[0], y = v.position[1], z = v.position[2], cx, cy;
                if (kind == 3) {
                    float px = M[0] * x + M[1] * y + M[3], py = M[4] * x + M[5] * y + M[7];
                    cx = M[20] * px + M[21] * py + M[28]; cy = M[24] * px + M[25] * py + M[29];
                    v.texcoord[0] = M[12] * x + M[13] * y + M[15]; v.texcoord[1] = M[16] * x + M[17] * y + M[19];
                } else { cx = M[0] * x + M[1] * y + M[2] * z + M[3]; cy = M[4] * x + M[5] * y + M[6] * z + M[7]; }
                if (kind != 1) v.color = col;
                float sx = cx * tw * dist, sy = cy * th * dist;
                v.position[0] = P.x + F.x * dist + R.x * sx + U.x * sy;
                v.position[1] = P.y + F.y * dist + R.y * sx + U.y * sy;
                v.position[2] = P.z + F.z * dist + R.z * sx + U.z * sy;
                v.normal[0] = -F.x; v.normal[1] = -F.y; v.normal[2] = -F.z;
            }
            // The logo layers (kind 2) are opaque black outside the artwork and cover each other (depth tested, later layer
            // nearer). Remix's AlphaEmissive blend is additive whatever the blend factors (tried SRC_ALPHA/ONE_MINUS_SRC_ALPHA:
            // no change), so they are opaque emissive quads; the nearest layer wins. No alpha test: the transparent strip
            // would be black on black anyway, and an alpha-tested transient quad rebuilt every frame (opacity micromaps)
            // went with heap corruption in the live host (two runs, 0xC0000374).
            if (background && kind == 2 && g_bgCutout) {
                if (const TexFile* cut = CutDdsFor(m.tex)) {   // see-through texels: alpha tested, in camera space, kept from frame to frame
                    std::vector<remixapi_HardcodedVertex> lv = verts;
                    for (auto& v : lv) { const float wx = v.position[0] - P.x, wy = v.position[1] - P.y, wz = v.position[2] - P.z;
                        v.position[0] = wx * R.x + wy * R.y + wz * R.z; v.position[1] = wx * U.x + wy * U.y + wz * U.z; v.position[2] = wx * F.x + wy * F.y + wz * F.z;
                        v.normal[0] = 0; v.normal[1] = 0; v.normal[2] = -1; }
                    const uint64_t key = Fnv(lv.data(), lv.size() * sizeof(lv[0]), Fnv(idx.data(), idx.size() * 4, 0xB6C07000ULL + m.tex));
                    auto bi = bgMeshes.find(key);
                    if (bi == bgMeshes.end() && bgMeshes.size() >= 48) goto solid;   // a background that moves: as before, drawn solid
                    if (bi == bgMeshes.end()) { BgMesh b; b.h = MakeMesh(key, lv, idx, BgCutMaterial(m.tex, cut)); bi = bgMeshes.emplace(key, b).first;
                        if (nBgCutLog < 20) { nBgCutLog++; Log("painted background: see-through piece tex %u kept (%zu kept)%s", m.tex, bgMeshes.size(), b.h ? "" : " FAILED"); } }
                    bi->second.last = bgFrameNo;
                    if (bi->second.h) {
                        Inst in{}; in.mesh = bi->second.h; in.uiKind = kind;
                        const float CM[12] = {R.x, U.x, F.x, P.x, R.y, U.y, F.y, P.y, R.z, U.z, F.z, P.z}; memcpy(in.xf.matrix, CM, 48);
                        insts.push_back(in); lastUi++; continue;
                    }
                }
            }
            solid:
            bool opaque = kind == 2;
            remixapi_MeshHandle mh = opaque ? MakeMesh(transientHash++, verts, idx, MaterialFor(m.tex, 2 | 0x10000, 0))
                                            : MakeFxMesh(transientHash++, verts, idx, m.tex, true);
            if (!mh) continue;
            transient.push_back(mh);
            Inst in{}; in.mesh = mh; in.vertexColor = !opaque && m.vertexColor; in.effect = !opaque; in.ui = !background; in.uiKind = kind;   // a background goes black with its scene
            float id[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}; memcpy(in.xf.matrix, id, 48);
            insts.push_back(in); lastUi++;
        }
    }
    // The keeper: one black, unlit triangle of 1 unit, 5 km below the origin (no scene reaches it, no camera resolves it).
    // Its only job is to be an instance in every frame that has a camera (see g_keeper). Lives until Reset().
    remixapi_MeshHandle keeper = nullptr; remixapi_MaterialHandle keeperMat = nullptr; bool keeperFailed = false;
    int DrawKeeper() {
        if (keeperFailed) return 0;
        if (!keeper) {
            remixapi_MaterialInfoOpaqueEXT op{}; op.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
            op.albedoConstant = {0, 0, 0}; op.opacityConstant = 1; op.roughnessConstant = 1; op.metallicConstant = 0; op.alphaTestType = 7;
            remixapi_MaterialInfo mi{}; mi.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO; mi.pNext = &op; mi.hash = 0x4b45455045520001ULL;
            mi.emissiveIntensity = 0; mi.emissiveColorConstant = {0, 0, 0};
            mi.spriteSheetRow = 1; mi.spriteSheetCol = 1; mi.spriteSheetFps = 0; mi.filterMode = 1; mi.wrapModeU = 1; mi.wrapModeV = 1;
            if (rx.CreateMaterial(&mi, &keeperMat) != REMIXAPI_ERROR_CODE_SUCCESS) keeperMat = nullptr;
            std::vector<remixapi_HardcodedVertex> v(3); std::vector<uint32_t> ix = {0, 1, 2};
            const float p[3][3] = {{0, 0, 0}, {1, 0, 0}, {0, 0, 1}};
            for (int k = 0; k < 3; k++) { memcpy(v[k].position, p[k], 12); v[k].normal[1] = 1; v[k].color = 0xFF000000u; }
            keeper = keeperMat ? MakeMesh(0x4b45455045520002ULL, v, ix, keeperMat) : nullptr;
            Log("keeper instance: material %p, mesh %p", (void*)keeperMat, (void*)keeper);
            if (!keeper) { keeperFailed = true; return 1; }
        }
        remixapi_InstanceInfo ii{}; ii.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO; ii.mesh = keeper; ii.doubleSided = 1;
        ii.transform.matrix[0][0] = ii.transform.matrix[1][1] = ii.transform.matrix[2][2] = 1; ii.transform.matrix[1][3] = -50000.0f;
        return rx.DrawInstance(&ii) != REMIXAPI_ERROR_CODE_SUCCESS ? 1 : 0;
    }
    int Submit(bool hidden = false) {   // camera + instances for one Remix frame (hidden: camera only = black); returns error count
        int errs = 0;
        if (!haveCam) return 0;
        remixapi_CameraInfo ci{}; ci.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO; ci.pNext = &cam; ci.type = REMIXAPI_CAMERA_TYPE_WORLD;
        if (g_skyCamera) { ci.type = REMIXAPI_CAMERA_TYPE_SKY; if (rx.SetupCamera(&ci) != REMIXAPI_ERROR_CODE_SUCCESS) errs++; ci.type = REMIXAPI_CAMERA_TYPE_WORLD; }
        if (rx.SetupCamera(&ci) != REMIXAPI_ERROR_CODE_SUCCESS) errs++;
        if (g_keeper) errs += DrawKeeper();   // never a camera without an instance (see g_keeper)
        DrawFxLights(hidden);
        if (g_fillDomeTest) domeNow = nullptr;
        if (domeNow && !hidden && rx.DrawLightInstance(domeNow) != REMIXAPI_ERROR_CODE_SUCCESS) errs++;
        if (!domeNow && !hidden && !uiOnly && g_fillDome > 0 && insts.size() > 8) { remixapi_LightHandle fd = FillDome(); if (fd && rx.DrawLightInstance(fd) != REMIXAPI_ERROR_CODE_SUCCESS) errs++; }
        for (auto& in : insts) {
            if (hidden && !in.ui) continue;   // black: only the overlay (credits on black)
            remixapi_InstanceInfo ii{}; ii.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO; ii.categoryFlags = in.category | (in.effect ? g_fxCategory : 0); ii.mesh = in.mesh; ii.transform = in.xf; ii.doubleSided = in.oneSided ? 0 : 1;
            remixapi_InstanceInfoBlendEXT be{};
            if (in.effect) {   // additive effect: colour = tex x COLOR0 x 2, alpha = tex.a x COLOR0.a x 2, dst += colour x alpha
                be.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT; be.alphaBlendEnabled = 1;
                be.srcColorBlendFactor = 6; be.dstColorBlendFactor = 1; be.colorBlendOp = 0;            // VK src alpha / one / add
                be.srcAlphaBlendFactor = 1; be.dstAlphaBlendFactor = 1; be.alphaBlendOp = 0; be.writeMask = 0xF;
                // Colour: black (SelectArg1 of a black TFactor). Remix adds blended albedo as light by itself (a dim, wrongly
                // coloured haze that ignores the texture rgb); the light comes from the material's emissive constant instead.
                be.textureColorOperation = (g_fxMode == 0 || g_fxMode == 2) ? 4 : 1; be.textureColorArg1Source = (g_fxMode == 0 || g_fxMode == 2 || g_fxMode == 4) ? 1 : 3; be.textureColorArg2Source = 2;
                be.textureAlphaOperation = in.vertexColor ? (g_fxAlpha2x ? 4 : 3) : 1; be.textureAlphaArg1Source = 1; be.textureAlphaArg2Source = 2;
                be.alphaTestCompareOp = 7; be.tFactor = g_fxMode == 3 ? 0xFFFFFFFF : 0xFF000000;
                if (in.fxBaked) {   // baked: mask x hue; alpha = mask.a x vertex.a (no 2x: the bake encodes sqrt(brightness / level))
                    be.textureColorOperation = 3; be.textureColorArg1Source = 1; be.textureColorArg2Source = 2;
                    be.textureAlphaOperation = 3; be.textureAlphaArg1Source = 1; be.textureAlphaArg2Source = 2;
                }
                else if (g_fxMode == 4 && g_fxAlbedo < 0.999f) {   // albedo = texture x grey TFactor
                    uint32_t g = (uint32_t)std::min(255.0f, std::max(0.0f, g_fxAlbedo * 255.0f + 0.5f));
                    be.textureColorOperation = 3; be.textureColorArg1Source = 1; be.textureColorArg2Source = 3; be.tFactor = 0xFF000000 | g << 16 | g << 8 | g;
                }
                ii.pNext = &be;
            } else if (in.vertexColor) {   // albedo = texture x vertex colour x 2 (the environment PS: tex * COLOR0, PS2 0.5 = 1.0)
                be.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT; be.alphaBlendEnabled = in.blend;
                be.srcColorBlendFactor = 6; be.dstColorBlendFactor = 7; be.colorBlendOp = 0;            // VK src alpha / one minus src alpha / add
                be.srcAlphaBlendFactor = 1; be.dstAlphaBlendFactor = 0; be.alphaBlendOp = 0; be.writeMask = 0xF;
                int vcm = g_vcMode == 3 && in.blend && !in.vcRes ? 2 : g_vcMode;   // residual: blended surfaces (shimmer, glow sheets) as baked, unless --vc-blend
                be.textureColorOperation = vcm == 1 ? 4 : 3; be.textureColorArg1Source = 1; be.textureColorArg2Source = 2;   // Modulate(2x)(Texture, VertexColor0)
                if (g_envOp >= 0 && !in.blend) be.textureColorOperation = g_envOp;
                be.textureAlphaOperation = 3; be.textureAlphaArg1Source = 1; be.textureAlphaArg2Source = 2;   // Modulate
                be.alphaTestCompareOp = 7; be.isVertexColorBakedLighting = vcm == 2; be.tFactor = 0xFFFFFFFF;
                ii.pNext = &be;
            } else if (in.skinned && g_chrLight) {   // the vertex colour is the game's light on the character
                be.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT; be.alphaBlendEnabled = in.blend;
                be.srcColorBlendFactor = in.blend ? 6 : 1; be.dstColorBlendFactor = in.blend ? 7 : 0; be.colorBlendOp = 0; be.srcAlphaBlendFactor = 1; be.dstAlphaBlendFactor = 0; be.writeMask = 0xF;
                be.textureColorOperation = g_chrLight == 2 ? 1 : 3; be.textureColorArg1Source = 1; be.textureColorArg2Source = 2;
                be.textureAlphaOperation = 1; be.textureAlphaArg1Source = 1; be.textureAlphaArg2Source = 2;
                be.alphaTestCompareOp = 7; be.tFactor = 0xFFFFFFFF;
                ii.pNext = &be;
            } else if (in.skinned && fabsf(g_chrAlbedo - 1.0f) > 1e-3f) {   // character: albedo = texture x vertex colour k (k <= 1, see g_chrOp)
                uint32_t g = (uint32_t)std::min(255.0f, std::max(0.0f, g_chrAlbedo * 127.5f + 0.5f));
                be.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT; be.alphaBlendEnabled = 0;
                be.srcColorBlendFactor = 1; be.dstColorBlendFactor = 0; be.colorBlendOp = 0; be.srcAlphaBlendFactor = 1; be.dstAlphaBlendFactor = 0; be.writeMask = 0xF;
                be.textureColorOperation = g_chrOp; be.textureColorArg1Source = 1; be.textureColorArg2Source = 2;   // Modulate(texture, vertex colour k)
                be.textureAlphaOperation = 1; be.textureAlphaArg1Source = 1; be.textureAlphaArg2Source = 2;   // SelectArg1: texture alpha
                be.alphaTestCompareOp = 7; be.tFactor = 0xFFFFFFFF; (void)g;
                ii.pNext = &be;
            }
            if (in.skyOpen) {   // additive (dst + src): over the empty background the same picture, and no shadow on the scene
                if (!ii.pNext) { be.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT; be.colorBlendOp = 0; be.alphaBlendOp = 0; be.writeMask = 0xF; be.textureColorOperation = 1; be.textureColorArg1Source = 1; be.textureColorArg2Source = 2; be.alphaTestCompareOp = 7; be.tFactor = 0xFFFFFFFF; ii.pNext = &be; }
                be.alphaBlendEnabled = 1; be.srcColorBlendFactor = 1; be.dstColorBlendFactor = 1; be.srcAlphaBlendFactor = 1; be.dstAlphaBlendFactor = 1;
                be.textureAlphaOperation = 1; be.textureAlphaArg1Source = 3; be.textureAlphaArg2Source = 2; be.isVertexColorBakedLighting = 0;
            }
            bool saneXf = true;
            for (int r = 0; r < 3; r++) for (int c = 0; c < 4; c++) saneXf &= std::isfinite(ii.transform.matrix[r][c]) && fabsf(ii.transform.matrix[r][c]) < kSaneLimit;
            if (!saneXf) { if (nInsane++ < 20) Log("insane instance transform (%g %g %g / %g %g %g): skipped", ii.transform.matrix[0][0], ii.transform.matrix[1][1],
                                                     ii.transform.matrix[2][2], ii.transform.matrix[0][3], ii.transform.matrix[1][3], ii.transform.matrix[2][3]); continue; }
            if (rx.DrawInstance(&ii) != REMIXAPI_ERROR_CODE_SUCCESS) errs++;
        }
        return errs;
    }
    void AfterPresent() { for (auto h : retired) rx.DestroyMesh(h); retired.clear(); }
    void Reset() {   // new game process: ids start over
        for (auto h : transient) rx.DestroyMesh(h);
        for (auto h : retired) rx.DestroyMesh(h);
        for (auto& c : cache) if (c.second.mesh) rx.DestroyMesh(c.second.mesh);
        for (auto& m : mats) if (m.second) rx.DestroyMaterial(m.second);
        if (keeper) rx.DestroyMesh(keeper);
        if (keeperMat) rx.DestroyMaterial(keeperMat);
        for (auto& b : bgMeshes) if (b.second.h) rx.DestroyMesh(b.second.h); bgMeshes.clear();
        for (auto& c : bgCutMats) if (c.second) rx.DestroyMaterial(c.second); bgCutMats.clear(); cutDds.clear();
        keeper = nullptr; keeperMat = nullptr; keeperFailed = false;
        transient.clear(); retired.clear(); cache.clear(); mats.clear(); ddsOf.clear(); insts.clear(); haveCam = false;
        for (FxSlot& s : fxSlots) if (s.h) rx.DestroyLight(s.h); fxSlots.clear(); fxLastT = -1; for (auto& h : beamLightH) if (h) { rx.DestroyLight(h); h = nullptr; } if (fillDome) { rx.DestroyLight(fillDome); fillDome = nullptr; } fillDomeTried = false; for (auto h : skyDomes) rx.DestroyLight(h); skyDomes.clear(); skyDomeOf.clear(); domeNow = nullptr; skyBase.clear(); skyLayerIs.clear();
    }
};

// ------------------------------------------------------------------ screen fade
// The game fades with screenfade.fx quads (hook: REC_FRAME_END fadeK/fadeC, shown = scene * fadeK + fadeC). Fades are to
// black here, so the scene factor becomes exposure: rtx.tonemap.exposureBias = (rtx.conf value) + log2(fadeK).
struct Fade {
    remixapi_Interface& rx; float base = 0, cur = 1e9f; bool fading = false;
    Fade(remixapi_Interface& r, const std::wstring& conf) : rx(r) {
        FILE* f = _wfopen(conf.c_str(), L"r"); char line[512];
        if (f) { while (fgets(line, sizeof(line), f)) { float v; if (sscanf(line, " rtx.tonemap.exposureBias = %f", &v) == 1) base = v; } fclose(f); }
    }
    void Set(float ev) {
        if (fabsf(ev - cur) < 0.02f) return;
        cur = ev; char v[32]; snprintf(v, sizeof(v), "%.3f", ev);
        if (rx.SetConfigVariable) rx.SetConfigVariable("rtx.tonemap.exposureBias", v);
    }
    float k = 1;
    void Apply(float kIn, const float* c, uint32_t gameFrame) {
        k = kIn < 0 ? 0 : kIn > 1 ? 1 : kIn;
        bool now = k < 0.999f;
        if (now != fading) { fading = now; Log("fade %s at game frame %u (scene x %.3f, + %.2f %.2f %.2f)", now ? "on" : "off", gameFrame, k, c[0], c[1], c[2]); }
        // black: scene not submitted. With the game's 2D layer and real alpha the fade quad itself is in the layer: no exposure
    // fade (keyed on black, mode 1, a black fade quad is invisible: exposure fade as before).
        Set(base + (k >= 0.999f || Black() || (g_uiFromGame && g_uiAlphaMode != 1) ? 0.0f : std::max(log2f(std::max(k, 1e-6f)), -20.0f)));
    }
    void Restore() { Set(base); k = 1; }
    bool Black() const { return k < 0.004f; }
};

// ------------------------------------------------------------------ lights (lights.ini in the run dir; re-read when it changes)
//   distant <dx> <dy> <dz>  <r> <g> <b>  <angle deg>     direction the light travels; a white surface facing it shows ~ r g b
//   sphere  <x> <y> <z>  <radius>  <r> <g> <b>           world units (1 ~ 10 cm); r g b = surface radiance
struct Lights {
    remixapi_Interface& rx; std::wstring path; FILETIME stamp{}; bool have = false; double lastCheck = -10;
    std::vector<remixapi_LightHandle> handles;
    // "chrlights <scale> [count]": the game's own per-shot character lights (direction towards the light + colour, 3 of them)
    // as distant lights of colour x scale, updated whenever the game changes them (frame 1000: key from (0.74, 0.66, -0.14);
    // the campfire shots: from (-0.18, 0.755, -0.63)). The game shades them half-Lambert squared; scale calibrated by tune.
    float chrScale = 0; int chrCount = 3; float chrAngle = 1.0f; std::vector<remixapi_LightHandle> chrHandles; float chrLast[18] = {}; bool chrValid = false;
    Lights(remixapi_Interface& r, const std::wstring& p) : rx(r), path(p) {}
    void ClearChr() { for (auto h : chrHandles) rx.DestroyLight(h); chrHandles.clear(); chrValid = false; }
    remixapi_LightHandle sunHandle = nullptr; uint64_t sunKey = 0;
    void ClearSun() { if (sunHandle) rx.DestroyLight(sunHandle); sunHandle = nullptr; sunKey = 0; }
    void UpdateSun() {   // see g_sunAuto
        if (g_sunAuto <= 0 || !g_sunShOn) { if (sunHandle) ClearSun(); return; }
        const uint64_t key = (g_sunShKey | 1) ^ (g_sunFitOn ? g_sunFitKey * 0x9E3779B97F4A7C15ULL : 0) ^ ((uint64_t)lroundf(g_sunFit * 256) << 40) ^ ((uint64_t)lroundf(g_sunNight * 4096) << 20) ^ ((uint64_t)lroundf(g_sunVol * 64) << 54) ^ ((uint64_t)lroundf(g_sunFitWarm * 64) << 30);
        if (sunKey == key) return;
        ClearSun(); sunKey = key;
        auto lum = [](const float* c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; };
        const float l0 = lum(g_sunSh[0]); float d[3] = {lum(g_sunSh[3]), lum(g_sunSh[1]) - 0.866f * l0, lum(g_sunSh[2])};
        float len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        // A sky that is brighter towards the horizon all round (Besaid beach: blue above a band of white clouds, no sun in the texture) has a long d
        // that points down, and what is left sideways is noise: raised to the lowest sun height it gave a low blue "sun" from another side with each bake.
        const float side = sqrtf(d[0] * d[0] + d[2] * d[2]);
        const float sideShare = l0 > 0 ? side / l0 : 0.0f, upShare = l0 > 0 ? d[1] / l0 : 0.0f, clearShare = l0 > 0 ? len / l0 : 0.0f;
        // From the sky itself: kind 1 skies (painted domes with a sun or a sunset side). Kind 2 (lit shader domes, backdrops) only through the fit.
        const bool fromSky = g_sunKind == 1 && l0 > 0 && len >= g_sunClear * l0 && !(d[1] < 0 && side < g_sunSide * l0);
        float strength = g_sunAuto;
        if (fromSky) {
            for (float& v : d) v /= len;
            const float minY = sinf(g_sunMinElev / 57.29578f);
            if (d[1] < minY) { float hl = sqrtf(d[0] * d[0] + d[2] * d[2]); if (hl > 1e-5f) { float k = sqrtf(1 - minY * minY) / hl; d[0] *= k; d[2] *= k; } else d[0] = sqrtf(1 - minY * minY); d[1] = minY; }
        } else {
            const char* why = g_sunFit <= 0 ? "sun-fit is off" : g_sunLevel < g_sunNight ? "night" : !g_sunFitOn ? "the scene's painted light is not fitted yet" : nullptr;
            if (why) { Log("lights: sun: the sky has no clear bright side (%.3f of its level, sideways %.3f, up %.3f; kind %d, level %.3f) and %s: no sun", clearShare, sideShare, upShare, g_sunKind, g_sunLevel, why); return; }
            memcpy(d, g_sunFitDir, sizeof(d)); strength = g_sunFit;
        }
        float keep[9][3], e[3]; memcpy(keep, g_domeSh, sizeof(keep)); memcpy(g_domeSh, g_sunSh, sizeof(keep)); DomeIrr(d, e); memcpy(g_domeSh, keep, sizeof(keep));
        { const float el = lum(e); for (float& v : e) v = std::max(0.0f, el + (v - el) * g_sunSat);
          if (!fromSky) { const float warm[3] = {1.00f, 0.96f, 0.88f}; for (int k = 0; k < 3; k++) e[k] = el * std::max(0.0f, 1.0f + (warm[k] - 1.0f) * g_sunFitWarm); } }   // the sky's level on that side, as sunlight
        remixapi_LightInfoDistantEXT dl{}; dl.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT;
        dl.direction = {-d[0], -d[1], -d[2]}; dl.angularDiameterDegrees = g_sunAngle; dl.volumetricRadianceScale = g_sunVol;
        float sa = sinf(g_sunAngle * 0.5f / 57.29578f), g = strength * g_lightScale / (sa * sa);
        remixapi_LightInfo li{}; li.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO; li.hash = 0x5C17000ULL ^ key; li.pNext = &dl;
        li.radiance = {e[0] * g, e[1] * g, e[2] * g};
        if (rx.CreateLight(&li, &sunHandle) != REMIXAPI_ERROR_CODE_SUCCESS) sunHandle = nullptr;
        if (fromSky) Log("lights: sun from the sky: light comes from (%.2f %.2f %.2f), %.1f deg up, colour %.3f %.3f %.3f x %.2f, clear side %.2f (sideways %.3f, up %.3f)", d[0], d[1], d[2], asinf(d[1]) * 57.29578f, e[0], e[1], e[2], strength, clearShare, sideShare, upShare);
        else Log("lights: sun from the painted light: comes from (%.2f %.2f %.2f), %.1f deg up, colour %.3f %.3f %.3f x %.2f (sky kind %d, level %.3f, no bright side: clear %.3f, sideways %.3f)", d[0], d[1], d[2], asinf(d[1]) * 57.29578f, e[0], e[1], e[2], strength, g_sunKind, g_sunLevel, clearShare, sideShare);
    }
    void Clear() { for (auto h : handles) rx.DestroyLight(h); handles.clear(); ClearChr(); ClearSun(); }
    void UpdateChr(const float* set) {   // set: 3 x (dir[3], colour[3]); nullptr = keep the last
        if (g_chrLight) { if (!chrHandles.empty()) ClearChr(); return; }   // the characters carry their light themselves
        if (!set) return;   // no character lights in this frame (boot logos, menus): keep the last. Without this a live run in the relit look
                            // crashed at its first frame (12 Dec 2026: memcpy from nullptr; replays always carry a set)
        bool same = chrValid; for (int i = 0; i < 18 && same; i++) same = fabsf(set[i] - chrLast[i]) < 1e-3f;
        if (same) return;
        ClearChr(); memcpy(chrLast, set, sizeof(chrLast)); chrValid = true;
        if (chrScale <= 0) return;   // no "chrlights" line in the lights file: no character lights as scene lights
        for (int i = 0; i < std::min(chrCount, 3); i++) {
            const float* L = set + i * 6; const float* c = L + 3;
            float len = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]); if (len < 1e-4f || c[0] + c[1] + c[2] <= 0) continue;
            remixapi_LightInfoDistantEXT dl{}; dl.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT;
            dl.direction = {-L[0] / len, -L[1] / len, -L[2] / len};   // Remix: the direction the light travels
            dl.angularDiameterDegrees = chrAngle; dl.volumetricRadianceScale = 1;
            float sa = sinf(chrAngle * 0.5f / 57.29578f), g = chrScale * g_lightScale / (sa * sa);
            remixapi_LightInfo li{}; li.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO; li.hash = 0xC4A0ULL + i; li.pNext = &dl;
            li.radiance = {c[0] * g, c[1] * g, c[2] * g};
            remixapi_LightHandle h = nullptr;
            if (rx.CreateLight(&li, &h) == REMIXAPI_ERROR_CODE_SUCCESS && h) chrHandles.push_back(h);
        }
        Log("lights: character lights %zu from the game x %.3f: (%.2f %.2f %.2f) %.2f %.2f %.2f | (%.2f %.2f %.2f) %.2f %.2f %.2f | (%.2f %.2f %.2f) %.2f %.2f %.2f",
            chrHandles.size(), chrScale, set[0], set[1], set[2], set[3], set[4], set[5], set[6], set[7], set[8], set[9], set[10], set[11], set[12], set[13], set[14], set[15], set[16], set[17]);
    }
    void Poll(double now) {
        if (now - lastCheck < 1.0) return;
        lastCheck = now;
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) { if (have) { Clear(); have = false; Log("lights: file gone, lights cleared"); } return; }
        if (have && CompareFileTime(&a.ftLastWriteTime, &stamp) == 0) return;
        stamp = a.ftLastWriteTime; have = true; Load();
    }
    void Load() {
        Clear(); g_resLights.clear(); chrScale = 0;
        FILE* f = _wfopen(path.c_str(), L"r"); if (!f) return;
        char line[512]; int n = 0, bad = 0;
        while (fgets(line, sizeof(line), f)) {
            char* hash = strchr(line, '#'); if (hash) *hash = 0;
            char kind[32] = {}; float v[8] = {};
            int k = sscanf(line, "%31s %f %f %f %f %f %f %f %f", kind, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
            if (k <= 0) continue;
            remixapi_LightInfo li{}; li.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO; li.hash = Fnv(line, strlen(line), 0x11600 + n);
            remixapi_LightInfoDistantEXT dl{}; remixapi_LightInfoSphereEXT sl{};
            if (!strcmp(kind, "distant") && k >= 8) {
                float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); if (len <= 0) { bad++; continue; }
                dl.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT; dl.direction = {v[0] / len, v[1] / len, v[2] / len};
                dl.angularDiameterDegrees = k >= 8 ? v[6] : 0.5f; dl.volumetricRadianceScale = 1;
                // Remix takes the disk's radiance: a white surface facing a disk of half-angle a shows radiance * sin^2(a).
                // lights.ini gives what that surface shows, so a 1 deg sun needs radiance x 13000 (before 08:50 it was
                // passed through raw: the sun contributed nothing, only the 120 deg fill and the fire lit the scene).
                float sa = sinf(std::min(std::max(dl.angularDiameterDegrees, 0.01f), 179.0f) * 0.5f / 57.29578f), g = 1.0f / (sa * sa);
                g *= g_lightScale; li.radiance = {v[3] * g, v[4] * g, v[5] * g}; li.pNext = &dl;
            } else if (!strcmp(kind, "sphere") && k >= 8) {
                sl.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT; sl.position = {v[0], v[1], v[2]}; sl.radius = v[3]; sl.shaping_hasvalue = 0;
                sl.volumetricRadianceScale = 1; li.radiance = {v[4] * g_lightScale, v[5] * g_lightScale, v[6] * g_lightScale}; li.pNext = &sl;
                g_resLights.push_back({{v[0], v[1], v[2]}, v[3], {v[4] * g_lightScale, v[5] * g_lightScale, v[6] * g_lightScale}});
            } else if (!strcmp(kind, "chrlights") && k >= 2) {
                chrScale = v[0]; chrCount = k >= 3 ? (int)v[1] : 3; chrAngle = k >= 4 ? v[2] : 1.0f; n++; continue;
            } else { bad++; continue; }
            remixapi_LightHandle h = nullptr;
            remixapi_ErrorCode e = rx.CreateLight(&li, &h);
            if (e != REMIXAPI_ERROR_CODE_SUCCESS || !h) { Log("lights: CreateLight(%s) -> %d", kind, (int)e); bad++; continue; }
            handles.push_back(h); n++;
        }
        fclose(f);
        Log("lights: loaded %d from lights.ini (%d bad lines)", n, bad);
    }
    void Draw() { for (auto h : handles) rx.DrawLightInstance(h); for (auto h : chrHandles) rx.DrawLightInstance(h); if (sunHandle) rx.DrawLightInstance(sunHandle); }
};

// ------------------------------------------------------------------ pipe (live)
// ------------------------------------------------------------------ the game's 2D layer (see g_uiLayerHost)
struct UiLayer {
    IDirect3DDevice9Ex* dev = nullptr; IDirect3DTexture9* tex = nullptr; uint32_t tw = 0, th = 0;
    std::vector<uint8_t> px; uint32_t w = 0, h = 0; bool bgra = false, have = false, empty = true, dirty = false;
    uint64_t recs = 0, uploads = 0, draws = 0, bad = 0; int errs = 0;
    void Reset() { have = false; empty = true; dirty = false; }
    bool OnRec(const uint8_t* q, uint32_t n) {   // REC_UI payload
        if (n < 16) { bad++; return false; }
        uint32_t rw = U32(q + 4), rh = U32(q + 8), flags = U32(q + 12);
        recs++;
        if (flags & UI_EMPTY) { empty = true; have = true; return true; }
        if (flags & UI_SAME) return true;
        if (!rw || !rh || rw > 8192 || rh > 8192 || n != 16 + (uint64_t)rw * rh * 4) { bad++; return false; }
        w = rw; h = rh; bgra = (flags & UI_BGRA) != 0; px.assign(q + 16, q + n); have = true; empty = false; dirty = true;
        return true;
    }
    bool LoadFile(const char* path) {   // a hook dump: the REC_UI payload with the pixels always present
        FILE* f = fopen(path, "rb"); if (!f) return false;
        std::vector<uint8_t> b; uint8_t tmp[65536]; size_t k;
        while ((k = fread(tmp, 1, sizeof(tmp), f)) > 0) b.insert(b.end(), tmp, tmp + k);
        fclose(f);
        if (b.size() < 16) return false;
        uint32_t fl = U32(b.data() + 12) & UI_BGRA; memcpy(b.data() + 12, &fl, 4);
        return OnRec(b.data(), (uint32_t)b.size());
    }
    void Upload() {
        if (tex && (tw != w || th != h)) { tex->Release(); tex = nullptr; }
        if (!tex) {
            HRESULT hr = dev->CreateTexture(w, h, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr);
            Log("ui layer: texture %ux%u hr=%08lx", w, h, hr);
            if (FAILED(hr)) { tex = nullptr; errs++; return; }
            tw = w; th = h;
        }
        D3DLOCKED_RECT lr{};
        if (FAILED(tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD)) || !lr.pBits) { errs++; return; }
        static uint8_t key[256]; static float keyGamma = -1;
        if (keyGamma != g_uiAlphaGamma) { keyGamma = g_uiAlphaGamma; for (int i = 0; i < 256; i++) key[i] = (uint8_t)std::min(255.0f, 255.0f * powf(i / 255.0f, g_uiAlphaGamma) + 0.5f); }
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t* s = px.data() + (size_t)y * w * 4; uint8_t* d = (uint8_t*)lr.pBits + (size_t)y * lr.Pitch;
            for (uint32_t x = 0; x < w; x++, s += 4, d += 4) {
                uint8_t r = bgra ? s[2] : s[0], g = s[1], b = bgra ? s[0] : s[2], a = s[3];
                if (g_uiAlphaMode == 1) a = key[std::max(r, std::max(g, b))]; else if (g_uiAlphaMode == 2) a = 255;
                d[0] = b; d[1] = g; d[2] = r; d[3] = a;
            }
        }
        tex->UnlockRect(0); uploads++; dirty = false;
    }
    // A black game frame (no 3D pass, or fully faded out): the scene is not submitted, but what Remix then shows is a grey
    // of about 0.06, not black (12 Dec 2026: boot, between the logo and the credits, the game's window black and ours grey;
    // the same grey showed through every see-through part of the layer). An opaque black quad goes under the layer.
    IDirect3DTexture9* blackTex = nullptr; uint64_t blacks = 0;
    void Black(HWND hwnd) {
        if (!dev) return;
        if (!blackTex) {
            if (FAILED(dev->CreateTexture(4, 4, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &blackTex, nullptr))) { blackTex = nullptr; errs++; return; }
            D3DLOCKED_RECT lr{};
            if (SUCCEEDED(blackTex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD)) && lr.pBits) {
                for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) ((uint32_t*)((uint8_t*)lr.pBits + y * lr.Pitch))[x] = 0xFF000000u;
                blackTex->UnlockRect(0);
            }
        }
        Quad(hwnd, blackTex); blacks++;
    }
    void Draw(HWND hwnd) {   // once per Remix frame, after the instances, before Present
        if (!dev || !have || empty || px.empty()) return;
        if (dirty || !tex) Upload();
        if (!tex) return;
        Quad(hwnd, tex); draws++;
    }
    void Quad(HWND hwnd, IDirect3DTexture9* tex) {   // the texture over the whole window, premultiplied alpha
        RECT rc{}; GetClientRect(hwnd, &rc);
        float W = (float)std::max(1L, rc.right), H = (float)std::max(1L, rc.bottom);
        static const D3DMATRIX I = {{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}};
        dev->SetTransform(D3DTS_WORLD, &I); dev->SetTransform(D3DTS_VIEW, &I); dev->SetTransform(D3DTS_PROJECTION, &I);
        dev->SetVertexShader(nullptr); dev->SetPixelShader(nullptr); dev->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
        dev->SetRenderState(D3DRS_ZENABLE, FALSE); dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE); dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE); dev->SetRenderState(D3DRS_FOGENABLE, FALSE); dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE); dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE); dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE); dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE); dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);   // premultiplied
        dev->SetTexture(0, tex);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1); dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1); dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE); dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE); dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
        dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        const float ox = -1.0f / W, oy = 1.0f / H;   // D3D9 half-pixel offset
        struct V { float x, y, z, u, v; };
        const V q[6] = {{-1 + ox, 1 + oy, 0, 0, 0}, {1 + ox, 1 + oy, 0, 1, 0}, {-1 + ox, -1 + oy, 0, 0, 1},
                        {1 + ox, 1 + oy, 0, 1, 0}, {1 + ox, -1 + oy, 0, 1, 1}, {-1 + ox, -1 + oy, 0, 0, 1}};
        dev->BeginScene();
        if (FAILED(dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, q, sizeof(V)))) errs++;
        dev->EndScene();
        dev->SetTexture(0, nullptr);
    }
    // Distance fog: see FogFrom. One tiny triangle far below the scene, drawn through D3D9 with the fog state set.
    float fogLast[8] = {-1, -1, -1, -1, -1, -1, -1, -1}; int fogDraws = 0;
    void FogDraw(remixapi_Interface& rx, const remixapi_CameraInfoParameterizedEXT& c, const FogInfo& f, float skyNear) {
        if (!dev || !g_fog || !f.have) return;
        const float tL = powf(std::min(1.0f, f.limit), 1.0f / f.curve), zL = f.nearZ + tL * (f.farZ - f.nearZ);   // where the game's fog reaches its limit
        const float a = std::min(0.97f, std::max(0.01f, f.limit * g_fogStrength));                             // fog amount there
        const float zM = zL + g_fogMatch * (f.farZ - zL);   // Remix's fog keeps rising with distance, the game's stops at the limit: meet it part way to FogFar
        const float density = -logf(1.0f - a) / zM, start = f.nearZ, end = f.nearZ + (zM - f.nearZ) / a;
        // the fog colour is blended in before the lit shader's output curve (PS a879989d: min(x, .4) * 2.1 + clamp(x, .4, .58) * 1.08 - .47)
        float lin[3], m = 1e-6f; for (int i = 0; i < 3; i++) { float x = std::max(0.0f, f.color[i]) * (g_fogLook == 1 ? 0.5f + 0.5f * f.limit : 1.0f), t = std::min(x, 0.4f) * 2.1f + std::min(std::max(x, 0.4f), 0.58f) * 1.08f - 0.47f;
                                                                 lin[i] = powf(std::min(1.0f, std::max(0.0f, t)), 2.2f); m = std::max(m, lin[i]); }
        const float scale = m * (g_fogLook == 1 ? g_skyEmissive : g_skyBakeGain) * g_fogGain,   // look 2: the baked sky's gain, far things fade into the sky's own level
             maxD = (g_fogMaxDist > 0 && skyNear < 1e29f) ? floorf(g_fogMaxDist * skyNear / 4.0f) * 4.0f : 65504.0f;
        const float now[8] = {f.color[0], f.color[1], f.color[2], f.nearZ, f.farZ, f.curve, f.limit, maxD};
        if (memcmp(now, fogLast, sizeof(now)) != 0) {
            memcpy(fogLast, now, sizeof(now)); char v[64];
            if (rx.SetConfigVariable) { snprintf(v, sizeof(v), "%.6f", scale); rx.SetConfigVariable("rtx.fogColorScale", v);
                                        snprintf(v, sizeof(v), "%.1f", maxD); rx.SetConfigVariable("rtx.maxFogDistance", v); }
            Log("fog: game colour %.3f %.3f %.3f near %.0f far %.0f curve %.3f limit %.3f -> %s, %.0f%% at %.0f units (limit reached at %.0f; density %.5f, linear %.0f..%.0f), colour scale %.4f, none beyond %.0f",
                f.color[0], f.color[1], f.color[2], f.nearZ, f.farZ, f.curve, f.limit, g_fog == 1 ? "linear" : "exponential", a * 100, zM, zL, density, start, end, scale, maxD);
        }
        const float r[3] = {c.right.x, c.right.y, c.right.z}, u[3] = {c.up.x, c.up.y, c.up.z}, w[3] = {c.forward.x, c.forward.y, c.forward.z}, p[3] = {c.position.x, c.position.y, c.position.z};
        auto dot = [](const float* x, const float* y) { return x[0] * y[0] + x[1] * y[1] + x[2] * y[2]; };
        const D3DMATRIX V = {{{r[0], u[0], w[0], 0, r[1], u[1], w[1], 0, r[2], u[2], w[2], 0, -dot(p, r), -dot(p, u), -dot(p, w), 1}}};
        const float h = 1.0f / tanf(c.fovYInDegrees * 0.00872665f), n = c.nearPlane, fz = c.farPlane, Q = fz / (fz - n);
        const D3DMATRIX P = {{{h / c.aspect, 0, 0, 0, 0, h, 0, 0, 0, 0, Q, 1, 0, 0, -n * Q, 0}}};
        static const D3DMATRIX I = {{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}};
        auto fl = [](float x) { DWORD d; memcpy(&d, &x, 4); return d; };
        auto b8 = [](float x) { return (DWORD)std::min(255.0f, std::max(0.0f, x * 255.0f + 0.5f)); };
        dev->SetTransform(D3DTS_WORLD, &I); dev->SetTransform(D3DTS_VIEW, &V); dev->SetTransform(D3DTS_PROJECTION, &P);
        dev->SetVertexShader(nullptr); dev->SetPixelShader(nullptr); dev->SetFVF(D3DFVF_XYZ); dev->SetTexture(0, nullptr);
        dev->SetRenderState(D3DRS_ZENABLE, TRUE); dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE); dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE); dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE); dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE); dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE); dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        dev->SetRenderState(D3DRS_TEXTUREFACTOR, 0xFF000000);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1); dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TFACTOR);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1); dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TFACTOR);
        dev->SetRenderState(D3DRS_FOGENABLE, TRUE); dev->SetRenderState(D3DRS_FOGVERTEXMODE, D3DFOG_NONE);
        dev->SetRenderState(D3DRS_FOGTABLEMODE, g_fog == 1 ? D3DFOG_LINEAR : D3DFOG_EXP);
        dev->SetRenderState(D3DRS_FOGCOLOR, 0xFF000000 | (b8(lin[0] / m) << 16) | (b8(lin[1] / m) << 8) | b8(lin[2] / m));
        dev->SetRenderState(D3DRS_FOGSTART, fl(start)); dev->SetRenderState(D3DRS_FOGEND, fl(end)); dev->SetRenderState(D3DRS_FOGDENSITY, fl(density));
        struct FV { float x, y, z; };
        const FV t[3] = {{0.0f, -5010.0f, 0.0f}, {0.5f, -5010.0f, 0.0f}, {0.0f, -5010.0f, 0.5f}};   // beside the keeper triangle, out of sight
        dev->BeginScene();
        if (FAILED(dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, t, sizeof(FV)))) errs++;
        dev->EndScene();
        dev->SetRenderState(D3DRS_FOGENABLE, FALSE); dev->SetRenderState(D3DRS_ZENABLE, FALSE); dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetTransform(D3DTS_VIEW, &I); dev->SetTransform(D3DTS_PROJECTION, &I);
        fogDraws++;
    }
    void Release() { if (tex) { tex->Release(); tex = nullptr; } if (blackTex) { blackTex->Release(); blackTex = nullptr; } }
};

// live.conf (beside rtx.conf, optional): settings that can change while the game runs. The file is read again whenever it is
// saved, so a number can be tried without closing the game (code changes still need a restart: the host is one program).
//   rtx.<option> = <value>    a Remix option, as in rtx.conf
//   host.<name> = <number>    one of the host's own numbers from the table below (the ones read again every frame)
// The hook wrote a scene capture and asks for the picture of this moment (runs\shot.req holds the capture's name): the window's
// client area as runs\<name>-remix.bmp. PrintWindow with PW_RENDERFULLCONTENT reads the composed window, also behind other windows.
#pragma comment(lib, "gdi32.lib")
static void ShotRequest(HWND hwnd, const std::wstring& runDir) {
    const std::wstring rq = runDir + L"\\..\\runs\\shot.req";
    if (GetFileAttributesW(rq.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    char stem[128] = {}; if (FILE* f = _wfopen(rq.c_str(), L"r")) { if (!fgets(stem, sizeof(stem), f)) stem[0] = 0; fclose(f); }
    DeleteFileW(rq.c_str());
    for (char* c = stem; *c; c++) if (*c == '\r' || *c == '\n' || *c == '\\' || *c == '/' || *c == ':') { *c = 0; break; }
    if (!stem[0]) return;
    RECT rc{}; GetClientRect(hwnd, &rc); const int w = rc.right, h = rc.bottom; if (w <= 0 || h <= 0) return;
    HDC wdc = GetDC(hwnd); HDC mdc = CreateCompatibleDC(wdc);
    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(bi.bmiHeader); bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr; HBITMAP bm = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bm && bits) {
        HGDIOBJ old = SelectObject(mdc, bm);
        ok = PrintWindow(hwnd, mdc, 3) != 0;   // PW_CLIENTONLY | PW_RENDERFULLCONTENT
        GdiFlush(); SelectObject(mdc, old);
        if (ok) {
            const std::wstring out = runDir + L"\\..\\runs\\" + std::wstring(stem, stem + strlen(stem)) + L"-remix.bmp";
            BITMAPFILEHEADER fh{}; fh.bfType = 0x4D42; fh.bfOffBits = sizeof(fh) + sizeof(bi.bmiHeader); fh.bfSize = fh.bfOffBits + (DWORD)w * h * 4;
            if (FILE* f = _wfopen(out.c_str(), L"wb")) { fwrite(&fh, sizeof(fh), 1, f); fwrite(&bi.bmiHeader, sizeof(bi.bmiHeader), 1, f); fwrite(bits, 4, (size_t)w * h, f); fclose(f); }
            else ok = false;
        }
    }
    if (bm) DeleteObject(bm); DeleteDC(mdc); ReleaseDC(hwnd, wdc);
    Log("shot.req: the picture of %s, %dx%d: %s", stem, w, h, ok ? "saved" : "FAILED");
}
struct LiveConf {
    remixapi_Interface& rx; std::wstring path; double lastCheck = -10; FILETIME stamp{}; bool have = false;
    LiveConf(remixapi_Interface& r, std::wstring p) : rx(r), path(std::move(p)) {}
    static std::string Trim(const std::string& s) { size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n"); return a == std::string::npos ? std::string() : s.substr(a, b - a + 1); }
    void Set(const std::string& k, const std::string& v, int& n) {
        static const struct { const char* name; float* v; } tab[] = {
            {"beam-lights", &g_beamLights}, {"beam-cone", &g_beamCone}, {"beam-soft", &g_beamSoft}, {"beam-radius", &g_beamRadius}, {"beam-vol", &g_beamVol}, {"beam-keep-cones", &g_beamKeepCones}, {"beam-day", &g_beamDay}, {"sun-fit", &g_sunFit}, {"sun-fit-warm", &g_sunFitWarm}, {"sun-night", &g_sunNight}, {"sun-vol", &g_sunVol},
            {"fx-lights", &g_fxLights}, {"fx-light-cap", &g_fxLightCap}, {"fx-light-radius", &g_fxLightRadius}, {"fx-light-fade", &g_fxLightFade} };   // fx-lights from 0: only for effects made afterwards
        if (k.rfind("rtx.", 0) == 0) { if (rx.SetConfigVariable) { rx.SetConfigVariable(k.c_str(), v.c_str()); n++; } }
        else if (k.rfind("host.", 0) == 0) { for (auto& e : tab) if (k.substr(5) == e.name) { *e.v = (float)atof(v.c_str()); n++; } }
    }
    void Poll(double now) {
        if (now - lastCheck < 0.5) return;
        lastCheck = now;
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return;
        if (have && CompareFileTime(&a.ftLastWriteTime, &stamp) == 0) return;
        stamp = a.ftLastWriteTime; have = true;
        FILE* f = _wfopen(path.c_str(), L"rb"); if (!f) return;
        char line[512]; int n = 0;
        while (fgets(line, sizeof(line), f)) {
            std::string s(line); size_t h = s.find('#'); if (h != std::string::npos) s.erase(h);
            size_t eq = s.find('='); if (eq == std::string::npos) continue;
            std::string k = Trim(s.substr(0, eq)), v = Trim(s.substr(eq + 1)); if (!k.empty() && !v.empty()) Set(k, v, n);
        }
        fclose(f); Log("live.conf: %d settings applied", n);
    }
};
enum : uint32_t { REC_INT_CONNECTED = 0x10000, REC_INT_DISCONNECTED = 0x10001 };
struct Rec { uint32_t type; std::vector<uint8_t> data; };
struct PipeReader {
    std::mutex m; std::deque<Rec> q;
    std::atomic<uint64_t> bytes{0}; std::atomic<bool> ready{false};
    void Push(Rec&& r) { std::lock_guard<std::mutex> l(m); q.push_back(std::move(r)); }
    void Take(std::deque<Rec>& out) { std::lock_guard<std::mutex> l(m); out.swap(q); }
    static bool ReadAll(HANDLE h, void* p, size_t n) {
        uint8_t* b = (uint8_t*)p;
        while (n) { DWORD got = 0; if (!ReadFile(h, b, (DWORD)std::min<size_t>(n, 1u << 24), &got, nullptr) || !got) return false; b += got; n -= got; }
        return true;
    }
    void Run() {
        for (;;) {
            HANDLE h = CreateNamedPipeA(FFXRTX_PIPE, PIPE_ACCESS_INBOUND, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                        1, 0, 64u << 20, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) { Log("pipe: CreateNamedPipe failed (%lu)", GetLastError()); Sleep(1000); continue; }
            Log("pipe ready: %s (waiting for the game)", FFXRTX_PIPE); ready = true;
            BOOL ok = ConnectNamedPipe(h, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
            if (ok) {
                Push({REC_INT_CONNECTED, {}});
                for (;;) {
                    uint32_t hd[2];
                    if (!ReadAll(h, hd, 8)) break;
                    if (hd[1] > (1u << 30)) { Log("pipe: bad record size %u (type %u)", hd[1], hd[0]); break; }
                    Rec r; r.type = hd[0]; r.data.resize(hd[1]);
                    if (hd[1] && !ReadAll(h, r.data.data(), hd[1])) break;
                    bytes += 8 + hd[1];
                    Push(std::move(r));
                }
                Push({REC_INT_DISCONNECTED, {}});
            }
            DisconnectNamedPipe(h); CloseHandle(h);
        }
    }
};

// ------------------------------------------------------------------ window
static bool g_quit = false;
static BOOL WINAPI ConsoleCtrl(DWORD) { g_quit = true; return TRUE; }   // Ctrl+C / console close / taskkill: shut Remix down cleanly
static bool g_fullscreen = false, g_topmost = false, g_noActivate = false;   // --fullscreen: borderless over the whole primary monitor;
// --topmost; --noactivate: clicks never take the focus, so keys / pad keep going to the game behind (play from the Remix view)
// --play (windowed play): the Remix window is the picture, the game window sits hidden behind it and keeps the keyboard.
//   - activating the Remix window (click, Alt+Tab) hands the focus on to the game, so keys and pad reach it;
//   - the Remix window is topmost only while the game (or itself) is the foreground window: click any other window
//     (a terminal) and it drops behind that window like an ordinary one;
//   - Esc does not close it (Esc is the game's pause key); the title bar's X does.
static bool g_play = false, g_wantForward = false, g_moving = false, g_tuck = false;
static DWORD g_gamePid = 0; static HWND g_gameHwnd = nullptr;
static BOOL CALLBACK FindGameWnd(HWND h, LPARAM lp) {
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid != g_gamePid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
    RECT r{}; GetWindowRect(h, &r); RECT b{}; HWND* best = (HWND*)lp; if (*best) GetWindowRect(*best, &b);
    if (!*best || (r.right - r.left) * (r.bottom - r.top) > (b.right - b.left) * (b.bottom - b.top)) *best = h;
    return TRUE;
}
static void PlayTick(HWND host) {
    if (!g_play) return;
    static double last = 0; double now = Now(); if (now - last < 0.05) return; last = now;
    static int state = -1;
    if (g_gamePid && (!g_gameHwnd || !IsWindow(g_gameHwnd))) {
        g_gameHwnd = nullptr; EnumWindows(FindGameWnd, (LPARAM)&g_gameHwnd);
        if (g_gameHwnd) { g_tuck = true; g_wantForward = true; state = -1; Log("play: game window %p", (void*)g_gameHwnd); }
    }
    if (!g_gamePid) g_gameHwnd = nullptr;
    if (!g_gameHwnd) return;
    if (g_tuck && !g_moving) {   // the game window goes behind the picture
        RECT r{}; GetWindowRect(host, &r);
        SetWindowPos(g_gameHwnd, nullptr, r.left + 60, r.top + 60, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); g_tuck = false;
    }
    HWND fg = GetForegroundWindow();
    if (g_wantForward && !g_moving && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
        if (fg == host) { SetForegroundWindow(g_gameHwnd); fg = GetForegroundWindow(); }
        g_wantForward = false;
    }
    int top = fg == g_gameHwnd || fg == host;
    if (top != state) {
        state = top;
        if (top) SetWindowPos(host, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        else {
            SetWindowPos(host, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            if (fg) SetWindowPos(host, fg, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);   // just behind the window in use
        }
    }
}
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE || m == WM_DESTROY) { g_quit = true; return 0; }
    if (g_play) {
        if (m == WM_ACTIVATE && LOWORD(w) != WA_INACTIVE) g_wantForward = true;
        if (m == WM_ENTERSIZEMOVE) g_moving = true;
        if (m == WM_EXITSIZEMOVE) { g_moving = false; g_wantForward = true; g_tuck = true; }
    }
    if (m == WM_KEYDOWN && w == VK_ESCAPE && !g_play) { g_quit = true; return 0; }   // Esc closes (fullscreen has no title bar)
    if (m == WM_MOUSEACTIVATE && g_noActivate) return MA_NOACTIVATE;
    return DefWindowProcW(h, m, w, l);
}
static HWND MakeWindow(int w, int h) {
    WNDCLASSW wc{}; wc.lpfnWndProc = WndProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"ffxhost"; wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    if (g_fullscreen) {   // physical pixels (the process is per-monitor DPI aware): 3840 x 2160 on a 4K screen at 225 %
        MONITORINFO mi{sizeof(mi)}; GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
        const RECT& m = mi.rcMonitor;
        return CreateWindowExW((g_topmost ? WS_EX_TOPMOST : 0) | (g_noActivate ? WS_EX_NOACTIVATE : 0), L"ffxhost", L"FFX - RTX Remix (ffxhost)", WS_POPUP | WS_VISIBLE, m.left, m.top,
                               m.right - m.left, m.bottom - m.top, nullptr, nullptr, wc.hInstance, nullptr);
    }
    RECT r{0, 0, w, h}; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hw = CreateWindowW(L"ffxhost", L"FFX - RTX Remix (ffxhost)", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, r.right - r.left, r.bottom - r.top,
                            nullptr, nullptr, wc.hInstance, nullptr);
    return hw;
}
static void Pump() { MSG msg; while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); } }

// ------------------------------------------------------------------ main
static std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }
static std::string Narrow(const std::wstring& s) { std::string o; for (wchar_t c : s) o += (char)c; return o; }

// --look painted|relit|real: the whole bundle, so that each look is the same whatever the default is. real is the default
// since 13 Dec 2026 (painted from 12 Dec, relit before); options after --look override single values.
static void SetLook(const std::string& v) {
    ApplyLook(v == "painted"); const bool r = v == "real";
    g_fillDome = r ? 1.0f : 0.0f; g_sunAuto = r ? 1.2f : 0.0f; g_sunSat = r ? 0.75f : 1.0f; g_chrAmbient = r ? 0.06f : 0.1f; g_chrTex = r ? 1.15f : 1.6f;
    g_specular = r ? 2 : 0; g_lightsFile = r ? L"lights-real.ini" : L"lights.ini"; g_pbrDir = r ? L"..\\pbr\\dds-all" : L""; g_fxLights = r ? 2500.0f : 0.0f;
}

int main(int argc, char** argv) {
    QueryPerformanceFrequency(&g_qpf); QueryPerformanceCounter(&g_t0);
    DisableProcessWindowsGhosting();   // 11 Dec 2026: a click on the windowed picture got it marked Not Responding (white ghost window over it for good)
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::string capPath, runtime; double seconds = -1; int shotFrame = 0; bool live = false; int winW = 0, winH = 0;
    SetLook("real");   // the default look (see SetLook)
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        // Options handled ahead of the chain below (MSVC limits how deep an else-if chain may nest).
        if (a == "--chr-light" && i + 1 < argc) { g_chrLight = atoi(argv[++i]); continue; }
        if (a == "--chr-light-gain" && i + 1 < argc) { g_chrLightGain = (float)atof(argv[++i]); continue; }
        if (a == "--chr-light-gamma" && i + 1 < argc) { g_chrLightGamma = (float)atof(argv[++i]); continue; }
        if (a == "--lights-file" && i + 1 < argc) { std::string v = argv[++i]; g_lightsFile.assign(v.begin(), v.end()); continue; }
        if (a == "--pbr-dir" && i + 1 < argc) { std::string v = argv[++i]; g_pbrDir.assign(v.begin(), v.end()); while (!g_pbrDir.empty() && (g_pbrDir.back() == L'\\' || g_pbrDir.back() == L'/')) g_pbrDir.pop_back(); continue; }
        if (a == "--chr-hair-cull" && i + 1 < argc) { g_chrHairCull = atoi(argv[++i]); continue; }
        if (a == "--chr-cutout" && i + 1 < argc) { g_chrCutout = atoi(argv[++i]); continue; }
        if (a == "--chr-light-max" && i + 1 < argc) { g_chrLightMax = (float)atof(argv[++i]); continue; }
        if (a == "--look" && i + 1 < argc) { SetLook(argv[++i]); continue; }
        if (a == "--sun-auto" && i + 1 < argc) { g_sunAuto = (float)atof(argv[++i]); continue; }
        if (a == "--sun-fit" && i + 1 < argc) { g_sunFit = (float)atof(argv[++i]); continue; }
        if (a == "--sun-fit-warm" && i + 1 < argc) { g_sunFitWarm = (float)atof(argv[++i]); continue; }
        if (a == "--sun-night" && i + 1 < argc) { g_sunNight = (float)atof(argv[++i]); continue; }
        if (a == "--sun-angle" && i + 1 < argc) { g_sunAngle = (float)atof(argv[++i]); continue; }
        if (a == "--sun-min-elev" && i + 1 < argc) { g_sunMinElev = (float)atof(argv[++i]); continue; }
        if (a == "--sun-clear" && i + 1 < argc) { g_sunClear = (float)atof(argv[++i]); continue; }
        if (a == "--specular" && i + 1 < argc) { g_specular = atoi(argv[++i]); continue; }
        if (a == "--fx-unlit" && i + 1 < argc) { g_fxUnlit = atoi(argv[++i]); continue; }
        if (a == "--sun-vol" && i + 1 < argc) { g_sunVol = (float)atof(argv[++i]); continue; }
        if (a == "--sun-sat" && i + 1 < argc) { g_sunSat = (float)atof(argv[++i]); continue; }
        if (a == "--fill-dome" && i + 1 < argc) { g_fillDome = (float)atof(argv[++i]); continue; }
        if (a == "--fill-dome-test") { g_fillDomeTest = true; continue; }
        if (a == "--fx-lights" && i + 1 < argc) { g_fxLights = (float)atof(argv[++i]); continue; }
        if (a == "--beam-lights" && i + 1 < argc) { g_beamLights = (float)atof(argv[++i]); continue; }
        if (a == "--beam-cone" && i + 1 < argc) { g_beamCone = (float)atof(argv[++i]); continue; }
        if (a == "--beam-soft" && i + 1 < argc) { g_beamSoft = (float)atof(argv[++i]); continue; }
        if (a == "--beam-radius" && i + 1 < argc) { g_beamRadius = (float)atof(argv[++i]); continue; }
        if (a == "--beam-vol" && i + 1 < argc) { g_beamVol = (float)atof(argv[++i]); continue; }
        if (a == "--beam-keep-cones") { g_beamKeepCones = 1.0f; continue; }
        if (a == "--beam-day" && i + 1 < argc) { g_beamDay = (float)atof(argv[++i]); continue; }
        if (a == "--fx-bake-bg-night" && i + 1 < argc) { g_fxBakeBgNight = (float)atof(argv[++i]); continue; }
        if (a == "--fx-bake-night-tris" && i + 1 < argc) { g_fxBakeNightTris = atoi(argv[++i]); continue; }
        if (a == "--fx-bake-nudge" && i + 1 < argc) { g_fxBakeNudge = (float)atof(argv[++i]); continue; }
        if (a == "--water-ripple-below" && i + 1 < argc) { g_waterRippleBelow = (float)atof(argv[++i]); continue; }
        if (a == "--water-floor" && i + 1 < argc) { g_waterFloor = (float)atof(argv[++i]); continue; }
        if (a == "--water-hull" && i + 1 < argc) { g_waterHull = atoi(argv[++i]); continue; }
        if (a == "--fx-stack" && i + 1 < argc) { g_fxStack = atoi(argv[++i]); continue; }
        if (a == "--fx-stack-w" && i + 1 < argc) { g_fxStackW = atoi(argv[++i]); continue; }
        if (a == "--fx-stack-max-share" && i + 1 < argc) { g_fxStackMaxShare = (float)atof(argv[++i]); continue; }
        if (a == "--fx-bake-near-tris" && i + 1 < argc) { g_fxBakeNearTris = atoi(argv[++i]); continue; }
        if (a == "--bg-cutout" && i + 1 < argc) { g_bgCutout = atoi(argv[++i]); continue; }
        if (a == "--water-horizon" && i + 1 < argc) { g_waterHorizon = (float)atof(argv[++i]); continue; }
        if (a == "--water-hull-cover" && i + 1 < argc) { g_waterHullCover = (float)atof(argv[++i]); continue; }
        if (a == "--cam-turn" && i + 1 < argc) { sscanf(argv[++i], "%f,%f,%f", &g_camYaw, &g_camPitch, &g_camFov); continue; }
        if (a == "--conf" && i + 1 < argc) { g_confArgs.push_back(argv[++i]); continue; }
        if (a == "--no-fx-more") { g_fxMore = false; continue; }
        if (a == "--fx-prem-gain" && i + 1 < argc) { g_fxPremGain = (float)atof(argv[++i]); continue; }
        if (a == "--no-sky-blend-dome") { g_skyBlendDome = false; continue; }
        if (a == "--fx-light-radius" && i + 1 < argc) { g_fxLightRadius = (float)atof(argv[++i]); continue; }
        if (a == "--fx-light-dist" && i + 1 < argc) { g_fxLightMaxDist = (float)atof(argv[++i]); continue; }
        if (a == "--fx-light-area" && i + 1 < argc) { g_fxLightMaxArea = (float)atof(argv[++i]); continue; }
        if (a == "--fx-light-merge" && i + 1 < argc) { g_fxLightMerge = (float)atof(argv[++i]); continue; }
        if (a == "--fx-light-fade" && i + 1 < argc) { g_fxLightFade = (float)atof(argv[++i]); continue; }
        if (a == "--bg-dist" && i + 1 < argc) { g_bgMinDist = (float)atof(argv[++i]); continue; }
        if (a == "--indoor-ambient" && i + 1 < argc) { g_indoorAmbient = (float)atof(argv[++i]); continue; }
        if (a == "--vc-blend" && i + 1 < argc) { g_vcBlend = atoi(argv[++i]); continue; }
        if (a == "--sky-ground" && i + 1 < argc) { g_skyGround = atoi(argv[++i]) != 0; continue; }
        if (a == "--fx-glyph-gain" && i + 1 < argc) { g_fxGlyphGain = (float)atof(argv[++i]); continue; }
        if (a == "--fx-light-max" && i + 1 < argc) { g_fxLightMax = atoi(argv[++i]); continue; } if (a == "--fx-light-cap" && i + 1 < argc) { g_fxLightCap = (float)atof(argv[++i]); continue; }
        if (a == "--capture" && i + 1 < argc) capPath = argv[++i];
        else if (a == "--live") live = true;
        else if (a == "--window" && i + 1 < argc) sscanf(argv[++i], "%dx%d", &winW, &winH);   // e.g. 1920x1080
        else if (a == "--fullscreen") g_fullscreen = true;
        else if (a == "--topmost") g_topmost = true;
        else if (a == "--noactivate") g_noActivate = true;
        else if (a == "--play") g_play = true;
        else if (a == "--no-water") g_water = false;
        else if (a == "--water-color" && i + 3 < argc) { for (int j = 0; j < 3; j++) g_waterColor[j] = (float)atof(argv[++i]); }
        else if (a == "--water-dist" && i + 1 < argc) g_waterDist = (float)atof(argv[++i]);
        else if (a == "--water-ior" && i + 1 < argc) g_waterIor = (float)atof(argv[++i]);
        else if (a == "--water-flip" && i + 1 < argc) g_waterFlip = atoi(argv[++i]);
        else if (a == "--water-ripple" && i + 1 < argc) g_waterRipple = (float)atof(argv[++i]);
        else if (a == "--no-water-scroll") g_waterScroll = false;
        else if (a == "--fog" && i + 1 < argc) g_fog = atoi(argv[++i]);
        else if (a == "--fog-strength" && i + 1 < argc) g_fogStrength = (float)atof(argv[++i]);
        else if (a == "--fog-gain" && i + 1 < argc) g_fogGain = (float)atof(argv[++i]);
        else if (a == "--fog-max" && i + 1 < argc) g_fogMaxDist = (float)atof(argv[++i]);
        else if (a == "--seconds" && i + 1 < argc) seconds = atof(argv[++i]);
        else if (a == "--shot-frame" && i + 1 < argc) shotFrame = atoi(argv[++i]);
        else if (a == "--runtime" && i + 1 < argc) runtime = argv[++i];
        else if (a == "--no-vertex-color") g_vertexColor = false;
        else if (a == "--vc" && i + 1 < argc) { std::string m = argv[++i]; g_vcMode = m == "baked" ? 2 : m == "residual" ? 3 : m == "off" ? 0 : 1; if (!g_vcMode) g_vertexColor = false; }
        else if (a == "--vc-alpha2x") g_vcAlpha2x = true;
        else if (a == "--chr-albedo" && i + 1 < argc) g_chrAlbedo = (float)atof(argv[++i]);
        else if (a == "--chr-op" && i + 1 < argc) g_chrOp = atoi(argv[++i]);
        else if (a == "--hide-seq" && i + 1 < argc) { std::string v = argv[++i]; size_t q = 0; while (q < v.size()) { g_hideSeq.insert((uint32_t)atoi(v.c_str() + q)); q = v.find(',', q); if (q == std::string::npos) break; q++; } }
        else if (a == "--env-op" && i + 1 < argc) g_envOp = atoi(argv[++i]);
        else if (a == "--no-vc-lights") g_vcLights = false;
        else if (a == "--vc-lights") g_vcLights = true;
        else if (a == "--no-fx-bake") g_fxBake = false;
        else if (a == "--fx-bake-n" && i + 1 < argc) g_fxBakeN = atoi(argv[++i]);
        else if (a == "--fx-bake-texels" && i + 1 < argc) g_fxBakeTexels = atoi(argv[++i]);
        else if (a == "--fx-bake-notex") g_fxBakeTex = false;
        else if (a == "--fx-bake-bg" && i + 1 < argc) g_fxBakeBg = (float)atof(argv[++i]);
        else if (a == "--fx-bake-bg-near" && i + 1 < argc) g_fxBakeBgNear = (float)atof(argv[++i]);
        else if (a == "--fx-bake-bg-rgb" && i + 3 < argc) for (int k = 0; k < 3; k++) g_fxBakeBgRgb[k] = (float)atof(argv[++i]);
        else if (a == "--fx-bake-far" && i + 1 < argc) g_fxBakeFar = (float)atof(argv[++i]);
        else if (a == "--fx-bake-clip" && i + 1 < argc) g_fxBakeClip = (float)atof(argv[++i]);
        else if (a == "--fx-bake-sheet-tris" && i + 1 < argc) g_fxBakeSheetTris = atoi(argv[++i]);
        else if (a == "--fx-bake-far-tris" && i + 1 < argc) g_fxBakeFarTris = atoi(argv[++i]);
        else if (a == "--fx-bake-sheet-texels" && i + 1 < argc) g_fxBakeSheetTexels = std::max(1, atoi(argv[++i]));
        else if (a == "--fx-bake-tris" && i + 1 < argc) g_fxBakeTris = atoi(argv[++i]);
        else if (a == "--fx-bake-gain" && i + 1 < argc) g_fxBakeGain = (float)atof(argv[++i]);
        else if (a == "--fx-bake-gamma" && i + 1 < argc) g_fxBakeGamma = (float)atof(argv[++i]);
        else if (a == "--vc-light-units" && i + 1 < argc) g_vcLightUnits = (float)atof(argv[++i]);
        else if (a == "--vc-const" && i + 1 < argc) g_vcConst = (float)atof(argv[++i]);
        else if (a == "--env-ambient" && i + 1 < argc) g_envAmbient = (float)atof(argv[++i]);
        else if (a == "--roughness" && i + 1 < argc) g_roughness = (float)atof(argv[++i]);
        else if (a == "--tex-mips" && i + 1 < argc) g_texMips = std::max(1, atoi(argv[++i]));
        else if (a == "--chr-tex" && i + 1 < argc) g_chrTex = (float)atof(argv[++i]);
        else if (a == "--light-scale" && i + 1 < argc) g_lightScale = (float)atof(argv[++i]);
        else if (a == "--vc-gamma" && i + 1 < argc) g_vcGamma = (float)atof(argv[++i]);
        else if (a == "--vc-fit-lum") g_vcFitLum = true;
        else if (a == "--vc-fit-rgb") g_vcFitLum = false;
        else if (a == "--vc-dome" && i + 1 < argc) g_vcDome = (float)atof(argv[++i]);
        else if (a == "--vc-model" && i + 1 < argc) g_vcModel = (float)atof(argv[++i]);
        else if (a == "--vc-fit-lum") g_vcFitLum = true;
        else if (a == "--vc-fit" && i + 9 < argc) { float* d[3] = {g_vcFitL, g_vcFitA, g_vcFitK}; for (int j = 0; j < 9; j++) d[j / 3][j % 3] = (float)atof(argv[++i]); }
        else if (a == "--sky-camera") g_skyCamera = true;
        else if (a == "--no-sky-bake") g_skyBake = false;
        else if (a == "--no-sky-dome") g_skyDome = false;
        else if (a == "--sky-dome-gain" && i + 1 < argc) g_skyDomeGain = (float)atof(argv[++i]);
        else if (a == "--chr-ambient" && i + 1 < argc) g_chrAmbient = (float)atof(argv[++i]);
        else if (a == "--sky-bake-gain" && i + 1 < argc) g_skyBakeGain = (float)atof(argv[++i]);
        else if (a == "--sky-bake-w" && i + 1 < argc) g_skyBakeW = (uint32_t)atoi(argv[++i]);
        else if (a == "--sky-open" && i + 1 < argc) g_skyOpen = atoi(argv[++i]);
        else if (a == "--no-sky-dome1") g_skyDome1 = false;
        else if (a == "--sky-dome1-gain" && i + 1 < argc) g_skyDome1Gain = (float)atof(argv[++i]);
        else if (a == "--sky-emissive" && i + 1 < argc) g_skyEmissive = (float)atof(argv[++i]);
        else if (a == "--no-sky-layers") g_skyLayers = false;
        else if (a == "--sky-layers") g_skyLayers = true;
        else if (a == "--no-sky-layer-bake") g_skyLayerBake = false;
        else if (a == "--fx-bake-uv-stack") g_fxBakeScreen = false;
        else if (a == "--fx-bake-serial") g_fxBakePar = false;
        else if (a == "--fx-probe" && i + 1 < argc) { if (sscanf(argv[++i], "%d,%d,%f,%d", &g_fxProbeL, &g_fxProbeA, &g_fxProbeD, &g_fxProbeFlip) < 1) g_fxProbeL = -1; }
        else if (a == "--fx-probe-cols" && i + 1 < argc) { unsigned x[3] = {0, 0, 0}; sscanf(argv[++i], "%x,%x,%x", &x[0], &x[1], &x[2]); for (int k = 0; k < 3; k++) g_fxProbeCol[k] = x[k] | 0x1000000u; }
        else if (a == "--no-fx-hue-lum") g_fxHueLum = false;
        else if (a == "--fx-mask-linear") g_fxMaskLinear = true;
        else if (a == "--fx-mask-one-mip") g_fxMaskOneMip = true;
        else if (a == "--fx-bake-alpha-max" && i + 1 < argc) g_fxBakeAlphaMax = (float)atof(argv[++i]);
        else if (a == "--fx-category" && i + 1 < argc) g_fxCategory = (uint32_t)strtoul(argv[++i], nullptr, 0);
        else if (a == "--fx-bake-debug" && i + 1 < argc) g_fxBakeDebug = (uint32_t)atoi(argv[++i]);
        else if (a == "--sky-layer-bake") g_skyLayerBake = true;
        else if (a == "--no-effects") g_effects = false;
        else if (a == "--cull" && i + 1 < argc) g_cull = atoi(argv[++i]);
        else if (a == "--cull-flip") g_cullFlip = true;
        else if (a == "--fx-clamp") g_fxHue = false;
        else if (a == "--no-fx-tint") g_fxTint = false;
        else if (a == "--fx-debug-color" && i + 3 < argc) for (int j = 0; j < 3; j++) g_fxDebugColor[j] = (float)atof(argv[++i]);
        else if (a == "--glow-sheets") g_glowSheets = true;
        else if (a == "--no-glow-sheets") g_glowSheets = false;
        else if (a == "--no-fog-banks") g_fogBanks = false;
        else if (a == "--no-sky-fog") g_skyFog = false;
        else if (a == "--sky-fog") g_skyFog = true;
        else if (a == "--fog-look" && i + 1 < argc) g_fogLook = atoi(argv[++i]);
        else if (a == "--sky-fog-reach" && i + 1 < argc) g_skyFogReach = (float)atof(argv[++i]);
        else if (a == "--sky-fog-height" && i + 1 < argc) g_skyFogHeight = (float)atof(argv[++i]);
        else if (a == "--fog-match" && i + 1 < argc) g_fogMatch = (float)atof(argv[++i]);
        else if (a == "--fog-bank-gain" && i + 1 < argc) g_fogBankGain = (float)atof(argv[++i]);
        else if (a == "--fx-bg" && i + 1 < argc) g_fxBg = (float)atof(argv[++i]);
        else if (a == "--no-ui") g_ui = false;
        else if (a == "--lights-always") g_lightsAlways = true;
        else if (a == "--no-keeper") g_keeper = false;
        else if (a == "--no-ui-layer") g_uiLayerHost = false;
        else if (a == "--no-black-under") g_blackUnder = false;
        else if (a == "--ui-alpha" && i + 1 < argc) g_uiAlphaMode = atoi(argv[++i]);
        else if (a == "--ui-alpha-gamma" && i + 1 < argc) g_uiAlphaGamma = (float)atof(argv[++i]);
        else if (a == "--test-ui" && i + 1 < argc) g_testUi = argv[++i];
        else if (a == "--test-black" && i + 1 < argc) sscanf(argv[++i], "%d,%d,%d", &g_testBlackP, &g_testBlackN, &g_testBlackNoCam);
        else if (a == "--test-churn" && i + 1 < argc) g_testChurn = atoi(argv[++i]);
        else if (a == "--ui-kinds" && i + 1 < argc) g_uiKinds = atoi(argv[++i]);
        else if (a == "--ui-distance" && i + 1 < argc) g_uiDistance = (float)atof(argv[++i]);
        else if (a == "--ui-intensity" && i + 1 < argc) g_uiIntensity = (float)atof(argv[++i]);
        else if (a == "--ui-mode" && i + 1 < argc) g_uiMode = atoi(argv[++i]);
        else if (a == "--fx-intensity" && i + 1 < argc) g_fxIntensity = (float)atof(argv[++i]);
        else if (a == "--fx-mode" && i + 1 < argc) g_fxMode = atoi(argv[++i]);
        else if (a == "--fx-albedo" && i + 1 < argc) g_fxAlbedo = (float)atof(argv[++i]);
        else if (a == "--fx-alpha1x") g_fxAlpha2x = false;
        else if (a == "--fx-alpha-gamma" && i + 1 < argc) g_fxAlphaGamma = (float)atof(argv[++i]);
    }
    if (seconds < 0) seconds = live ? 0 : 40;   // 0 = until the window is closed
    SetConsoleCtrlHandler(ConsoleCtrl, TRUE);
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring runDir = exe; runDir = runDir.substr(0, runDir.find_last_of(L'\\'));
    SetCurrentDirectoryW(runDir.c_str());
    g_log = _wfopen((runDir + (live ? L"\\ffxhost-live.log" : L"\\ffxhost.log")).c_str(), L"w");
    if (runtime.empty()) runtime = Narrow(runDir) + "\\..\\remix\\runtime-1.6.1";
    Log("ffxhost: run dir %s, runtime %s, mode %s, seconds %.0f, shot frame %d", Narrow(runDir).c_str(), runtime.c_str(),
        live ? "live" : capPath.c_str(), seconds, shotFrame);

    Scene sc; sc.live = live;
    std::vector<Draw> capDraws;
    PipeReader pipe;
    if (live) {
        std::thread([&pipe] { pipe.Run(); }).detach();   // the pipe exists before Remix starts: the game can connect right away
        while (!pipe.ready) Sleep(5);
    } else {
        if (capPath.empty() || !LoadCapture(capPath.c_str(), sc, capDraws)) { Log("cannot load capture '%s'", capPath.c_str()); return 1; }
        Log("capture frame %u %ux%u: %zu draws, %zu shaders, %zu layouts, %zu buffers, %zu textures", sc.frame, sc.bbw, sc.bbh, capDraws.size(),
            sc.shaders.size(), sc.layouts.size(), sc.bufs.size(), sc.texs.size());
    }

    // environment for the runtime, before it loads
    SetEnvironmentVariableW(L"DXVK_TEXTURES_NEVER_DOWNGRADE", L"True");
    if (shotFrame > 0) SetEnvironmentVariableW(L"DXVK_DUMP_SCREENSHOT_FRAME", std::to_wstring(shotFrame).c_str());

    HWND hwnd = MakeWindow(winW > 0 ? winW : sc.bbw, winH > 0 ? winH : sc.bbh);
    Pump();

    remixapi_Interface rx{}; remixapi_HMODULE rdll = nullptr;
    {   // the shim (d3d9.dll) loads d3d9_x64.dll with a plain LoadLibrary: its dependencies must be findable
        wchar_t full[MAX_PATH]; GetFullPathNameW(Widen(runtime).c_str(), MAX_PATH, full, nullptr); runtime = Narrow(full);
        SetDllDirectoryW(full);
    }
    std::wstring dllPath = Widen(runtime) + L"\\d3d9.dll";
    remixapi_ErrorCode st = remixapi_lib_loadRemixDllAndInitialize(dllPath.c_str(), &rx, &rdll);
    Log("remixapi_lib_loadRemixDllAndInitialize -> %d", (int)st);
    if (st != REMIXAPI_ERROR_CODE_SUCCESS) return 2;
    remixapi_StartupInfo si{}; si.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO; si.hwnd = hwnd; si.disableSrgbConversionForOutput = 0;
    si.forceNoVkSwapchain = 0; si.editorModeEnabled = 0; si.combineGuiInFinalColor = 1;
    UiLayer uiLayer;
    if (g_uiLayerHost && rx.dxvk_RegisterD3D9Device) {
        // As remixapi_Startup, but the D3D9 object comes from the runtime's ordinary Direct3DCreate9Ex, like a game's:
        // remixapi_dxvk_CreateD3D9 turns draw call conversion off, and then D3D9 draws are rasterized BEFORE Remix puts
        // the path-traced image into the backbuffer (at Present), which overwrites them. With conversion on, the layer's
        // orthographic quad counts as UI: Remix injects the path-traced image at that draw and rasterizes it on top.
        typedef HRESULT(WINAPI* PFN_Create9Ex)(UINT, IDirect3D9Ex**);
        HMODULE rt = GetModuleHandleW(L"d3d9_x64.dll"); if (!rt) rt = (HMODULE)rdll;
        PFN_Create9Ex create = rt ? (PFN_Create9Ex)GetProcAddress(rt, "Direct3DCreate9Ex") : nullptr;
        IDirect3D9Ex* d3d9 = nullptr;
        HRESULT hc = create ? create(D3D_SDK_VERSION, &d3d9) : E_FAIL;
        Log("Direct3DCreate9Ex (%s) -> %08lx", rt == (HMODULE)rdll ? "d3d9.dll" : "d3d9_x64.dll", hc);
        if (FAILED(hc) || !d3d9) return 3;
        RECT rc{}; GetClientRect(hwnd, &rc);
        D3DPRESENT_PARAMETERS pp{};
        pp.BackBufferWidth = (UINT)std::max(0L, rc.right); pp.BackBufferHeight = (UINT)std::max(0L, rc.bottom); pp.BackBufferFormat = D3DFMT_UNKNOWN;
        pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = hwnd; pp.Windowed = TRUE;
        HRESULT hr = d3d9->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, nullptr, &uiLayer.dev);
        Log("CreateDeviceEx %ux%u -> %08lx", pp.BackBufferWidth, pp.BackBufferHeight, hr);
        if (FAILED(hr) || !uiLayer.dev) return 3;
        st = rx.dxvk_RegisterD3D9Device(uiLayer.dev);
        Log("dxvk_RegisterD3D9Device -> %d", (int)st);
    } else {
        st = rx.Startup(&si);
        Log("Startup -> %d", (int)st);
    }
    if (st != REMIXAPI_ERROR_CODE_SUCCESS) return 3;
    if (!g_testUi.empty()) Log("test-ui %s: %s", g_testUi.c_str(), uiLayer.LoadFile(g_testUi.c_str()) ? "loaded" : "FAILED");

    Renderer rd(rx, sc, runDir);
    if (g_specular && rx.SetConfigVariable) {   // 1: all specular; 2: reflections only (no direct highlight of the lights: a low sun glares white off flat ground, 12 Dec 2026)
        if (g_specular == 1) rx.SetConfigVariable("rtx.compositePrimaryDirectSpecular", "True");
        rx.SetConfigVariable("rtx.compositePrimaryIndirectSpecular", "True"); rx.SetConfigVariable("rtx.compositeSecondaryCombinedSpecular", "True");
    }
    LiveConf liveConf(rx, runDir + L"\\live.conf");
    { int nc = 0; for (const std::string& kv : g_confArgs) { size_t eq = kv.find('='); if (eq != std::string::npos) liveConf.Set(LiveConf::Trim(kv.substr(0, eq)), LiveConf::Trim(kv.substr(eq + 1)), nc); } if (!g_confArgs.empty()) Log("--conf: %d of %zu settings applied", nc, g_confArgs.size()); }
    liveConf.Poll(Now());
    Lights lights(rx, g_lightsFile.size() > 1 && g_lightsFile[1] == L':' ? g_lightsFile : runDir + L"\\" + g_lightsFile);
    lights.Poll(Now());   // before the first BuildFrame: the residual uses the sphere lights
    Fade fade(rx, runDir + L"\\rtx.conf");
    {   // emissive gains are defined at exposure bias -1.4 (the game's display brightness of sky, effects, overlay); keep them there
        float k = exp2f(-1.4f - fade.base);   // when rtx.conf moves the exposure (lit surfaces follow it, emission must not)
        g_fxBakeGain *= k; g_skyBakeGain *= k; g_skyEmissive *= k; g_fxIntensity *= k; g_uiIntensity *= k;
        Log("exposure bias %.2f: emissive gains x %.3f (defined at -1.4)", fade.base, k);
    }
    float readyFadeK = 1, readyFadeC[3] = {};
    remixapi_PresentInfo pi{}; pi.sType = REMIXAPI_STRUCT_TYPE_PRESENT_INFO;
    int errs = 0, frame = 0;
    double tStart = Now();

    if (!live) {
        rd.BuildFrame(capDraws);
        Log("meshes: %zu instances (%d static, %d skinned, %d skipped), skinned triangles %zu; materials %d (%d failed), dds %d (%d failed)",
            rd.insts.size(), rd.lastStatic, rd.lastSkinned, rd.lastSkip, rd.lastTris, rd.nMat, rd.nMatFail, rd.nDds, rd.nDdsFail);
        Log("sky instances %d, alpha-tested %d; world bounds without sky: (%.1f %.1f %.1f) .. (%.1f %.1f %.1f)", rd.lastSky, rd.lastAlpha,
            rd.bmin[0], rd.bmin[1], rd.bmin[2], rd.bmax[0], rd.bmax[1], rd.bmax[2]);
        for (auto& r : rd.skipReasons) Log("   skipped: %s x%d", r.first.c_str(), r.second);
        const auto& c = rd.cam;
        if (rd.haveCam) Log("camera: pos (%.2f %.2f %.2f) fwd (%.3f %.3f %.3f) up (%.3f %.3f %.3f) fovY %.1f aspect %.3f near %.2f far %.0f",
                            c.position.x, c.position.y, c.position.z, c.forward.x, c.forward.y, c.forward.z, c.up.x, c.up.y, c.up.z, c.fovYInDegrees, c.aspect, c.nearPlane, c.farPlane);
        while (!g_quit && (seconds <= 0 || Now() - tStart < seconds)) {
            Pump(); PlayTick(hwnd);
            int ph = g_testBlackP > 0 ? frame % g_testBlackP - (g_testBlackP - g_testBlackN) : -1;   // >= 0: index within the black stretch
            bool tBlack = ph >= 0, tNoCam = tBlack && ph < g_testBlackNoCam;
            if (tBlack && ph == 0) Log("test-black: frame %d, %d camera-only frames (%d without a camera), keeper %d", frame, g_testBlackN, g_testBlackNoCam, (int)g_keeper);
            if (g_testChurn > 0) {   // live-like mesh lifetimes
                static bool wasBlack = false; static const std::vector<Draw> noDraws;
                if (tBlack && !wasBlack) { rd.BuildFrame(noDraws); rd.OverlayCamera(); }   // the game frame without a scene
                else if (!tBlack && (wasBlack || frame % g_testChurn == 0)) rd.BuildFrame(capDraws);
                wasBlack = tBlack;
            }
            liveConf.Poll(Now()); lights.Poll(Now()); lights.UpdateChr(rd.haveChr ? rd.chrSet : nullptr); lights.UpdateSun(); if (!rd.uiOnly && !tBlack) lights.Draw();
            if (!tNoCam) errs += rd.Submit(tBlack);
            if (!tNoCam && !tBlack && rd.haveCam && !rd.placeholder && !rd.uiOnly) uiLayer.FogDraw(rx, rd.cam, rd.fog, rd.skyNear);
            if (!tNoCam) uiLayer.Draw(hwnd);
            remixapi_ErrorCode e = rx.Present(&pi);
            if (g_testChurn > 0) rd.AfterPresent();
            if (e != REMIXAPI_ERROR_CODE_SUCCESS) { errs++; if (errs < 5) Log("Present -> %d", (int)e); }
            frame++;
            if (frame == 1 || frame % 600 == 0) Log("frame %d (%.1f s), errors %d", frame, Now() - tStart, errs);
        }
    } else {
        std::deque<Rec> recs, backlog;
        std::vector<Draw> pending, ready;
        bool haveReady = false, connected = false;
        uint32_t gameFrame = 0;
        uint64_t framesIn = 0, framesShown = 0, framesDropped = 0, badRecs = 0;
        double lastStat = Now(), buildMs = 0;
        while (!g_quit && (seconds <= 0 || Now() - tStart < seconds)) {
            Pump(); PlayTick(hwnd);
            // Apply records only up to the newest complete frame, then build it: records after its FRAME_END belong to
            // the next frame (the cloth ring is rewritten at the same offsets every frame).
            pipe.Take(recs);
            for (Rec& r : recs) backlog.push_back(std::move(r));
            recs.clear();
            size_t cut = 0;
            for (size_t i = 0; i < backlog.size(); i++)
                if (backlog[i].type == REC_FRAME_END || backlog[i].type == REC_INT_DISCONNECTED || backlog[i].type == REC_INT_CONNECTED) cut = i + 1;
            for (size_t i = 0; i < cut; i++) { recs.push_back(std::move(backlog.front())); backlog.pop_front(); }
            for (Rec& r : recs) {
                switch (r.type) {
                case REC_INT_CONNECTED: Log("game connected"); connected = true; break;
                case REC_INT_DISCONNECTED:
                    Log("game disconnected after %llu frames: resetting", framesIn); connected = false; g_gamePid = 0;
                    rd.Reset(); sc.Clear(); pending.clear(); ready.clear(); haveReady = false; fade.Restore(); g_uiFromGame = false; uiLayer.Reset(); break;
                case REC_HELLO:
                    if (r.data.size() >= 8) {
                        g_uiFromGame = U32(r.data.data()) >= 4 && uiLayer.dev;
                        g_gamePid = U32(r.data.data() + 4);
                        if (r.data.size() >= 16 && U32(r.data.data() + 8) && U32(r.data.data() + 12)) { sc.bbw = U32(r.data.data() + 8); sc.bbh = U32(r.data.data() + 12); }
                        else { sc.bbw = 1280; sc.bbh = 720; }   // an older hook: the game's default window
                        Log("hello: the game's picture is %ux%u", sc.bbw, sc.bbh);
                        Log("hello: stream version %u, game pid %u; 2D layer from the game: %s", U32(r.data.data()), U32(r.data.data() + 4), g_uiFromGame ? "yes" : "no");
                    }
                    break;
                case REC_UI: if (g_uiFromGame) uiLayer.OnRec(r.data.data(), (uint32_t)r.data.size()); break;
                case REC_DRAW: { Draw d; if (Scene::ParseDraw(r.data.data(), (uint32_t)r.data.size(), d)) pending.push_back(std::move(d)); else badRecs++; break; }
                case REC_FRAME_END:
                    if (haveReady) framesDropped++;
                    ready.swap(pending); pending.clear(); haveReady = true; framesIn++;
                    if (r.data.size() >= 4) gameFrame = U32(r.data.data());
                    readyFadeK = 1; readyFadeC[0] = readyFadeC[1] = readyFadeC[2] = 0;
                    if (r.data.size() >= 24) { memcpy(&readyFadeK, r.data.data() + 8, 4); memcpy(readyFadeC, r.data.data() + 12, 12); }
                    rd.bgHook = r.data.size() >= 28 ? (int)(U32(r.data.data() + 24) & 1) : -1;   // for the frame built next (ready)
                    break;
                default: if (!sc.Apply(r.type, r.data.data(), (uint32_t)r.data.size())) badRecs++; break;
                }
            }
            recs.clear();
            if (haveReady) {
                double t0 = Now();
                rd.BuildFrame(ready);
                if (g_uiFromGame && !rd.haveCam) rd.OverlayCamera();   // a 2D-only game frame: black scene under the layer
                buildMs = (Now() - t0) * 1000.0;
                fade.Apply(rd.placeholder ? 0.0f : readyFadeK, readyFadeC, gameFrame);
                haveReady = false; framesShown++;
            }
            bool black = fade.Black();   // fully faded out: exposure alone leaves a faint image
            liveConf.Poll(Now()); lights.Poll(Now()); lights.UpdateChr(rd.haveChr ? rd.chrSet : nullptr); lights.UpdateSun(); if (g_lightsAlways || (!black && !rd.uiOnly)) lights.Draw();   // scene lights only with a 3D pass
            errs += rd.Submit(black);
            if (!black && rd.haveCam && !rd.placeholder && !rd.uiOnly) uiLayer.FogDraw(rx, rd.cam, rd.fog, rd.skyNear);
            if (black && g_blackUnder && rd.haveCam) uiLayer.Black(hwnd);
            if (g_uiFromGame && rd.haveCam) uiLayer.Draw(hwnd);
            remixapi_ErrorCode e = rx.Present(&pi);
            if (e != REMIXAPI_ERROR_CODE_SUCCESS) { errs++; if (errs < 5) Log("Present -> %d", (int)e); }
            rd.AfterPresent();
            { static double lastShotPoll = 0; if (Now() - lastShotPoll >= 0.25) { lastShotPoll = Now(); ShotRequest(hwnd, runDir); } }
            frame++;
            if (Now() - lastStat >= 5.0) {
                lastStat = Now();
                std::string skips; for (auto& s : rd.skipReasons) { skips += s.first + " x" + std::to_string(s.second) + ", "; }
                Log("live: %s game frame %u; in %llu shown %llu dropped %llu; remix frames %d; last: %zu inst (%d static, %d skinned, %d sky, %d fx, %d skipped) build %.1f ms (fx bake %.1f ms, %zu verts); "
                    "cache %zu meshes, %zu materials, %d dds; pipe %llu MB (bufs %llu MB, tex %llu MB, patches %llu / %llu KB); bad %llu; errors %d; ui layer: %llu recs, %llu uploads, %llu draws, %llu bad, %d errors; skips: %s",
                    connected ? "connected" : "waiting", gameFrame, framesIn, framesShown, framesDropped, frame, rd.insts.size(), rd.lastStatic, rd.lastSkinned, rd.lastSky, rd.lastFx,
                    rd.lastSkip, buildMs, rd.bakeMs, rd.bakeVerts, rd.cache.size(), rd.mats.size(), rd.nDds, pipe.bytes.load() >> 20, sc.bufBytes >> 20, sc.texBytes >> 20, sc.patches,
                    sc.patchBytes >> 10, badRecs, errs, uiLayer.recs, uiLayer.uploads, uiLayer.draws, uiLayer.bad, uiLayer.errs, skips.c_str());
            }
        }
    }
    Log("done: %d frames in %.1f s, %d errors; shutting down", frame, Now() - tStart, errs);
    lights.Clear();
    fade.Restore();
    uiLayer.Release();
    rx.Shutdown();
    Log("shutdown complete");
    if (g_log) fclose(g_log);
    ExitProcess(0);
}
