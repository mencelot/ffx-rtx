# The look: how the host turns the game's frame into a path-traced one

What the host does with each part of the picture, why, and what was tried and dropped. The facts about the game
are in [ffx-engine.md](ffx-engine.md); the runtime's behaviour is in [remix-behaviour.md](remix-behaviour.md).

The aim is not a pixel copy of the original. The game's picture is the sanity check; the result should look like
the game with real light.

## Three looks

`--look` selects a bundle of host settings.

| Look | Scenery | Characters | Lights | State |
|---|---|---|---|---|
| `painted` | Emits texture times the painted vertex colour | The game's character formula evaluated per vertex, inside the material | Sky as a dome light adds to it | The reference (the default on 12 December). Matches the game closely; has no cast shadows, because an emitter cannot be in shadow |
| `relit` | Painted light divided out of the albedo by a fitted model | Lit by scene lights | `lights.ini` | The first approach. Kept for comparison |
| `real` | Albedo with PBR maps | Lit by sun and sky, with a weak fill from the game's character lights | Sky dome light, a sun, a fill dome indoors, effect lights | Host default since 13 December. The direction of the project: real lights on real materials |

`--look real` sets: a sun from the sky (`--sun-auto 1.2 --sun-sat 0.75`), `--fill-dome 1`, `--chr-ambient 0.06`,
`--chr-tex 1.15`, `--specular 2`, `--fx-lights 2500`, `lights-real.ini`, and `--pbr-dir ..\pbr\dds-all` (see
[materials.md](materials.md); without that folder the look runs with albedo only). Each look sets all of these, so
`--look painted` gives the painted look whatever the default; options after `--look` override single values.

Why the direction moved from painted to real: the painted look reproduces the game almost exactly, which shows
that the translation is right, but it adds little that path tracing is for. Shadows, contact and reflections need
real lights on surfaces that respond to light. The painted look stays as the reference.

## Scenery

- Opaque scenery is sent single sided where the game culls, with triangles rewound so that the side the game
  shows is Remix's front (`--cull 1`). Without this, cameras placed behind walls see the wall.
- World matrices carry a scale of 10; it is baked into cached meshes.
- `relit` un-bakes the painted light: `albedo * min(1, 2 * COLOR0 / fit(n))`, where `fit` is ambient plus one
  directional light fitted to the map's vertex colours (`tools/bakedlight.py`). It keeps occlusion and hue. Its
  weakness: the fit explains little of the painting, and the division clips most vertices to 1.
- `painted` shows the painting whole as emission (`--env-ambient`, `--vc-gamma`).
- Specular is off in `rtx.conf` for the painted and relit looks (see "the specular floor" in remix-behaviour.md).
  The real look turns reflections back on without the direct highlight.
- Blended scenery takes only the hue of its vertex colour in the real look. `--vc-blend 1` gives it the residual
  as opaque scenery has: the painted shade sheets along the Besaid beach cliffs (vertex alpha about 0.5, dark
  vertex colour) then darken the sand instead of laying a pale grey film over it. Beach means change by 1 to 2.
  On by default (chosen on 13 December).
- A draw wider than the sky size whose dome bake lies wholly below the horizon is ground, drawn as scenery
  (`--sky-ground`, on).

## Characters

- Skinned on the CPU from the bone palette; cloth follows the vertex shader's blend.
- `painted`: the game's light formula per vertex, from the draw's own constants (`--chr-light 1`), with a curve and
  gain fitted on the intro close-ups.
- Character draws that are alpha tested (hair cards) go single sided and are sent as an opaque cut-out at the
  game's threshold. Double sided hair shows the unlit backs of the cards: dark hair with light rectangles.
- Sending the game's three character lights as scene lights lights the scenery too, from the wrong side and far
  too strongly once nothing blocks them. In the real look they are a faint fill only (`chrlights 0.01`).
- Open: bright cloth is 10 to 20 percent over the game in the painted look; face shader variants with layered
  textures show only their first layer.

