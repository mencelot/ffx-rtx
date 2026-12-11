# Status

As of 11 December 2026.

## Tested

| Area | Result |
|---|---|
| Boot screens, intro (campfire scene) | Path traced; look tuned against the original |
| Title menu, new-game options, load and save screens | Shown through the 2D layer in play mode |
| Zanarkand opening, first battles, movies | Played through; stable |
| Submerged Ruins | Sky, water, distance fog and effects translated; look matching in progress |

Longest continuous sessions so far are about 20 minutes each, with scene fades, dialogues, battles and movies.

## Stability

- Two faults in the Remix 1.6.1 runtime caused device loss during play. Both are worked around in the host and its
  configuration; see `REMIX-BUGS.md`. One is reproduced on demand, the other is not.
- A crash in the game at movie start was a hook defect and is fixed.
- No device loss has occurred since those changes.

## Known gaps

**Look**
- Scene lighting is a neutral fill plus the game's character lights. Per-map lighting derived from the baked
  vertex colours is not done; as a result some surfaces are too grey and characters stand out against the scene.
- Lightning in the sky renders as flat-shaded triangles; the game's glow pass is not reproduced.
- Fog banks (blended sprite sheets) are fainter than in the original, because the game blends them towards a
  colour and the host can only add light.
- Remix distance fog cannot express the game's fog limit, so far geometry is matched at one distance only.
- Dark translucent menu panels are fainter than in the original, because the 2D layer is keyed on brightness.

**Coverage**
- Four of the game's 66 effect shader types have been translated. Others are drawn as generic emissive sheets.
- One water shader variant is handled. Ice and other special surface shaders have not been met.
- Most maps, characters, monsters and all spell effects have not been visited.

**Compare mode**
- The Remix window shows only the 3D scene; menus, text and the minimap appear in the game's own window.
- The title screen's animated background is not shown on the Remix side.

**Other**
- The host window is reported as not responding by Windows in windowed mode, although it keeps rendering.
- Occasional stretches of low frame rate in both windows have been observed; the cause is not known.
- A host or hook change needs a full restart of the game.

## Performance

About 30 fps from the game (its own cap) and roughly 100 fps from Remix at 1920x1080 with DLSS on an RTX 5080.
These are observations from play, not benchmarks.
