"""Play the path-traced game: ffxhost.exe --live shows the picture, the game is cold-launched behind it as the source.
   python show.py [--fullscreen] [--window 1920x1080] [--host-args "..."]
Default (11 Dec 2026, the user: fullscreen leaves no way to type elsewhere): a 1920x1080 window in play mode (--play):
click the picture or Alt+Tab to it and the keys go to the game; click another window and the picture drops behind it.
--fullscreen: borderless over the whole primary monitor (4K here), topmost, never takes the focus.
FFX keys: arrows move, C confirm, X cancel; Enter is unbound; Esc is the pause menu. Alt+F4 (or the picture's X) closes
the game, then the host is closed too and hook.ini restored."""
import argparse, pathlib, re, subprocess, sys, time
import paths, ffxctl, remixdlg, crashfiles
HOST = paths.PROJECT / "host"
INI = paths.PROJECT / "hook.ini"
# uiLayer=1: the game leaves its 3D draws out and sends its 2D layer (menus, text, movies) for the host to draw on top
LIVE_INI = "# ffxhook config (key=value), written by tools/show.py\nsummaryEvery=150\ndumpFrames=\ncaptureFrames=\nlive=1\nuiLayer=1\n"

GAME_INI = pathlib.Path.home() / "Documents" / "SQUARE ENIX" / "FINAL FANTASY X&X-2 HD Remaster" / "GameSetting.ini"
def screen_size():
    """The primary monitor in real pixels (not scaled by the desktop's text size)."""
    import ctypes
    try: ctypes.windll.user32.SetProcessDPIAware()
    except Exception: pass
    return ctypes.windll.user32.GetSystemMetrics(0), ctypes.windll.user32.GetSystemMetrics(1)

def set_game_display(w, h, mode):
    """The game's own display settings, as its launcher's SETTING window writes them (GameSetting.ini): Resolution=W*H,
    ScreenMode=SM_WINDOW | SM_BORDERLESS | SM_FULLSCREEN, Quality=VQ_HIGH. A fullscreen run sets the game itself to the
    monitor's size, borderless (12 Dec 2026, the user: the base game runs at full fidelity and Remix draws over it, as in
    their other Remix games). Resizing the game's window while it runs makes it rebuild its picture at the new size, which
    the hook does not follow (11 Dec 2026: 0 instances until it was put back)."""
    try:
        t = GAME_INI.read_text(); new = t
        for key, val in (("Resolution", f"{w}*{h}"), ("ScreenMode", mode), ("Quality", "VQ_HIGH")):
            new = re.sub(rf"(?m)^{key}=.*$", f"{key}={val}", new)
        if new != t: GAME_INI.write_text(new)
        print(f"game display: {w}*{h} {mode} VQ_HIGH", flush=True)
    except Exception as e: print("game display not set:", e, flush=True)

LAUNCHER = "FFX&X-2_LAUNCHER.exe"
def launcher_pids():
    """Running copies of the game's launcher (its menu with PLAY and SETTING)."""
    try:
        out = subprocess.run(["tasklist", "/FI", f"IMAGENAME eq {LAUNCHER}", "/FO", "CSV", "/NH"], capture_output=True, text=True).stdout
        return {int(p[1]) for p in (l.replace('"', "").split(",") for l in out.splitlines()) if len(p) > 1 and p[1].isdigit()}
    except Exception: return set()

def close_new_launchers(before, wait=6.0):
    """FFX.exe starts its launcher again when it exits by itself (Alt+F4, quit): close the copies that were not there
    before this run (12 Dec 2026, the user: "when i exit the game its menu comes up")."""
    t0 = time.time(); closed = set()
    while time.time() - t0 < wait:
        for pid in launcher_pids() - before - closed:
            subprocess.run(["taskkill", "/PID", str(pid), "/F"], capture_output=True); closed.add(pid)
        if closed: break
        time.sleep(0.5)
    if closed: print("closed the game's launcher that came up on exit:", sorted(closed), flush=True)

def arrange_side():
    """Side by side, both always on top: the Remix picture at the top left, the game's own window right of it."""
    import ctypes; from ctypes import wintypes as wt
    u = ffxctl.user32; hw = u.FindWindowW("ffxhost", None); gw = ffxctl.game_window()
    if not hw or not gw: return False
    # Window rectangles include ~7 px of invisible resize border on each side: butt the visible edges, start at the screen's edge.
    # Two 1920-wide windows with frames are wider than a 3840 screen: the game window overhangs the right edge by a few pixels.
    B = 7
    u.SetWindowPos(wt.HWND(hw), wt.HWND(-1), -B, 0, 0, 0, 0x0001 | 0x0010)       # HWND_TOPMOST, SWP_NOSIZE | SWP_NOACTIVATE
    r = wt.RECT(); u.GetWindowRect(wt.HWND(hw), ctypes.byref(r))
    u.SetWindowPos(wt.HWND(gw[0]), wt.HWND(-1), r.right - 2 * B, 0, 0, 0, 0x0001 | 0x0010)
    return True

