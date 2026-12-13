# Troubleshooting: symptom, cause, fix

Every entry here was met in play and traced to a cause. When something looks wrong, look for the symptom first; a
new scene usually fails in a way an earlier one already did. Add an entry when you find a new one.

The first tool for almost all of these is a captured frame (`runs\dump.req`, see
[development.md](development.md)): it replays offline, so the cause can be found without the game running.

## Picture

| Symptom | Cause | Fix |
|---|---|---|
| Remix picture black, instance count healthy | The camera stands behind a wall the game culls; the host sent it double sided | `--cull 1` (default). `tools/rays.py <capture>` shows what is in front of the camera and from which side |
| Remix picture black at any size but 1280x720 | The host did not know the game's picture size and dropped every scene draw | Fixed: the hook sends the swap chain size, again at the first present. Check the log line "the game's picture is WxH" |
| Whole scene dark, far scenery as silhouettes, lights have no effect | An opaque shell around the scene (sky dome, backdrop) blocks distant and dome light | The shell must be recognised as sky and become a dome light. Log lines "sky sized draw ..." and "sky state" show what the host took as sky |
| Light goes out and comes back as the player walks | The sky is in parts that the game culls; unrecognised parts are walls, and the gap lets light in | Add the sky's shader to the sky lists; the dome is built from every part seen in the scene |
| Sky turns flat grey for a while, then recovers | The scene's own dome dropped out and the indoor fill dome took over (log: "fill dome") | The blended dome needs its own cache entry when it is the frame's dome; check which sky draws the frame has |
| A scene without sky is black (real look) | No light at all indoors | `--fill-dome` (part of `--look real`) |
| A glowing effect shows as large flat triangles of one colour each | It has more triangles than the effect bake takes, so each triangle gets the colour of one vertex (Submerged Ruins lightning: 80 triangles, limit 64) | Night scenes bake far additive effects up to `--fx-bake-night-tris` (96) |
| A far glow comes out pink or orange in a dark scene | The bake converted it for the intro's sunset sky behind it; red over a bright background is worth more light than blue over a dark one | In a night scene without a sunset side the background is the sky's own level (`--fx-bake-bg-night`) |
| Bright or dark lines along the triangle edges of a baked sheet, dots at fan hubs | Grid points on a shared edge lie in both triangles and the layer was summed twice | The sum is taken slightly inside the point's own triangle (`--fx-bake-nudge`) |
| A spotlight in a daytime scene that has no lamps | Beam lights were on for every scene, and long thin additive cones are not only searchlights (Besaid beach: three cones became one lamp) | Beam lights apply to night scenes only; `--beam-day 1` for a scene that needs them by day |
| Daytime scene has soft light but no sun | The sky texture shows no bright side | The sun is fitted from the painted light (`--sun-fit`). No recognised sky means no sun: fix the sky first |
| Sunlit look at night, or brightness swings with position | Fixed lights tuned for one scene are applied to all | Keep scene-specific light sets out of `lights.ini`; lights should come from the scene |
| Milky veil over a daytime scene; garish colour under water | The sun lights the volumetric haze | `--sun-vol 0` (default), or haze off in `live.conf` |
| A bright flat sheet where water should be | A water shader variant the host does not recognise | `tools/flatdraws.py <capture>` finds the sheet, `tools/shader_find.py <hash>` names it; extend `IsWaterPs` |
| A white glowing floor | A sky-sized water sheet drawn as emissive sky | Same as above |
| Water seen from below is a grey rippled ceiling instead of a mirror of the sea bed | The game's ripple map at full strength breaks the total internal reflection into flakes at grazing angles | `--water-ripple-below` (0.03 default) weakens the ripples while the camera is under the sheet; log line "water seen from below" |
| Glow or light sprites show in front of solid objects | The effect's shader is not one the host draws, so it stays in the game's 2D layer, which has no depth | Add the shader and blend to the host and, mirrored, to the hook (`UiFxBlendOk`) |
| Red grain on dark stone in a temple passage (real look) | Path-tracing noise in an interior that no light reaches but the glowing effects; a mean of 10 | More light: `--indoor-ambient` (0.6 by default). Material maps, specular and effect lights make no difference |
| Outdoors dark like dusk, no sunlight, although the log says a sun is on (Besaid village) | The sky dome is drawn by a sky shader variant the host did not know (`d6287b64`), so it stayed an opaque emissive shell over the scene; it blocks the sun and the sky light | Add the variant to the sky shaders (`Sky1Fog`) |
| Black boxes over a painted room (Besaid weaving tent, round the looms); faint straight seams in another (Wakka's tent, at the chest and the bed mat) | The pieces in front are rectangles with clear texels, drawn solid: black clear texels make boxes, a near copy of the room makes seams at the rectangle's edge | `--bg-cutout` (on): pieces with clear texels are alpha tested, built once in camera space and kept. Replayed: boxes gone, seam steps 21.8 and 11.4 down to the picture's own detail |
| Characters see-through or missing in a painted room (Besaid tent) | The room is a painted picture drawn in 2D; in the layer (live) or as an overlay near the camera (replays) it covered the path-traced characters | The host draws it as a far plane behind the 3D draws; the hook leaves it out of the layer when a 3D draw came earlier in the frame (`--bg-dist`). Replayed, not seen live |
| Square pyreflies, square flares | Remix lights blended sprites; a strong real light lights the whole quad | `--fx-unlit 1` (default) |
| Fire looks like orange mist or pale smoke, no flames (Besaid bonfire, temple braziers) | Each sprite was converted to light on its own, so the stack never clipped to the game's yellow-white; the 80 to 96 triangle flame draws and PS b08d6ba0 kept one flat colour; a near background of 0.15 lifted faint smoke | `--fx-stack` sums the frame's layers before converting; near flames bake up to 128 triangles; b08d6ba0 baked; near background 0 |
| Dark grey strip of sea along the horizon (Besaid, the dream on the pier) | The game's horizon ring: a steep band of water at the map's edge, faded in by vertex alpha; as real water it is a wall seen from inside | `--water-horizon` (on): the flat sea is carried on to the horizon instead |
| Straight edge in the sea, far sea brighter and sparkly (salvage ship deck) | Through the water the runtime shows what is under it (PSTR): the ship's hull near the ship, the sky where nothing is under the open sea. Not the game's sea pieces (joining them changes nothing) | `--water-floor` and `--water-hull` (both on): a dark floor under open sea, the hull left out. Lagoon and beaches unchanged |
| Pale see-through wedges on sand that take no shadow (Besaid beach) | The main sand draw uses the uv-animation shader and is wider than the sky size, so it was taken for a sky part: unlit, no shadows. Its dome bake finds it all below the horizon | Such a draw is drawn as scenery (`--sky-ground 1`, default). Replayed; 5 other scenes unchanged within 1 |
| Room light switches on and off every few seconds (Besaid temple corridor, effect lights on) | The wall glyphs pulse; at their peak they outranked the other glowing effects, and the six effect lights were chosen afresh each frame | Effect lights keep their place and fade (`--fx-light-fade 1`, default). Built and replayed, not seen live |
| Effect colour wrong (pink or cyan specks, white instead of orange) | Remix emits the albedo colour of a blended surface, not the intended tint | Bake the hue into the vertex colour over a white mask texture (the effect bake does this) |
| Faint effects missing, or a faint layer far too bright | The game adds in display space; the value needs converting for the background behind it | The bake's background levels (`--fx-bake-bg`, `--fx-bake-bg-near`, `--fx-bg`) |
| A baked effect several times too bright next to a light | Effect pieces reflect nearby lights | `--fx-unlit 1`; lower alpha for near effects |
| Hair dark with light rectangles | Hair cards seen from behind | `--chr-hair-cull 1` (default) |
| Hair and skin pale, washed out | The game's character lights sent as scene lights at a scale calibrated while something blocked them | Recalibrate (`chrlights` in the lights file) or use the character formula inside the material |
| Red or oddly coloured faces on some characters | Wrong constant layout chosen for a character shader variant | Match the layout on the program hash, never on the buffer size |
| Cloth or fur stretched into shards across the screen | Cloth draws read the last contents of a dynamic buffer instead of the contents at draw time | The hook versions dynamic buffer patches; the host logs "stretched skinned draw" |
| Metal floor black, or tiles as differently coloured blocks | Full metal under a dark sky; near-identical textures with different labels | Partial metal values in `tools/pbr_tune.py`; see materials.md |
| Skin silver, hair in black patches (real look) | A metal mask made by colour on a character atlas | No colour masks on people and creatures |
| Rock flat, grey, with a lifted black level | Remix's specular outweighs dark albedo | Specular composite switches off, or the real look's reflections-only setting |
| Blacks lifted on 2D screens; dark menu panels faint | The 2D layer keyed on brightness over a scene that is not black | `uiDual=1` with `--ui-alpha 0` (real coverage alpha); the black quad under the layer |
| A second faint rectangle beside a dialog box | The menus clip with their own depth-stencil buffer; the hook's second draw had none | Fixed in the hook (private depth-stencil buffer for repeated back buffer draws) |
| Light shafts do not show | Haze off; atmosphere off; cone softness in the wrong units; or the cone draws were hidden before the lights were made | See "Fog and volumetrics" and "Lights" in remix-behaviour.md |
| A moving shaft is wide and faint | Haze history too long | `rtx.volumetrics.maxAccumulationFrames = 16` |
| A two-frame black flash when a dialogue opens | The dialogue's first frame has no 3D scene | Open |

## Crashes and hangs

| Symptom | Cause | Fix |
|---|---|---|
| `VK_ERROR_DEVICE_LOST` at a fade to black | Remix traces a stale acceleration structure on camera-only frames | The keeper triangle (default). REMIX-BUGS.md, bug 1 |
| `VK_ERROR_DEVICE_LOST` when the scene vanishes for a frame | A per-object BLAS freed under a queued frame | `rtx.numFramesToKeepBLAS = 8`. REMIX-BUGS.md, bug 2 |
| Host heap corruption early in the intro | Instances submitted while the camera is an identity view | Black and 2D-only frames use a real far-away camera |
| Host exits with an access violation right after a build or replay | A mesh with zero indices or an index count not divisible by three | Empty groups are skipped and logged |
| Host dies 0.1 s after the game connects | Code that assumes every frame has a character light set; boot and menu frames have none | Fixed; keep in mind that live frames can lack anything a captured scene frame has |
| Game crashes at a movie start | A stale entry in a hook table keyed by resource address | Fixed in the hook; drop entries on release |
| Host fails at start: "failed to load implementation DLL" | The runtime folder is not on the DLL search path | `SetDllDirectoryW` before loading (done by the host; check `--runtime`) |

To find where the host crashed without a debugger: the minidump in `host\rtx-remix\logs\.sentry-native\reports\`
gives the exception address and module list; `dbghelp` with `build\ffxhost.pdb` gives function and line.
For a device loss, `rtx-remix\logs\remix-dxvk.log` names the faulted resource and `tools/gpudmp.py` decodes the
`.nv-gpudmp` file.

## Launching and running

| Symptom | Cause | Fix |
|---|---|---|
| "It launched", but nothing is on screen | A launch was reported without checking | After every launch check that both processes run, the window sizes, and the host log |
| The 2D layer is blurry in a fullscreen run | The base game runs at 1280x720 under a 4K Remix window | `show.py --fullscreen --game-res monitor` |
| Remix shows 0 instances after resizing the game window | The game rebuilt its targets | Set the size in the settings file before starting; the launcher does this |
| The game's launcher appears after exit | The game starts it when it exits by itself | The launcher script closes one that was not running before |
| Alt+X does not open the Remix menu in fullscreen | The Remix window never takes the keyboard, by design | Open: a host hotkey that toggles `rtx.showUI` |
| Play feels slow | Game frames dropped because the host's frame build is long (effect bake) | Read "dropped" and "build ms" in the host's log line first |
| Both windows drop to a few frames per second for a while | Not known. They drop together by design: the hook waits on the pipe | Open |
| A change has no effect | It was built but the game was not restarted, or the installed hook is not the built one | A host or hook change needs a rebuild and a game restart; `show.py` installs the hook at start |
| A replay's screenshot is missing | The screenshot is taken at a frame number and the run ended first | More seconds, or a lower frame number, when the GPU is busy |
| An offline test changed the look of the next live run | A replay helper swapped `host\lights.ini` and was interrupted | Use `--lights-file` for tests; never run a swapping helper while the game is up |
| Host does not rebuild: "fatal error C1061" | The option parser's `else if` chain is at the compiler's nesting limit | New options go in the `if (...) { ...; continue; }` group ahead of the chain |
