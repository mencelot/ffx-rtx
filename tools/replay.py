"""Replay captures through the Remix host and build game-vs-Remix comparison sheets.
   python replay.py 1350 [1000 1800 ...] [--seconds 15] [--shot-frame 400] [--tag x]  -> shots/replay-<tag>.png"""
import argparse, glob, os, subprocess, sys, time
from PIL import Image, ImageDraw
import paths, ddsshot, remixdlg
HOST = paths.PROJECT / "host"
def run(frame, seconds, shot, extra=()):
    cap = paths.PROJECT / "runs" / f"capture-{frame:05d}.ffxc"
    before = set(glob.glob(str(HOST / "Screenshots" / "*.dds")))
    t = time.time()
    r = subprocess.run([str(HOST / "ffxhost.exe"), "--capture", str(cap), "--seconds", str(seconds), "--shot-frame", str(shot)] + list(extra),
                       cwd=str(HOST), capture_output=True, text=True, errors="replace")
    lines = [l for l in r.stdout.splitlines() if any(k in l for k in ("meshes:", "sky instances", "camera:", "done:", "err:", "-> ", "lights:"))]
    new = sorted(set(glob.glob(str(HOST / "Screenshots" / "*.dds"))) - before, key=os.path.getmtime)
    print(f"capture {frame}: exit {r.returncode} in {time.time() - t:.0f}s, screenshots {len(new)}")
    for l in lines: print("   ", l[:220])
    return Image.fromarray(ddsshot.load(new[-1])) if new else None
def main():
    remixdlg.Watcher().start()   # answers Remix crash report windows (No; OK on the 'crashed last time' notice)
    ap = argparse.ArgumentParser(); ap.add_argument("frames", nargs="+", type=int)
    ap.add_argument("--seconds", type=float, default=12); ap.add_argument("--shot-frame", type=int, default=400); ap.add_argument("--tag", default="latest"); ap.add_argument("--host-args", default="")
    a = ap.parse_args()
    W, H = 640, 360
    sheet = Image.new("RGB", (W * 2, H * len(a.frames)))
    for i, f in enumerate(a.frames):
        game = Image.open(paths.PROJECT / "runs" / f"capture-{f:05d}.bmp").convert("RGB").resize((W, H))
        rx = run(f, a.seconds, a.shot_frame, a.host_args.split())
        sheet.paste(game, (0, H * i))
        if rx: sheet.paste(rx.resize((W, H)), (W, H * i))
        d = ImageDraw.Draw(sheet); d.text((6, H * i + 4), f"game {f}", fill=(255, 255, 0)); d.text((W + 6, H * i + 4), f"remix {f}", fill=(255, 255, 0))
    out = paths.PROJECT / "shots" / f"replay-{a.tag}.png"; sheet.save(out); print(out)
if __name__ == "__main__":
    main()
