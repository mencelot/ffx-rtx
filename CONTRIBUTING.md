# Contributing

Thank you for looking. The project is small and experimental; the most useful contributions are scenes made to
work, effect shaders translated, and findings written down.

## Before you start

- You need your own copy of the game, an RTX GPU and the set-up in [docs/development.md](docs/development.md).
- The project is under the MIT licence ([LICENSE](LICENSE)). Contributions are accepted under the same licence.
- For anything larger than a small fix, open an issue first so the work is not done twice.
- Read [docs/status.md](docs/status.md) for what is open, and [docs/troubleshooting.md](docs/troubleshooting.md)
  before debugging: most new scenes fail in a way an earlier one did.

If you work with Claude Code or another coding agent, [CLAUDE.md](CLAUDE.md) gives it the project's rules and
where to look. Start the agent in the repository folder so the file is picked up.

## What must never be in a commit

Game assets, in any form: captured frames, textures (the game's or generated from them), extracted or disassembled
shaders, screenshots, saves. Also the Remix runtime, binaries, logs and crash dumps. The ignore file is an
allow-list for this reason. If `git status` shows a file you did not expect, stop and look at it.

Shader hashes, constant offsets, formulas written out as text, and counts are fine: they describe the game
without containing it.

No local paths, account names or personal details in code, comments or documents.

## Good first pieces of work

- **An effect that shows through walls.** It is drawn by a shader the host does not handle yet. Capture the frame,
  find the program in the shader table, and add it to the host and the hook
  ("Adding support for something new" in docs/development.md).
- **A scene whose light is wrong** (too dark, flat grey sky, light that switches as you walk). It is almost always
  a sky the host did not recognise.
- **A water surface that shows as a flat sheet.** A water shader variant.
- **Review of material labels** for textures whose maps look wrong in a scene.
- Anything under "Known gaps" in docs/status.md.

## How to work on a problem

1. Reproduce it and capture the frame (`runs\dump.req`).
2. Find the cause on the capture, offline.
3. Fix it, replay the capture, and replay a few captures from other scenes to see nothing else moved.
4. Check it live once.
5. Write it down: a row in docs/troubleshooting.md, and the fact in the document it belongs to.

A report without a fix is welcome too. Say where in the game (area, what is on screen), which launch command, what
you see against what the game shows, and what the host log says. Do not attach captures; describe the draw
(pixel program hash, blend, size) from `python tools\ffxc.py draws <capture>` instead.

## Commits and pull requests

- Small commits, each one tested. The message says what changed, why, and what was measured (for example the
  mean colour of a region before and after, or frame build time).
- Hook and host changes that depend on each other go in one commit.
- If the stream format changes, say which earlier captures can no longer be replayed.
- Update the documents in the same pull request as the code. A finding that is only in a commit message is lost.
- Code style: follow the file you are in. Comments say what the code does and what was measured; a hash is always
  followed by the shader's name where one is known.

## Decisions about the look

The project is not trying to copy the original pixel for pixel; the game's picture is the check that the
translation is right, and the goal is the game with real light. Where a change is a matter of taste (how strong a
sun, how dark a night), offer variants as host switches or `live.conf` numbers rather than changing a default.
The decisions already taken are listed at the end of [docs/look.md](docs/look.md).

## Runtime bugs

Two faults in the Remix runtime are analysed in [REMIX-BUGS.md](REMIX-BUGS.md). If you hit a device loss, keep the
runtime's log and the dump, decode the dump with `tools\gpudmp.py`, and compare with the two descriptions before
assuming it is new.
