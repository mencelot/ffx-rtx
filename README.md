# ffx-rtx

Path tracing for **FINAL FANTASY X HD Remaster** (Steam, 32-bit, Direct3D 11) through the RTX Remix runtime.

**Status: experimental.** The game is playable path traced for extended sessions, with menus, text, saves, battles
and movies working. The look is worked on area by area, and most of the game has not been visited yet.
See [docs/status.md](docs/status.md).

Only FFX is covered. FFX-2 from the same package is not.

## How it works

RTX Remix replaces the fixed-function Direct3D 8/9 pipeline of older games. FFX HD is a 32-bit Direct3D 11 game
whose look comes from its own shaders, and the Remix runtime is 64-bit only, so it cannot be loaded into the game.
This project bridges the two with a second process:

```
FFX.exe (32-bit)                       ffxhost.exe (64-bit)
+---------------------------+          +------------------------------------+
| game -> D3D11             |          | translator -> Remix API (remix_c.h)|
|   dinput8.dll (the hook)  |  named   |   meshes, materials, lights,       |
|   records every draw:     |  pipe    |   camera, fog, sky, 2D layer       |
|   buffers, textures,      | -------> |                                    |
|   shader constants        |          | RTX Remix 1.6.1 path traces and    |
+---------------------------+          | presents in the host's window      |
                                       +------------------------------------+
```

1. **Hook** (`src/hook`, a proxy `dinput8.dll`): intercepts the game's D3D11 device and context, and streams each
   frame's draws with their vertex and index buffers, textures, input layouts and shader constants.
2. **Stream** (`src/common/ffxc.h`): one record format, used both for the live pipe and for single-frame capture
   files that can be replayed without the game.
3. **Host** (`src/host`): classifies each draw (scenery, skinned character, sky, water, effect, 2D), rebuilds it as
   Remix meshes, materials and lights using the game's own camera and shader constants, and asks Remix to render.

The game keeps running unmodified.

## What works

- Live path-traced play in a window or borderless fullscreen, with keyboard and controller input going to the game.
- Scenery, GPU-skinned characters with cloth, water with the game's ripple normals, distance fog, additive and
  blended effects, screen fades.
- The sky as a dome light, including skies the game draws in parts; a real sun in daytime scenes, none at night;
  an even fill light indoors.
- Three looks: the game's painted light reproduced (default), the painted light divided out and relit, and real
  lights on PBR materials.
- A pipeline that makes normal, roughness and metal maps for every surface texture of the game ahead of time.
- Searchlight beams as real spotlights with volumetric shafts; glowing effects as lights (both optional).
- Menus, dialogue text, battle HUD and movies, composited over the path-traced image from the game's own 2D output.
- Side-by-side compare mode: the Remix picture next to the game's own picture at the same size.
- Single-frame capture and offline replay, used for testing changes against a reference image.
- Driving the game from scripts (key presses, screenshots) for repeatable checks.
- Settings that can be changed while the game runs (`host/live.conf`, `host/lights.ini`).

## Documentation

| Document | What it holds |
|---|---|
| [docs/development.md](docs/development.md) | Set-up, build, run modes, the capture and replay loop, the tools |
| [docs/architecture.md](docs/architecture.md) | Hook, stream and host; why a second process |
| [docs/ffx-engine.md](docs/ffx-engine.md) | How the game renders: archive, shaders, constants, scenery, characters, sky, water, effects, menus |
| [docs/remix-behaviour.md](docs/remix-behaviour.md) | How the Remix runtime behaves when driven through its API |
| [docs/look.md](docs/look.md) | What the host does with each part of the picture, and why |
| [docs/materials.md](docs/materials.md) | PBR maps for every texture: the pipeline and its rules |
| [docs/troubleshooting.md](docs/troubleshooting.md) | Symptom, cause, fix: every failure met so far |
| [docs/status.md](docs/status.md) | What is tested, known gaps, performance |
| [REMIX-BUGS.md](REMIX-BUGS.md) | Two Remix runtime crashes, analysed, with workarounds |
| [CONTRIBUTING.md](CONTRIBUTING.md) | How to contribute |
| [LICENSE](LICENSE) | MIT |
| [CLAUDE.md](CLAUDE.md) | Orientation for contributors working with Claude Code or another coding agent |
| [docs/notes-index.md](docs/notes-index.md) | What the numbered notes in code comments refer to |

## Requirements

- Windows 10 or 11, x64, and an NVIDIA RTX GPU. Developed on an RTX 5080 (16 GB).
- FINAL FANTASY X/X-2 HD Remaster on Steam. You must own the game; no game data is in this repository.
- RTX Remix runtime 1.6.1, from NVIDIA's RTX Remix releases, unpacked to `remix/runtime-1.6.1`, and the Remix API
  header at `remix/include/remix/remix_c.h`. Neither is included here.
- Visual Studio 2022 with the C++ x86 and x64 toolsets.
- Python 3.12 with `Pillow` and `numpy` (`pefile` for one analysis script).

## Quick start

The folder must sit inside the game's install folder as `<game>\ffx-rtx`; the tools and the hook resolve paths
from there.

```
python tools\ffxctl.py setup        # once
src\hook\build.ps1                  # -> build\dinput8.dll (32-bit)
src\host\build.ps1                  # -> host\ffxhost.exe (64-bit)

python tools\show.py                # play: 1920x1080 window, 2D layer on
python tools\show.py --fullscreen   # play borderless fullscreen
python tools\show.py --side         # compare: Remix window and the game's own window side by side
```

The launcher installs the hook into the game folder, starts the host, then the game.
`python tools\ffxctl.py hook off` removes the hook again. Game keys on a keyboard: `C` confirm, `X` cancel,
arrows, `B` Start.

Offline replay of a captured frame:

```
host\ffxhost.exe --capture runs\capture-NNNNN.ffxc --runtime remix\runtime-1.6.1 --seconds 15
```

Details and the other modes: [docs/development.md](docs/development.md).

## Layout

```
src/common/ffxc.h     record format shared by hook and host
src/hook/             32-bit hook (proxy dinput8.dll): D3D11 interception, live stream, capture, 2D layer
src/host/ffxhost.cpp  64-bit host: translation to the Remix API, replay, test modes
tools/                Python: launchers, game control, capture reader, shader and archive analysis, material pipeline
host/                 the host's run folder: rtx.conf, dxvk.conf, live.conf, light sets
recon/                analysis outputs: executable summary, archive summary, shader constant layouts
docs/                 the documents listed above
```

## Not in this repository

- Game assets of any kind: captured frames, converted textures, generated material maps, extracted shaders,
  screenshots, saves.
- The RTX Remix runtime and its headers.
- Built binaries, logs and crash dumps.

The ignore file is an allow-list so that none of these can be committed by accident.

## Licence

MIT. See [LICENSE](LICENSE).

The licence covers this project's own code and documents. It does not cover the game, its assets, or the RTX Remix
runtime, none of which are in this repository.

FINAL FANTASY is a trademark of SQUARE ENIX. RTX Remix is a product of NVIDIA. This project is not affiliated with
or endorsed by either.
