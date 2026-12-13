# Development guide

How to set the project up, run it, and work on a problem. For what the parts are, see
[architecture.md](architecture.md).

## Set-up

1. Own and install FINAL FANTASY X/X-2 HD Remaster on Steam. Start it once the normal way so it writes its settings.
2. Clone this repository **into the game's install folder as `ffx-rtx`**. The tools find the game, its archive and
   their own folders relative to that location (`tools/paths.py`).
3. RTX Remix runtime 1.6.1 (x64 release from NVIDIA's rtx-remix releases) unpacked to `remix\runtime-1.6.1`, and
   the Remix API header of the same tag at `remix\include\remix\remix_c.h`.
4. Visual Studio 2022 with the C++ x86 and x64 toolsets. The build scripts use the Community edition's default
   path; edit `Import-VsEnv` in the two `build.ps1` files for another edition.
5. Python 3.12 with `Pillow` and `numpy`; `pefile` for `pe_recon.py`. The material pipeline has its own needs
   ([materials.md](materials.md)).
6. `python tools\ffxctl.py setup` once: writes `steam_appid.txt` into the game folder (so `FFX.exe` starts without
   its launcher), a windowed game setting, and the high-DPI flag for the game.
7. Turn the Steam overlay off for the game. It draws into the game's device.

Steam must be running. An NVIDIA RTX GPU is required; development is on an RTX 5080 (16 GB).

## Build

From PowerShell (the game path contains `&`, which `cmd.exe` cannot handle):

```
src\hook\build.ps1     # -> build\dinput8.dll   (32-bit hook)
src\host\build.ps1     # -> host\ffxhost.exe    (64-bit host)
```

The game must be closed while the host is rebuilt: `python tools\ffxctl.py kill`. A change is live only after a
rebuild **and** a restart of the game. The exceptions are `host\lights.ini` and `host\live.conf`, which are re-read
while running.

`FFX_ASAN=1` in the environment builds the host with AddressSanitizer. It is too slow for live play; use it on
replays.

## Run

| Command | Mode |
|---|---|
| `python tools\show.py` | Play in a 1920x1080 window, menus and text over the path-traced picture |
| `python tools\show.py --fullscreen` | Play borderless at the monitor's size; the base game stays 1280x720 |
| `python tools\show.py --fullscreen --game-res monitor` | The same with the base game at the monitor's size, for a sharp 2D layer |
| `python tools\show.py --side` | Compare: Remix window left, the game's own picture right, same size |
| `python tools\show.py --side --hook-ini uiDual=1 "--host-args=--ui-alpha 0"` | Compare with menus, text and minimap on the Remix side too |
| `"--host-args=--look painted"` added to any of them | The painted look, the reference ([look.md](look.md)); the real look is the default |

The launcher installs the hook, starts the host, then the game, and closes the host when the game is gone.
`python tools\ffxctl.py hook off` removes the hook from the game folder.

After every launch, check before assuming it is up: both processes running, the window sizes, and the host's log
(a line such as "the game's picture is 1920x1080", an instance count above zero, no errors).

### Driving the game from scripts

```
python tools\ffxctl.py keys "b wait:2000 c c" --shot     # key presses, then a screenshot into shots\
python tools\ffxctl.py shot --tag name
python tools\ffxctl.py status | kill | focus
```

Keys: `C` confirm, `X` cancel, arrows, `B` Start. From a cold start, wait about 26 seconds, `B` skips the intro,
`C` on Load, `C` on a save, `C` on the confirmation. Send one key at a time with a look in between; the title menu
loops back to the intro when left alone.

In a fullscreen run `ffxctl shot` shows only the game's own window (the 2D layer); grab the screen instead.

## The working loop

Most problems are solved offline on one captured frame.

1. **Capture.** While the game runs, press F9 in the game (or the host's window), or create `runs\dump.req` (any
   content). The hook writes a text dump of the next frame's calls and a full capture of the one after:
   `runs\capture-NNNNN.ffxc` plus the game's own picture as `.bmp`; the live host adds its path-traced picture as
   `capture-NNNNN-remix.bmp` (asked for through `runs\shot.req`). NNNNN is the game's frame counter, which restarts
   with the game: when that name exists, the date and time are added. The key is `captureKey=` in `hook.ini` (F1 to
   F24, a virtual key code, or `off`); it only counts while the game's or the host's window is in front. For fixed frame numbers of the intro, set `captureFrames=` in `hook.ini` (see `hook-capture.ini`).
2. **Look at it.** `python tools\ffxc.py summary|draws <capture>` lists the draws with shaders, blend and textures.
3. **Name the shader.** `python tools\shader_find.py <hash>` finds a program in the archive and disassembles it;
   `python tools\shader_table.py` builds the full table once.
4. **Replay.**
   ```
   host\ffxhost.exe --capture runs\capture-NNNNN.ffxc --runtime remix\runtime-1.6.1 --seconds 15 --shot-frame 300
   python tools\ddsshot.py host\Screenshots\<newest>.dds out.png
   ```
   Add `--fullscreen` to judge the picture at full size. `python tools\replay.py <frames> --tag x` runs several
   captures and builds a sheet against the game's picture. A replay builds its scene once; a setting that switches
   after some frames in a row (the indoor light) only takes effect with `--test-churn 1`, which rebuilds each frame
   as the live game does. The Besaid lagoon (02777) replays darker with it (means 55 76 58 against 56 101 97 without): not
   understood, not checked live.
5. **Try variants** with host switches rather than rebuilds. Nearly every look parameter has one. `--hide-seq a,b`
   hides draws by sequence number (note: a hidden draw is skipped entirely, including any light made from it).
   `--cam-turn yaw,pitch[,fov]` turns the replay's camera, to see what the game drew outside its own view.
6. **Check live**, then compare against the game side by side (`tools\sidegrab.py`).

A capture is a game asset. Keep captures, extracted shaders, converted textures and screenshots out of commits;
the ignore list is an allow-list for that reason.

## Tools

| Purpose | Scripts |
|---|---|
| Launch and control | `show.py` (launcher), `live.py` (timed intro run with grabs), `ffxctl.py` (hook install, start, stop, keys, shots), `remixdlg.py` (answers runtime dialogs), `crashfiles.py` (files crash artefacts per run), `pip.py` (corner preview of the game window) |
| Captures | `ffxc.py` (reader: summary, draws, software render), `replay.py`, `rays.py` (what is in front of the camera), `raycast.py` (world position under a pixel), `flatdraws.py` (find water and other big sheets) |
| Game files | `vbf.py` (archive), `pe_recon.py` (executable summary), `shader_find.py`, `shader_recon.py`, `shader_scan.py`, `vs_usage.py`, `shader_table.py` |
| The game's formulas on the CPU | `envlayer.py` (scenery), `skylayer.py` (sky), `fxlayer.py` (effects: what each draw adds), `bakedlight.py` (fit of the painted light) |
| Comparing pictures | `sidegrab.py` (both compare windows, single or timed series), `tune.py` and `cropgrid.py` (variants side by side), `gridscore.py` (score a sheet against the game column), `ddsshot.py` (Remix screenshot to PNG) |
| Materials | `tex_index.py`, `tex_export.py`, `tex_cards.py`, `tex_classes.py`, `pbr_export.py`, `pbrify_ffx.py`, `pbr_dds.py`, `pbr_tune.py`, `build_fnv.ps1` + `fnv64.c` |
| Crashes | `gpudmp.py` (decodes GPU crash dumps with the runtime's own library) |
| Code generation | `gen_ctx_thunks.py` (the hook's context thunks from `d3d11.h`) |

Each script's first lines say how to call it.

## Adding support for something new

**A new effect shader.** Capture a frame with it. Look the pixel program up in the shader table: its blend and
formula are there. If it matches a handled family, add the hash to the host's effect lists and to the hook's
`UiFxBlendOk` (`src\hook\ui.inc`). The two must agree exactly: a draw the hook skips and the host does not draw
disappears; a draw neither takes shows twice or stays in the 2D layer.

**A new sky.** Symptoms are in [troubleshooting.md](troubleshooting.md). The log line "sky sized draw ..." shows what
the host found. Add the program to the sky lists (`Sky1Ps` and friends) with its fog variant.

**A new water variant.** `flatdraws.py`, then extend `IsWaterPs` by the variant's texture bindings.

**A new host option.** Put it in the `if (...) { ...; continue; }` group ahead of the long `else if` chain in the
argument parser; the chain is at the compiler's nesting limit. Give it a comment that says what it does and what
was measured.

**A change to the stream format.** `src\common\ffxc.h` is shared by hook and host; bump the version in the hello
record, and keep `tools\ffxc.py` reading old captures or say which captures it no longer reads.

## Testing a change

There is no automated test suite. A change is tested by replaying captures before and after:

- the captures of the scene the change is for, and
- a small regression set from other scenes (the intro's wide shot, a character close-up, an indoor scene, a night
  scene), comparing mean colour of fixed regions or the whole frame.

State the numbers in the commit message or the pull request. Then one live run in the affected scene. Changes to
the hook need a live run through boot, title, load and a cutscene, because the 2D layer depends on it.

## Logs

| File | Content |
|---|---|
| `host\ffxhost-live.log` (live runs started by the launcher) or the host's console | Every few seconds: instances, materials, build time, effect bake time, dropped game frames; sky and sun decisions as they change; errors |
| `host\rtx-remix\logs\remix-dxvk.log` | The runtime's log: options in effect, texture errors, device loss with the faulted resource |
| `runs\hook.log` | The hook's summary per N frames; `runs\hook-frame-NNNNN.txt` for a dumped frame |
| `runs\actions.log` | Every action of the control tool |