## Sky

- The sky is baked on the CPU into a latitude-longitude image and given to Remix as a **dome light**
  (`BakeSkyDome`). The game's formula is applied per texel with the vertex colour gradient, and blended cloud or
  haze layers are composited in.
- An emissive shell mesh was the first approach. It blocks every distant light and the dome light, so far scenery
  stayed dark whatever the lights were set to.
- A sky can arrive in parts that the game culls when out of view. The dome is built from every part seen in the
  scene, rebuilt when a new part appears, and kept on frames that draw none. Treating a part as an ordinary wall
  makes the light switch off and on as the player walks.
- A scene change (a frame of static draws of which none was in the previous such frame) drops the collected parts.
- An alpha-blended dome is the scene's sky when no opaque one exists. It has its own cache entry, because some
  scenes draw an opaque dome only for the first seconds after a load.
- A closed opaque shell around the camera is taken as sky even below sky size. A sky-sized disc that lies wholly
  below the horizon is ground.
- A scene with more than a few instances and no sky at all (indoors) gets an even fill dome (`--fill-dome`), at
  the painted light's average level. Without it such a scene is black in the real look.

## Sun

- **From the sky** (`--sun-auto`): spherical harmonics of the dome bake give the side most of the sky's light
  comes from. A distant light from there adds a multiple of what the sky alone puts on a surface facing it, in the
  sky's colour on that side. It needs a real sideways share: a sky that is only brighter towards the horizon all
  round has no sun in it.
- **From the painted light** (`--sun-fit`): a daytime sky without a bright side still gets a sun. Its direction is
  a least-squares fit of the static scenery's vertex colour brightness against the surface normal, once per scene,
  with the elevation kept between 30 and 80 degrees. Its colour is a warm yellow-white, not the sky's:
  `--sun-fit-warm` goes from white (0) through 1.00 0.96 0.88 (1) to the default 1.00 0.90 0.70 (2.5), which was
  chosen from pictures of the beach and the underwater battle. Strength and colour can be changed live
  (`host.sun-fit`, `host.sun-fit-warm`).
- **Night gets no sun.** Night is a dome whose upper half has a mean linear level under `--sun-night` (0.04).
- The sun takes no part in the volumetric light (`--sun-vol 0`), or it lays a veil over any scene with haze on.
- Strength is chosen by picture; under the fixed exposure the response is strongly compressed.

## Water

- A translucent Remix material with the game's ripple normal maps converted to octahedral encoding, and the
  shader's UV scroll applied per frame. Recognised by its texture bindings, since water shaders come in variants.
- A water sheet that is not recognised arrives as an ordinary mesh with its base texture: a flat coloured sheet,
  or, when it is sky sized, a glowing floor.
- It is deliberately darker than the game's. Open: only one of the game's moving layers is animated.
- **Seen from below** the surface mirrors the sea bed (total internal reflection outside a cone of about 49 degrees
  from straight up); the runtime does this by itself. At the game's ripple strength the mirror broke into a grey
  rippled ceiling, because the ripple map is fine and the view grazes the surface. While the camera is under a flat
  water sheet and inside its outline, the ripples are weakened to `--water-ripple-below` (0.03, chosen from 0, 0.03,
  0.05, 0.1, 0.2 and 1.0 on 13 December): a gently wavy mirror. Water seen from above keeps `--water-ripple`.
  Curved sea meshes (the sea bowls of Besaid and the deck) never count as seen from below.
- Open sea (13 December, chosen from a chooser of the salvage deck): `--water-floor d` (50) puts an opaque dark
  plane under flat water seen from above, at least d units under it and below all scenery, so that the sea does
  not show the sky through it. `--water-hull 1` leaves out the scenery wholly under such water, inside its outline,
  when less than `--water-hull-cover` (0.2) of the outline has scenery under it: open sea, not a lagoon over its
  bed. Covered shares: salvage deck 0.10 (9 draws, the hull), Besaid beach 0.27 (kept), Besaid lagoon 0.97 (kept).
  The deck's sea then reads 42 far to 40 near instead of 48 with a sharp drop to 37 (the game: 47 to 42).