def main():
    remixdlg.Watcher().start()   # answers Remix crash report windows (No; OK on the 'crashed last time' notice)
    ap = argparse.ArgumentParser()
    ap.add_argument("--fullscreen", action="store_true"); ap.add_argument("--window", default="1920x1080"); ap.add_argument("--host-args", default="")
    ap.add_argument("--windowed", action="store_true", help="(default now; kept for old command lines)")
    ap.add_argument("--side", action="store_true", help="compare run: the game keeps its own 3D picture (uiLayer=0), its window right of the Remix window, both on top")
    ap.add_argument("--game-res", default="", help="fullscreen run: the base game's own size. Default 1280x720 windowed (as before 12 Dec 2026); WxH = that size windowed; monitor = the monitor's size, borderless (4K here: a sharp 2D layer)")
    ap.add_argument("--hook-ini", default="", help="extra hook.ini lines, comma separated (uiDumpEvery=150,uiLayer=0)")
    a = ap.parse_args()
    old_ini = INI.read_text() if INI.exists() else None; launchers_before = launcher_pids()
    ffxctl.cmd_kill(a); time.sleep(1.5)
    crashfiles.archive()   # earlier runs' crash dumps out of host/ (moved to runs/crashes/<time>)
    ffxctl.cmd_hook(argparse.Namespace(action="on"))
    if a.fullscreen and a.game_res == "monitor": set_game_display(*screen_size(), "SM_BORDERLESS")   # the base game at the monitor's size, borderless; the Remix picture covers it
    elif a.fullscreen and a.game_res: set_game_display(*[int(x) for x in a.game_res.split("x")], "SM_WINDOW")
    elif a.side: set_game_display(*[int(x) for x in a.window.split("x")], "SM_WINDOW")   # compare run: same size as the Remix window
    else: set_game_display(1280, 720, "SM_WINDOW")
    INI.write_text(LIVE_INI + ("uiLayer=0\n" if a.side else "") + "".join(l.strip() + "\n" for l in a.hook_ini.split(",") if l.strip()))
    host_log = HOST / "ffxhost-live.log"
    if host_log.exists(): host_log.unlink()
    stdout = open(HOST / "ffxhost-live.out", "w")
    args = [str(HOST / "ffxhost.exe"), "--live"] + (["--fullscreen", "--topmost", "--noactivate"] if a.fullscreen else ["--window", a.window] + ([] if a.side else ["--play"])) + a.host_args.split()
    host = subprocess.Popen(args, cwd=str(HOST), stdout=stdout, stderr=subprocess.STDOUT)
    try:
        t0 = time.time()
        while time.time() - t0 < 60:
            if host_log.exists() and "pipe ready" in host_log.read_text(errors="replace"): break
            if host.poll() is not None: sys.exit(f"host exited early ({host.returncode})")
            time.sleep(0.1)
        game = subprocess.Popen([str(ffxctl.GAME_EXE)], cwd=str(paths.GAME), creationflags=0x00000008 | 0x00000200)
        print(f"showing: host pid {host.pid} ({' '.join(args[1:])}), game pid {game.pid}", flush=True)
        time.sleep(10)
        if a.side: print("side by side:", arrange_side(), flush=True)
        while host.poll() is None and ffxctl.ffx_pids(): time.sleep(0.5)
        print("host exited" if host.poll() is not None else "game exited", f"after {time.time() - t0:.0f} s", flush=True)
    finally:
        ffxctl.cmd_kill(a)
        close_new_launchers(launchers_before)
        hw = ffxctl.user32.FindWindowW("ffxhost", None)   # the host waits for a new game: ask it to close (clean Remix shutdown)
        if hw and host.poll() is None: ffxctl.user32.PostMessageW(hw, 0x0010, 0, 0)
        try: host.wait(timeout=40)
        except subprocess.TimeoutExpired: host.kill(); print("host killed after timeout")
        stdout.close()
        if old_ini is not None: INI.write_text(old_ini)
    print("host exit", host.returncode)

if __name__ == "__main__":
    main()
