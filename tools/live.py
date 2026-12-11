"""Live run: the hook streams the intro to ffxhost.exe --live, which path-traces it with RTX Remix in its own window.
   python live.py [--at 20,36,48,64] [--seconds 70] [--tag x]
Steps: hook.ini -> live=1 (no dumps/captures; restored afterwards), install the hook, start the host and wait for its pipe,
cold-launch FFX (the intro autoplays), grab game + Remix windows at the given times, kill the game, wait for the host.
Output: shots/live-<tag>/game|remix-tNN.png and shots/live-<tag>.png (game left, Remix right)."""
import argparse, ctypes, datetime, subprocess, sys, time
from PIL import Image, ImageDraw
import paths, ffxctl, remixdlg, crashfiles
HOST = paths.PROJECT / "host"
INI = paths.PROJECT / "hook.ini"
LIVE_INI = "# ffxhook config (key=value), written by tools/live.py\nsummaryEvery=150\ndumpFrames=\ncaptureFrames=\nlive=1\n"
user32 = ctypes.windll.user32

def host_window():
    return user32.FindWindowW("ffxhost", None)

def main():
    remixdlg.Watcher().start()   # answers Remix crash report windows (No; OK on the 'crashed last time' notice)
    ap = argparse.ArgumentParser()
    ap.add_argument("--at", default="20,36,48,64"); ap.add_argument("--seconds", type=float, default=70); ap.add_argument("--tag", default="latest")
    ap.add_argument("--host-args", default=""); ap.add_argument("--ini-extra", default="", help="extra hook.ini lines, separated by ;")
    a = ap.parse_args()
    times = [float(t) for t in a.at.split(",")]
    old_ini = INI.read_text() if INI.exists() else None
    out = paths.PROJECT / "shots" / f"live-{a.tag}"; out.mkdir(parents=True, exist_ok=True)
    ffxctl.cmd_kill(a); time.sleep(1.5)
    crashfiles.archive()   # earlier runs' crash dumps out of host/ (moved to runs/crashes/<time>)
    ffxctl.cmd_hook(argparse.Namespace(action="on"))
    INI.write_text(LIVE_INI + "".join(l.strip() + "\n" for l in a.ini_extra.split(";") if l.strip()))
    host_log = HOST / "ffxhost-live.log"
    stdout = open(HOST / "ffxhost-live.out", "w")
    host = subprocess.Popen([str(HOST / "ffxhost.exe"), "--live", "--seconds", str(a.seconds + 15)] + a.host_args.split(), cwd=str(HOST),
                            stdout=stdout, stderr=subprocess.STDOUT)
    pairs = []
    try:
        t0 = time.time()
        while time.time() - t0 < 30:
            if host_log.exists() and "pipe ready" in host_log.read_text(errors="replace"): break
            if host.poll() is not None: sys.exit(f"host exited early ({host.returncode})")
            time.sleep(0.1)
        game = subprocess.Popen([str(ffxctl.GAME_EXE)], cwd=str(paths.GAME), creationflags=0x00000008 | 0x00000200)
        t0 = time.time(); print(f"game launched pid {game.pid}; host pid {host.pid}")
        for t in times:
            while time.time() - t0 < t: time.sleep(0.05)
            gw = ffxctl.game_window(); hw = host_window()
            g = ffxctl.capture(gw[0]) if gw else None
            r = ffxctl.capture(hw) if hw else None
            if g: g.save(out / f"game-t{t:05.1f}.png")
            if r: r.save(out / f"remix-t{t:05.1f}.png")
            pairs.append((t, g, r)); print(f"t={t:.0f}s game {'ok' if g else '-'} remix {'ok' if r else '-'}")
        while time.time() - t0 < a.seconds: time.sleep(0.2)
    finally:
        ffxctl.cmd_kill(a)
        try: host.wait(timeout=40)
        except subprocess.TimeoutExpired: host.kill(); print("host killed after timeout")
        stdout.close()
        if old_ini is not None: INI.write_text(old_ini)
    W, H = 640, 360
    sheet = Image.new("RGB", (2 * W, len(pairs) * H), (20, 20, 20)); d = ImageDraw.Draw(sheet)
    for i, (t, g, r) in enumerate(pairs):
        if g: sheet.paste(g.convert("RGB").resize((W, H)), (0, i * H))
        if r: sheet.paste(r.convert("RGB").resize((W, H)), (W, i * H))
        d.text((6, i * H + 4), f"game t={t:.0f}s", fill=(255, 255, 0)); d.text((W + 6, i * H + 4), f"remix live t={t:.0f}s", fill=(255, 255, 0))
    sheet.save(paths.PROJECT / "shots" / f"live-{a.tag}.png"); print(paths.PROJECT / "shots" / f"live-{a.tag}.png", "host exit", host.returncode)

if __name__ == "__main__":
    main()