- The game fakes the distant sea with a ring of water at the edge of the map: a steep band (Besaid: from 83 under
  the sea to 5 above it) faded in with vertex alpha towards its top. As real water it was a dark strip along the
  horizon (the dream on the Besaid pier: 49 against 90 for the sea in front). `--water-horizon k` (10) leaves out a
  non-flat water mesh that rings the flat sea's outline and carries the flat sea on to k times its size instead,
  same material, with the dark floor under it. Deck, beaches, lagoon and underwater replays unchanged.

## Fog and haze

- The game's distance fog is mapped to Remix distance fog and matched at one distance, because Remix fog has no
  ceiling. Colour goes through the game's tone curve.
- Fog banks and mist sheets are effect sprites the game blends towards a colour. Drawn additive they are much
  fainter than in the game on a dark background. Parked.
- Volumetric haze is off in `rtx.conf` and switched on from `host/live.conf` for scenes with light shafts.

## Effects

- Additive and blended effect draws become emissive surfaces. Remix's emission depends non-linearly on colour and
  alpha, so brightness is matched per vertex.
- **Effect bake:** small additive draws are subdivided on the CPU, the game's formula is evaluated per grid vertex,
  layers stacked in the same place are summed and clipped as the game's 8-bit target would, and the result is
  converted to linear light for the background level behind it. This is what makes stacked glow sprites come out as
  the game shows them.
- **Fire** (13 December): the game adds all its flame, smoke and glow sprites in display space, where a bonfire's
  hundred sprites clip to yellow-white. The bake converted each draw on its own, so the layers never reached that
  level and kept their red: an orange haze. `--fx-stack 1` sums every baked additive layer of the frame on a small
  screen buffer (`--fx-stack-w`, 160) and converts each layer by its share of that total. A layer covering more than
  `--fx-stack-max-share` (0.25) of the screen keeps its own sum: the bonfire's glow quad sits in front of the logs and
  read the flames hidden behind them (the buffer has no depth). Near draws bake up to `--fx-bake-near-tris` (128;
  the bonfire's flames are 80 to 96 triangles, 64 left them one flat colour) and the near background is 0
  (`--fx-bake-bg-near`, was 0.15, which lifted faint smoke over a dark temple into pale mist). PS b08d6ba0
  (SRC_ALPHA/ONE) is baked like 3ebaabd4. Fire region means, game formula / before / now: bonfire 144 98 42 /
  58 37 25 / 131 83 38, temple brazier 153 91 39 / pale mist / 138 81 29. The intro frames against the game's
  pictures: 1000 17.24 -> 17.27, 1350 26.67 -> 27.91, 1820 20.87 -> 21.21 (brighter flames drive a brighter
  effect light; at --fx-lights 600 the campfire frame 1280 goes from 25.7 to 22.7, but 2500 was chosen on 13 December
  from a sheet of five fire scenes). The sum costs 4 to 9 ms a frame.
- The bake runs every frame for animated effects and is the host's main CPU cost in effect-heavy scenes. It is
  spread over the CPU cores.
- Effect materials take no light (`--fx-unlit 1`). Otherwise strong real lights show every sprite as a square.
- An effect the host does not draw stays in the game's 2D layer and shows through solid objects. The fix is always
  to add the shader to the host and, mirrored, to the hook's skip list.
- **Indoor light** (`--indoor-ambient k`, 0.6 by default, chosen on 13 December): in a scene without a sky (the scenes the fill dome
  lights) the opaque scenery also emits texture x painted light x k, as `--env-ambient` does everywhere. The state
  switches after 30 frames in a row, because it rebuilds the scenery's materials. Without it a temple interior in
  the real look is lit by glowing effects alone: mean 10 against the game's 25 to 30, with red path-tracing grain
  on the dark stone. 0.3 brings the Besaid temple to the game's level and the grain from 3.4 to 0.4 percent of
  pixels. Only scenes the fill dome lights get it, so in practice the real look.
- **Temple wall words** (`--fx-glyph-gain k`, 8 by default): the Besaid temple's words are faint additive sheets
  (vertex alpha 0.01 to 0.06, pulsing) of eight 512 x 128 textures listed by content hash. The gain multiplies
  their baked emission so that they glow and the pulse shows. Of 1, 8, 25 and 80, 8 was chosen on 13 December.
- **Painted rooms**: a room that is a painted picture (Besaid tents) is drawn as an emissive plane behind the
  characters, at least `--bg-dist` units (600) away and beyond the farthest 3D vertex. The characters are lit by the
  fill dome; they cast no shadow on the picture.
- **Effect lights** (`--fx-lights`): clusters of glowing effects near the camera become sphere lights, with a cap,
  so a campfire lights the ground. Part of the real look (`--fx-lights 2500`), off in the others; strength
  calibrated by picture.
  Each light keeps its place from frame to frame and fades: it brightens in about 0.15 s and dims or goes out over
  `--fx-light-fade` seconds (1). The strongest six are drawn, those already drawn counted 1.5 times, so a pulsing
  effect does not swap one light for another.
- **Beam lights** (`--beam-lights`): each long thin additive cone becomes a real spotlight at its narrow end, and
  the game's cone and core shapes are left out. Visible shafts need the haze from `live.conf`. Night scenes only:
  a scene whose sky is not night (`--sun-night`), or that has no sky, keeps the game's own shapes (`--beam-day 1`
  lifts this).
