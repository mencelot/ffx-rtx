# Index of development notes

Comments in the code refer to numbered development notes ("NOTES 18", "step 29"). The notes themselves are a
private working log with local detail and are not in the repository. This index says what each number was about
and where its findings are written up here.

Abbreviations: **engine** = [ffx-engine.md](ffx-engine.md), **remix** = [remix-behaviour.md](remix-behaviour.md),
**look** = [look.md](look.md), **materials** = [materials.md](materials.md), **trouble** =
[troubleshooting.md](troubleshooting.md), **dev** = [development.md](development.md), **arch** =
[architecture.md](architecture.md), **bugs** = [REMIX-BUGS.md](../REMIX-BUGS.md).

| Note | Topic | Written up in |
|---|---|---|
| 1-4 | Background to the project | not applicable |
| 5 | First look at the install: 32-bit, Direct3D 11, PhyreEngine | engine |
| 6 | Archive format; shader constants by reflection; shader families | engine |
| 7 | Project folder inside the game folder | dev |
| 8 | Research on routes into Remix, checked against the static findings | arch |
| 9 | Launching and steering the game from scripts; the intro's timeline | dev, engine |
| 10 | The hook: context vtable thunks, capture format, software check | engine, arch |
| 11 | First path-traced frame; runtime start-up pitfalls | remix |
| 12 | Cloth, alpha test, unlit scenery, sky category, scale | engine, remix |
| 13 | Live stream over the pipe; versioned dynamic buffers; first lights | arch, engine |
| 14 | Fades; the placeholder camera; additive effects; how Remix emits blends | engine, remix |
| 15 | Credits as a camera-fixed overlay | look |
| 16 | Boot screens; the identity-camera crash | remix, trouble |
| 17 | Distant light units; fit of the painted light; the "residual" albedo | remix, look |
| 18 | Fire colour; character shader read; texture operations; the specular floor | remix, engine |
| 19 | Stacked sprites clip in the game; the effect bake | engine, look |
| 20 | Sky formula; baked sky texture; tone curve options | engine, remix |
| 21-23 | Balancing fire, key light and character ambient; narrow light artefact | remix, look |
| 24 | The scenery tone curve; specular off; exposure-scaled emissive gains | engine, remix |
| 25-27 | Effect bake details; measured emission of blended surfaces | remix |
| 28 | Fullscreen play; first device loss | bugs |
| 29 | Bug 1: stale TLAS on camera-only frames; the keeper triangle | bugs |
| 30 | Bug 2: BLAS freed under a queued frame | bugs |
| 31 | Hook crash at movie start; the 2D layer | trouble, look |
| 32 | Scene-specific lights applied to every scene | trouble |
| 33 | Windowed and compare modes; water; distance fog; sky in the ruins | dev, look, engine |
| 34 | Ripples; sky as a dome light; fog matching; fog banks; post chain | look, remix, engine |
| 35 | Fog settled; the game picture size bug | look, trouble |
| 36-37 | Checkpoint and open list | status.md |
| 38-41 | Remix Plus compared; why the project keeps its own bridge | arch |
| 42-43 | Repository set-up; plan for the shader table | not applicable |
| 44 | Title shimmer; how menus are drawn; `uiDual` | engine, look |
| 45 | Coverage alpha in compare mode; back-face culling as in the game | look, trouble |
| 46 | Second water shader variant | engine, trouble |
| 47 | The offline shader table | engine, dev |
| 48 | Camera-fixed logo; sky shell blocks light; what lights the scenery | look, remix |
| 49 | The painted light is painting; light units through the shell | engine, look |
| 50-51 | The game's character light formula; painted look; hair cards | engine, look |
| 52 | Direction: real lights and PBR materials | look, materials |
| 53 | Base game at monitor size; a crash on frames without character lights | dev, trouble |
| 54-55 | Frame generation and neural rendering options | remix |
| 56 | Texture file layout; hash from the file; index of all textures | engine, materials |
| 57 | Sun from the sky; specular modes; square sprites | look, remix |
| 58 | Real look on characters; metal mask mistakes | materials, look |
| 59 | Map generation speed | materials |
| 60 | Fill dome for scenes without a sky | look |
| 61 | Effect lights; classification spot check | look, materials |
| 62 | All surface textures have maps | materials |
| 63-64 | Frame pacing; effect bake over the CPU cores | look, trouble |
| 65 | Effects left in the 2D layer; night sky; softer metal; beam lights | trouble, look, materials |
| 66 | Light shafts: atmosphere, cone softness | remix |
| 67 | Blended sky dome dropping out; haze history; live settings | trouble, look |
| 68 | Sky in parts that the game culls | engine, look, trouble |
| 69 | A sun for every daytime scene; backdrop shells; blended-only skies | look, engine |
