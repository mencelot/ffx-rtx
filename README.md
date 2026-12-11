# ffx-rtx

Path tracing for **FINAL FANTASY X HD Remaster** (Steam, 32-bit, Direct3D 11) through the RTX Remix runtime.

**Status: experimental.** The game is playable path traced for extended sessions, with menus, text, saves and
battles working. The look is matched to the original area by area, and most of the game has not been visited yet.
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

1. **Hook** (`src/hook`, built as a proxy `dinput8.dll`): intercepts the game's D3D11 device and context, and streams
   each frame's draws with their vertex and index buffers, textures, input layouts and shader constants.
2. **Stream** (`src/common/ffxc.h`): one record format, used both for the live pipe and for single-frame capture files
   that can be replayed without the game.
3. **Host** (`src/host`): classifies each draw (scenery, skinned character, sky, water, effect, 2D), rebuilds it as
   Remix meshes, materials and lights using the game's own camera and shader constants, and asks Remix to render.

The game keeps running unmodified. Details: [docs/architecture.md](docs/architecture.md).

## What works

- Live path-traced play in a window or fullscreen, with keyboard and controller input going to the game.
- Scenery, GPU-skinned characters, sky, water with the game's ripple normals, distance fog, additive and blended
  effects, screen fades.
- Menus, dialogue text, battle HUD and movies, composited over the path-traced image from the game's own 2D output.
- Side-by-side compare mode: the Remix picture next to the game's own picture at the same size.
- Single-frame capture and offline replay, used for testing changes against a reference image.
- Driving the game from scripts (key presses, screenshots) for repeatable checks.

## Requirements

- Windows 10 or 11, x64, and an NVIDIA RTX GPU. Developed on an RTX 5080 (16 GB).
- FINAL FANTASY X/X-2 HD Remaster on Steam. You must own the game; no game data is in this repository.
- RTX Remix runtime 1.6.1, from NVIDIA's RTX Remix releases, unpacked to `remix/runtime-1.6.1`, and the Remix API
  header at `remix/include/remix/remix_c.h`. Neither is included here.
- Visual Studio 2022 with the C++ x86 and x64 toolsets. The build scripts expect the Community edition's default path.
- Python 3.12 with `Pillow` and `numpy` (`pefile` for one analysis script).

## Layout

The folder must sit inside the game's install folder as `<game>\ffx-rtx`; the tools resolve paths from there.

```
src/common/ffxc.h     record format shared by hook and host
src/hook/             32-bit hook (proxy dinput8.dll): D3D11 interception, live stream, capture, 2D layer
src/host/ffxhost.cpp  64-bit host: translation to the Remix API, replay, test modes
tools/                Python: launchers, game control, capture reader, shader and archive analysis
host/                 the host's run folder: rtx.conf, dxvk.conf, light sets (binaries, logs and caches not tracked)
recon/                analysis outputs: executable summary, archive summary, shader constant layouts
docs/                 architecture, status
REMIX-BUGS.md         RTX Remix runtime bugs and limits met, with evidence and workarounds
```

Comments in the code refer to numbered development notes ("NOTES 18", "step 29"). That log is kept outside the
repository for now.

## Build

From PowerShell:

```
src\hook\build.ps1     # -> build\dinput8.dll (32-bit)
src\host\build.ps1     # -> host\ffxhost.exe (64-bit)
```

The game must be closed while the host is rebuilt (`python tools\ffxctl.py kill`).

## Run

```
python tools\show.py                # play: 1920x1080 window, 2D layer on
python tools\show.py --fullscreen   # play fullscreen
python tools\show.py --side         # compare: Remix window and the game's own window side by side
```

The launcher installs the hook into the game folder, starts the host, then the game. `python tools\ffxctl.py hook off`
removes the hook again. Game keys on a keyboard: `C` confirm, `X` cancel, arrows, `B` Start.

Offline replay of a captured frame:

```
host\ffxhost.exe --capture runs\capture-NNNNN.ffxc --runtime remix\runtime-1.6.1 --seconds 15
```

## Not in this repository

- Game assets of any kind: captured frames, converted textures, extracted shaders, screenshots, saves.
- The RTX Remix runtime and its headers.
- Built binaries, logs and crash dumps.

## Remix runtime findings

Two crashes in the Remix 1.6.1 runtime were analysed during this work, one with an on-demand reproduction. The
analysis, workarounds and a list of API limits are in [REMIX-BUGS.md](REMIX-BUGS.md).

## Licence

No licence has been chosen yet. Until one is added, all rights are reserved.

FINAL FANTASY is a trademark of SQUARE ENIX. RTX Remix is a product of NVIDIA. This project is not affiliated with
or endorsed by either.