- Camera-fixed effects (logo, credits) go to the 2D layer.
- **Night scenes** (a sky under the night level with no bright side): far additive effects of up to 96 triangles
  are baked (64 elsewhere), and their background is the sky's own display level in grey instead of the intro's
  sunset colours. This is what turns the Submerged Ruins' lightning from flat purple triangles into a violet cloud.
  The intro's dusk sky is under the night level too but has a sunset side, and keeps the sunset background.
- The stack sum of a connected sheet is taken a little inside each grid point's own triangle
  (`--fx-bake-nudge`), or every shared edge counts the layer twice and shows as a seam. Piles of indexed quads
  keep the old count, which the intro was tuned with.
- The game's glow pass is not translated. The runtime's bloom stands in for it in every scene (`rtx.bloom` in
  `host/rtx.conf`), although the game glows in some scenes only (on in the Submerged Ruins, off in the intro).
- Open: about 50 effect shader types are not translated (see ffx-engine.md).

## 2D layer, fades, black frames

- In play mode the hook skips the draws the host renders, so the game's own back buffer holds only menus, text and
  movies. That image is sent with each frame and drawn over the path-traced result.
- The game's alpha is not coverage. Keyed on brightness, dark panels turn see-through and black is lifted by
  whatever is under the layer. In compare mode (`uiDual=1`) the hook draws the 2D draws a second time into a private
  target with real coverage alpha, and the host uses that alpha as sent.
- An opaque black quad goes under the layer on black game frames.
- Fades: the hook composes the frame's fade quads into "shown = scene * K + C"; the host applies K through the
  exposure and submits only the camera when K is near zero.
- Frames rendered through the game's placeholder camera are shown black with a real far-away camera.

## Live tuning

- `host/lights.ini` (or `--lights-file`) is re-read every second.
- `host/live.conf` is re-read whenever it is saved: `rtx.<option> = value` lines and `host.<name> = number` for the
  beam, effect-light and sun settings.
- Everything else needs a rebuild and a restart of the game.

## Settled by eye

These are decisions made on the picture, not open questions:

- Fog as it is (the earlier, darker fog colour; far towers stay shaded silhouettes).
- Water darker than the game's.
- Night skies stay dark; night scenes get no sun.
- Every daytime scene gets a real sun.
- Replaced effects drop the game's original shapes: where a real light stands in for a beam, the painted cone goes.
