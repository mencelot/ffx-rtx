# Status

As of 13 December 2026.

## Tested

| Area | Result |
|---|---|
| Boot screens, intro (weapons on the hill, campfire) | Path traced; compared against the original shot by shot |
| Title menu, new-game options, load and save screens, dialogs | Shown through the 2D layer; match the game in compare mode |
| Zanarkand opening, first battles, movies | Played through; stable |
| Submerged Ruins, Underwater Hall | Sky, water, distance fog, effects; first indoor scene with the fill light |
| Salvage Ship deck (night) | Night sky as the scene's light; searchlights as real spotlights with shafts |
| Besaid: sea, beach, underwater battle, valley | Sky in parts, backdrop shell and blended-only skies handled; a real sun in daylight |

Longest continuous session so far is about 47 minutes (frame generation and neural rendering on, no errors).
Most of the game has not been visited.

## Stability

- Two faults in the Remix 1.6.1 runtime caused device loss during play. Both are worked around in the host and
  its configuration; see `REMIX-BUGS.md`. One is reproduced on demand, the other is not. No device loss since.
- A crash in the game at movie start was a hook defect and is fixed.
- A host crash on frames without character lights (boot, menus) in one look is fixed.

## Look

- The real look (`--look real`: sky light, a sun, PBR maps for every surface texture, reflections, effect lights)
  is the default since 13 December and the direction of the project.
- The painted look (`--look painted`) reproduces the game's painted light and matches the original closely; it is
  the reference.
- Material maps exist for all 12,825 surface textures of the game (generated locally, not in the repository).

## Known gaps

**Look**
- Under water the colours are strong.
- Besaid beach: the cove under the cliff is very dark. A straight-edged lit wedge on the sand and a pale patch on the cliff remain: lighting of the
  coarse geometry by the sun and the sky, the same with effects, material maps or the painted look.
- Lightning in the Submerged Ruins is a smooth violet cloud on replays now; not seen live (no save point near it).
  Lightning of other scenes has not been met.
- Fog banks are much fainter than in the original, because the game blends them towards a colour and the host can
  only add light. Remix distance fog cannot express the game's fog ceiling.
- Characters: bright cloth is over the game's level in the painted look; face shader variants with layered
  textures show only their first layer.
- Water: one of the game's moving layers is animated, not all; no light spots on water.
- Searchlight shafts are white where the game's have a coloured core; one of the deck's beams does not show.
- A save sphere's body is still drawn in the 2D layer and shows in front of geometry.
- Temple interiors are much darker than the game's own picture in the real look, unless effect lights reach them:
  the corridor of the Besaid temple has a mean of 11 against the game's 30 (without `--indoor-ambient`, now 0.6). Effect
  lights now fade instead of switching (the light cycling seen there). Seen live once, in the first room of the
  Cloister of Trials: the picture pulses between means of 12 and 16 with the glowing wall glyph, the same with
  effect lights off, so that pulse is the game's own; the corridor where the switching was worst was not visited.

**Coverage**
- About 50 of the game's 70 effect shader types are not translated. An untranslated effect stays in the game's 2D
  layer and shows through solid objects.
- Darkening and subtracting effects cannot be expressed as emissive sheets at all.
- Ice and other special surface shaders have not been met.
- Low-confidence material labels (about 4,000 textures) have not been reviewed.

**Running**
- The host drops game frames when its frame build is long: about 2 per second in effect-heavy scenes, up to 12
  percent over a long session.
- The Remix menu (Alt+X) cannot be opened in a fullscreen run.
- The host window is reported as not responding by Windows in windowed mode, although it keeps rendering.
- Occasional stretches of low frame rate in both windows; the cause is not known.
- A host or hook change needs a full restart of the game. Numbers in `host\live.conf` and `host\lights.ini` do not.
- A dialogue's first frame can show as a two-frame black flash.
- The scene capture key (F9, `captureKey=` in `hook.ini`) was tried live once, on the title scene: capture, game picture
  and path-traced picture were written. A capture whose number exists already gets the date and time in its name;
  that path was not tried live.

## Performance

Observations from play on an RTX 5080, not benchmarks.

- The game runs at its own 30 frames per second.
- 1920x1080 with DLSS: roughly 100 Remix frames per second.
- 3840x2160 with DLSS Performance: 75 to 100 in the intro without frame generation. With frame generation the
  Remix frame rate follows the game's and is multiplied on screen.
- Host frame build: 6 to 8 ms in plain scenes, 14 to 24 ms where many effects are baked each frame.
- Volumetric haze costs nothing measurable.

## Decided

- The real look is the variant with effect lights: `--look real --fx-lights 2500` (variant 6 of the chooser of
  12 December, picked on 13 December). `--fx-lights 2500` is part of the `--look real` bundle. Not measured:
  whether it adds to the frame build time.
- The real look is the default look (13 December, from a chooser of six scenes in both looks).
- Open sea is dark underneath and the ship's hull below the waterline is left out (`--water-floor 50`,
  `--water-hull 1`), so the salvage deck's sea is one even surface (13 December, from a chooser of four). Replays
  of the Besaid lagoon, both beaches and the underwater battle are unchanged. Not seen live.
- Compare mode keeps the Remix side clean: no 2D layer there by default (13 December). Menus are the exception and
  should show on the Remix side. Not built: `uiDual=1` shows all of the 2D layer or none, so text and the minimap
  come with the menus.

- The daytime sun is warm: `--sun-fit-warm 2.5` (1.00 0.90 0.70) is the host's default, at the strength it had
  (0.1). Chosen on 13 December from replays of the beach and the underwater battle; not seen live yet.
- Beam lights are for night scenes only.
- Glow: the runtime's bloom is on in `host/rtx.conf` (threshold 0.25, intensity 1.0) as a stand-in for the game's
  glow pass. Chosen on 13 December from replays; the difference is small. Not seen live yet.
- The two runtime bugs are not reported upstream for now (13 December).
- Water seen from below is a gently wavy mirror of the sea bed: `--water-ripple-below 0.03`, the host's default
  (13 December, from replays of the underwater battle off Besaid). Not seen live yet.
- Indoor light in the real look: `--indoor-ambient 0.6` by default (13 December, from Besaid temple replays).
- The temple wall words glow: `--fx-glyph-gain 8` by default (13 December, from corridor replays).
- Blended scenery takes its painted shade: `--vc-blend 1` by default (13 December, from Besaid beach replays).
  None of the three seen live yet.
- Fire is drawn as flames (`--fx-stack` and the near flame bake, 13 December) and lights its surroundings at the
  real look's strength, `--fx-lights 2500`: chosen over half and a quarter from a sheet of five fire scenes. A
  quarter is closer to the game's intro campfire picture; the stronger light was preferred. Not seen live yet.

## Not decided

