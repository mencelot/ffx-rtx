# ffx-rtx: orientation for coding agents

This file is loaded by Claude Code when a session starts in this repository. It is written for an agent joining
the project with its own user; it applies equally to any other coding agent or to a person.

## What this is

Path tracing for FINAL FANTASY X HD Remaster through RTX Remix. A 32-bit hook inside the game streams every draw
over a pipe to a 64-bit host, which rebuilds the scene through the Remix API. Read `README.md` for the picture.

The repository must sit at `<game install folder>\ffx-rtx`. The hook and the tools resolve paths from there.

## Read before working

1. `docs/status.md`: what works, what is open.
2. `docs/architecture.md`: the three parts.
3. The document for your topic:
   - something looks wrong in a scene: `docs/troubleshooting.md` first. A new scene usually fails the way an earlier
     one did.
   - translating a shader, sky, water or effect: `docs/ffx-engine.md`
   - a light, material or blend does not behave as expected: `docs/remix-behaviour.md`
   - what the host does and why: `docs/look.md`; material maps: `docs/materials.md`
   - commands, the capture and replay loop, tools: `docs/development.md`

Search these before searching the web or re-deriving something from the code. Much of what is in them cost hours.

## Commands

```
src\hook\build.ps1                              # 32-bit hook  -> build\dinput8.dll
src\host\build.ps1                              # 64-bit host  -> host\ffxhost.exe  (close the game first)
python tools\ffxctl.py kill                     # stop the game and host
python tools\show.py --side                     # compare run, Remix left, the game's own picture right
python tools\show.py --fullscreen "--host-args=--look painted"   # the real look is the default
python tools\ffxctl.py keys "b wait:2000 c" --shot
host\ffxhost.exe --capture runs\capture-NNNNN.ffxc --runtime remix\runtime-1.6.1 --seconds 15 --shot-frame 300
python tools\ddsshot.py host\Screenshots\<file>.dds out.png
```

Use PowerShell for the build scripts: the game path contains `&`. Create `runs\dump.req` to capture the frame on
screen.

## Rules

**Never commit game assets.** Captures (`runs\`), converted or exported textures (`host\tex`, `pbr\`), extracted or
disassembled shaders (`recon\shaders`), screenshots (`shots\`), saves, logs, the Remix runtime. `.gitignore` is an
allow-list: a new file is ignored unless it is named there. Add a name only for source, settings or documentation,
and do not loosen the list to make something show up in `git status`.

**No local paths, user names, or quotes from conversations** in anything tracked. Write documentation as plain
description.

**Hook and host must agree.** The hook skips the draws the host renders (`UiSkipDraw`, `UiFxBlendOk`,
`UiCameraPlane` in `src\hook\ui.inc`); the host classifies the same draws (`Scene::IsMain3D`, `IsEffect`,
`CameraPlane` and the effect lists). Change both in the same commit, or a draw vanishes or shows through walls.

**Match shaders by program hash**, and look a hash up in the shader table (`python tools\shader_table.py`, about
13 seconds) before translating it. Its blend, depth and cull state and its formula are in the game's files.

**New host options** go in the `if (...) { ...; continue; }` group ahead of the long `else if` chain of the
argument parser. The chain is at the compiler's nesting limit (error C1061).

**Know what state a change is in, and say it:** only in the source, built, or live. A host or hook change is live
only after a rebuild and a restart of the game. `host\lights.ini` and `host\live.conf` are re-read while running.

**Verify a launch before reporting it:** both processes running, window sizes as intended, the host log showing
the game's picture size, instances above zero and no errors. Check that the installed hook is the one just built.

**Test on captures first.** Replay the scene's capture before and after a change, plus a few captures from other
scenes as a regression set, and compare numbers (region means), not impressions. Then one live check. Offline
tests that need other lights use `--lights-file`; do not swap `host\lights.ini`, and do not run replays that
touch shared settings while the game is up.

**One look change at a time**, shown against the game's own picture. Decisions about how the picture should look
belong to the person you are working with; give them variants to choose from rather than choosing for them.

**The runtime's crash dialog:** answer No to uploading a report (`tools\remixdlg.py` does this).

**Background work must end.** A long search or generation left running takes memory and the GPU from the path
tracer. Stop what you started.

**Git:** commit locally in small steps, each tested, with a message that says what changed and what was measured.
Pushing, opening pull requests or issues, and anything else that leaves the machine is your user's decision.

## Recording what you learn

- A new failure and its cause: a row in `docs/troubleshooting.md`, in the same commit as the fix.
- A fact about the game: `docs/ffx-engine.md`. About the runtime: `docs/remix-behaviour.md`. About a decision in
  the translation: `docs/look.md`.
- Say what was measured and what was only inferred. "Not understood" is a valid entry and better than a guess.
- Keep each document small enough to read in one go (under about 30 KB). Split by topic when one grows past that.
- A private working log (a `NOTES.md`, a `notes\` folder) is ignored by git; use one freely for session detail.
  Code comments that say "NOTES n" refer to the original log; `docs/notes-index.md` maps the numbers to documents.

## Things that will surprise you

- The game's scenery is unlit: its lighting is painted into vertex colours. Its character lights are not the sun.
- An opaque shell around the scene (a sky dome mesh) blocks all sky and sun light in Remix. Skies must be dome
  lights, and the game draws some skies in parts that it culls.
- A Remix distant light is specified by the radiance of its disc, not by what it puts on a surface.
- Blended emissive surfaces emit their albedo colour, with alpha squared.
- The game's cameras stand behind walls that it culls.
- Black frames are often a placeholder camera, not a fade, and Remix must never be given an identity camera or a
  camera with no instances.
- Live frames can lack things every captured scene frame has (no character lights at boot and in menus).
