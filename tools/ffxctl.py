"""ffxctl: launch, observe and steer FINAL FANTASY X (HD Remaster, Steam) from the command line.

  python ffxctl.py setup                 # one-time: steam_appid.txt, windowed GameSetting.ini, HIGHDPIAWARE flag
  python ffxctl.py launch [--wait 90]    # start FFX.exe directly (no launcher), wait for its window
  python ffxctl.py status | kill | focus
  python ffxctl.py shot [--scale 0.5] [--tag name]       # screenshot of the game's client area -> ffx-rtx/shots/
  python ffxctl.py keys "down down enter wait:1500 hold:w:2000 esc" [--shot]
        tokens: key names (see KEYS), name*N (repeat), wait:ms, hold:key:ms, shot
  python ffxctl.py ini [Key=Value ...]   # show / edit GameSetting.ini
  python ffxctl.py timeline [--at 2,5,10,...] [--kill] [--tag x]   # fresh launch, NO input, timed shots + contact sheet
  python ffxctl.py hook on|off|status     # install/remove ffx-rtx/build/dinput8.dll (proxy hook) in the game dir

Every action is appended to ffx-rtx/runs/actions.log.
"""
import argparse, ctypes, ctypes.wintypes as wt, datetime, os, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import paths

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
gdi32 = ctypes.WinDLL("gdi32", use_last_error=True)
try:
    ctypes.windll.shcore.SetProcessDpiAwareness(2)   # per-monitor aware: physical pixels everywhere
except Exception:
    user32.SetProcessDPIAware()

GAME_EXE = paths.GAME / "FFX.exe"
APPID = "359870"
INI_DIR = paths.Path(os.path.expanduser("~")) / "Documents" / "SQUARE ENIX" / "FINAL FANTASY X&X-2 HD Remaster"
INI = INI_DIR / "GameSetting.ini"
SHOTS = paths.PROJECT / "shots"
RUNS = paths.PROJECT / "runs"
DEFAULT_INI = {"Language": "en", "Resolution": "1280*720", "ScreenMode": "SM_WINDOW", "Quality": "VQ_HIGH",
               "MasterVolume": "40", "MusicVolume": "100", "SFXVolume": "100", "Mute": "Off"}

def log(msg):
    RUNS.mkdir(parents=True, exist_ok=True)
    line = f"{datetime.datetime.now():%Y-%m-%d %H:%M:%S}  {msg}"
    with open(RUNS / "actions.log", "a", encoding="utf-8") as fh:
        fh.write(line + "\n")
    print(line)

# ---------------------------------------------------------------- processes / windows
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
def exe_of_pid(pid):
    h = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not h:
        return ""
    buf = ctypes.create_unicode_buffer(1024); n = wt.DWORD(1024)
    ok = kernel32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(n))
    kernel32.CloseHandle(h)
    return buf.value if ok else ""

def ffx_pids():
    out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq FFX.exe", "/FO", "CSV", "/NH"], capture_output=True, text=True).stdout
    pids = []
    for line in out.splitlines():
        parts = [p.strip('"') for p in line.split('","')]
        if len(parts) > 1 and parts[0].lower() == "ffx.exe":
            pids.append(int(parts[1]))
    return pids

WNDENUMPROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
def windows_of(pids):
    res = []
    def cb(hwnd, lp):
        pid = wt.DWORD(); user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        if pid.value in pids and user32.IsWindowVisible(hwnd):
            n = user32.GetWindowTextLengthW(hwnd); b = ctypes.create_unicode_buffer(n + 1)
            user32.GetWindowTextW(hwnd, b, n + 1)
            r = wt.RECT(); user32.GetClientRect(hwnd, ctypes.byref(r))
            res.append((hwnd, pid.value, b.value, r.right - r.left, r.bottom - r.top))
        return True
    user32.EnumWindows(WNDENUMPROC(cb), 0)
    res.sort(key=lambda w: -(w[3] * w[4]))   # biggest client area first = the game window
    return res

def game_window():
    pids = ffx_pids()
    if not pids:
        return None
    ws = windows_of(set(pids))
    return ws[0] if ws else None

def client_rect_screen(hwnd):
    r = wt.RECT(); user32.GetClientRect(hwnd, ctypes.byref(r))
    pt = wt.POINT(0, 0); user32.ClientToScreen(hwnd, ctypes.byref(pt))
    return pt.x, pt.y, pt.x + r.right, pt.y + r.bottom

def force_foreground(hwnd):
    if user32.GetForegroundWindow() == hwnd:
        return True
    user32.ShowWindow(hwnd, 9)  # SW_RESTORE
    fg = user32.GetForegroundWindow()
    cur = kernel32.GetCurrentThreadId()
    fg_t = user32.GetWindowThreadProcessId(fg, None)
    tgt_t = user32.GetWindowThreadProcessId(hwnd, None)
    # tap ALT so Windows lets us take the foreground
    _send_scan(0x38, False); _send_scan(0x38, True)
    user32.AttachThreadInput(cur, fg_t, True); user32.AttachThreadInput(cur, tgt_t, True)
    user32.BringWindowToTop(hwnd); user32.SetForegroundWindow(hwnd); user32.SetFocus(hwnd)
    user32.AttachThreadInput(cur, fg_t, False); user32.AttachThreadInput(cur, tgt_t, False)
    time.sleep(0.15)
    return user32.GetForegroundWindow() == hwnd

# ---------------------------------------------------------------- keyboard (scancodes, readable by DirectInput)
class KEYBDINPUT(ctypes.Structure):
    _fields_ = [("wVk", wt.WORD), ("wScan", wt.WORD), ("dwFlags", wt.DWORD), ("time", wt.DWORD), ("dwExtraInfo", ctypes.c_size_t)]
class MOUSEINPUT(ctypes.Structure):
    _fields_ = [("dx", wt.LONG), ("dy", wt.LONG), ("mouseData", wt.DWORD), ("dwFlags", wt.DWORD), ("time", wt.DWORD), ("dwExtraInfo", ctypes.c_size_t)]
class _I(ctypes.Union):
    _fields_ = [("ki", KEYBDINPUT), ("mi", MOUSEINPUT)]
class INPUT(ctypes.Structure):
    _fields_ = [("type", wt.DWORD), ("u", _I)]

KEYEVENTF_EXTENDEDKEY, KEYEVENTF_KEYUP, KEYEVENTF_SCANCODE = 0x1, 0x2, 0x8
EXT = 0x100
KEYS = {
    "esc": 0x01, "1": 0x02, "2": 0x03, "3": 0x04, "4": 0x05, "5": 0x06, "6": 0x07, "7": 0x08, "8": 0x09, "9": 0x0A, "0": 0x0B,
    "minus": 0x0C, "equals": 0x0D, "backspace": 0x0E, "tab": 0x0F,
    "q": 0x10, "w": 0x11, "e": 0x12, "r": 0x13, "t": 0x14, "y": 0x15, "u": 0x16, "i": 0x17, "o": 0x18, "p": 0x19,
    "lbracket": 0x1A, "rbracket": 0x1B, "enter": 0x1C, "lctrl": 0x1D,
    "a": 0x1E, "s": 0x1F, "d": 0x20, "f": 0x21, "g": 0x22, "h": 0x23, "j": 0x24, "k": 0x25, "l": 0x26,
    "semicolon": 0x27, "apostrophe": 0x28, "grave": 0x29, "lshift": 0x2A, "backslash": 0x2B,
    "z": 0x2C, "x": 0x2D, "c": 0x2E, "v": 0x2F, "b": 0x30, "n": 0x31, "m": 0x32, "comma": 0x33, "period": 0x34, "slash": 0x35,
    "rshift": 0x36, "lalt": 0x38, "space": 0x39, "capslock": 0x3A,
    "f1": 0x3B, "f2": 0x3C, "f3": 0x3D, "f4": 0x3E, "f5": 0x3F, "f6": 0x40, "f7": 0x41, "f8": 0x42, "f9": 0x43, "f10": 0x44,
    "f11": 0x57, "f12": 0x58,
    "num0": 0x52, "num1": 0x4F, "num2": 0x50, "num3": 0x51, "num4": 0x4B, "num5": 0x4C, "num6": 0x4D, "num7": 0x47, "num8": 0x48, "num9": 0x49,
    "up": EXT | 0x48, "down": EXT | 0x50, "left": EXT | 0x4B, "right": EXT | 0x4D,
    "home": EXT | 0x47, "end": EXT | 0x4F, "pgup": EXT | 0x49, "pgdn": EXT | 0x51, "ins": EXT | 0x52, "del": EXT | 0x53,
    "rctrl": EXT | 0x1D, "ralt": EXT | 0x38, "numenter": EXT | 0x1C,
}
ALIASES = {"escape": "esc", "return": "enter", "bksp": "backspace", "shift": "lshift", "ctrl": "lctrl", "alt": "lalt",
           "pageup": "pgup", "pagedown": "pgdn", "delete": "del", "insert": "ins"}

def _send_scan(code, up):
    flags = KEYEVENTF_SCANCODE | (KEYEVENTF_KEYUP if up else 0) | (KEYEVENTF_EXTENDEDKEY if code & EXT else 0)
    inp = INPUT(type=1, u=_I(ki=KEYBDINPUT(0, code & 0xFF, flags, 0, 0)))
    user32.SendInput(1, ctypes.byref(inp), ctypes.sizeof(INPUT))

def key_code(name):
    n = ALIASES.get(name.lower(), name.lower())
    if n not in KEYS:
        raise SystemExit(f"unknown key '{name}'. Known: {', '.join(sorted(KEYS))}")
    return KEYS[n]

def tap(name, hold_ms=80):
    c = key_code(name); _send_scan(c, False); time.sleep(hold_ms / 1000); _send_scan(c, True)

# ---------------------------------------------------------------- screenshots
def capture(hwnd):
    """PrintWindow(PW_RENDERFULLCONTENT) of the client area; falls back to a screen grab."""
    from PIL import Image, ImageGrab
    r = wt.RECT(); user32.GetClientRect(hwnd, ctypes.byref(r)); w, h = r.right, r.bottom
    img = None
    if w > 0 and h > 0:
        hdc_w = user32.GetDC(hwnd); hdc = gdi32.CreateCompatibleDC(hdc_w)
        bmp = gdi32.CreateCompatibleBitmap(hdc_w, w, h); gdi32.SelectObject(hdc, bmp)
        ok = user32.PrintWindow(hwnd, hdc, 0x1 | 0x2)  # PW_CLIENTONLY | PW_RENDERFULLCONTENT
        if ok:
            class BMI(ctypes.Structure):
                _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG), ("biPlanes", wt.WORD),
                            ("biBitCount", wt.WORD), ("biCompression", wt.DWORD), ("biSizeImage", wt.DWORD),
                            ("biXPelsPerMeter", wt.LONG), ("biYPelsPerMeter", wt.LONG), ("biClrUsed", wt.DWORD), ("biClrImportant", wt.DWORD)]
            bmi = BMI(ctypes.sizeof(BMI), w, -h, 1, 32, 0, 0, 0, 0, 0, 0)
            buf = ctypes.create_string_buffer(w * h * 4)
            gdi32.GetDIBits(hdc, bmp, 0, h, buf, ctypes.byref(bmi), 0)
            img = Image.frombuffer("RGB", (w, h), buf, "raw", "BGRX", 0, 1)
        gdi32.DeleteObject(bmp); gdi32.DeleteDC(hdc); user32.ReleaseDC(hwnd, hdc_w)
    if img is None or max(img.convert("L").getextrema()) < 4:      # black frame -> grab from screen
        x0, y0, x1, y1 = client_rect_screen(hwnd)
        img = ImageGrab.grab(bbox=(x0, y0, x1, y1), all_screens=True)
    return img

def shot(scale=0.5, tag=None):
    gw = game_window()
    if not gw:
        log("shot: no FFX window"); return None
    img = capture(gw[0])
    SHOTS.mkdir(parents=True, exist_ok=True)
    if scale != 1:
        img = img.resize((max(1, int(img.width * scale)), max(1, int(img.height * scale))))
    ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    name = f"{ts}{'-' + tag if tag else ''}.png"
    img.save(SHOTS / name); img.save(SHOTS / "latest.png")
    lo, hi = img.convert("L").getextrema()
    log(f"shot {SHOTS / name} {img.width}x{img.height} luma {lo}-{hi}")
    return SHOTS / name

# ---------------------------------------------------------------- commands
def read_ini():
    d = {}
    if INI.exists():
        for line in INI.read_text(encoding="utf-8", errors="replace").splitlines():
            if "=" in line:
                k, v = line.split("=", 1); d[k.strip()] = v.strip()
    return d

def write_ini(d):
    INI_DIR.mkdir(parents=True, exist_ok=True)
    INI.write_text("".join(f"{k}={v}\r\n" for k, v in d.items()), encoding="utf-8")

def cmd_setup(a):
    appid = paths.GAME / "steam_appid.txt"
    if not appid.exists():
        appid.write_text(APPID); log(f"setup: wrote {appid}")
    d = read_ini()
    if not d:
        write_ini(DEFAULT_INI); log(f"setup: wrote {INI} {DEFAULT_INI}")
    else:
        log(f"setup: ini exists {INI} {d}")
    import winreg
    key = winreg.CreateKey(winreg.HKEY_CURRENT_USER, r"Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Layers")
    try:
        cur = winreg.QueryValueEx(key, str(GAME_EXE))[0]
    except FileNotFoundError:
        cur = None
    if not cur or "HIGHDPIAWARE" not in cur:
        winreg.SetValueEx(key, str(GAME_EXE), 0, winreg.REG_SZ, "~ HIGHDPIAWARE"); log("setup: AppCompat HIGHDPIAWARE set for FFX.exe")
    winreg.CloseKey(key)

def cmd_launch(a):
    gw = game_window()
    if gw:
        log(f"launch: already running pid {gw[1]} hwnd {gw[0]:#x} '{gw[2]}' {gw[3]}x{gw[4]}"); return
    p = subprocess.Popen([str(GAME_EXE)], cwd=str(paths.GAME), creationflags=0x00000008 | 0x00000200)  # DETACHED | NEW_GROUP
    log(f"launch: started FFX.exe pid {p.pid}")
    t0 = time.time()
    while time.time() - t0 < a.wait:
        time.sleep(1)
        gw = game_window()
        if gw and gw[3] > 200:
            log(f"launch: window after {time.time() - t0:.1f}s pid {gw[1]} hwnd {gw[0]:#x} '{gw[2]}' {gw[3]}x{gw[4]}"); return
        if not ffx_pids():
            log(f"launch: FFX.exe exited after {time.time() - t0:.1f}s (pids now: none)"); return
    log("launch: timed out waiting for window")

def cmd_kill(a):
    pids = ffx_pids()
    for pid in pids:
        subprocess.run(["taskkill", "/PID", str(pid), "/F"], capture_output=True)
    log(f"kill: {pids or 'nothing running'}")

def cmd_status(a):
    pids = ffx_pids(); gw = game_window()
    fg = user32.GetForegroundWindow()
    if gw:
        x0, y0, x1, y1 = client_rect_screen(gw[0])
        print(f"running pids {pids}; window {gw[0]:#x} '{gw[2]}' client {gw[3]}x{gw[4]} at ({x0},{y0}); foreground={fg == gw[0]}")
    else:
        print(f"running pids {pids}; no window")

def cmd_focus(a):
    gw = game_window()
    if not gw:
        log("focus: no window"); return
    log(f"focus: {'ok' if force_foreground(gw[0]) else 'FAILED'}")

def cmd_keys(a):
    gw = game_window()
    if not gw:
        log("keys: no FFX window"); return
    if not force_foreground(gw[0]):
        log("keys: could not take foreground (continuing)")
    for tok in a.seq.split():
        if tok.startswith("wait:"):
            time.sleep(int(tok[5:]) / 1000); continue
        if tok == "shot":
            shot(a.scale); continue
        if tok.startswith("hold:"):
            _, k, ms = tok.split(":"); tap(k, int(ms)); time.sleep(a.gap / 1000); continue
        n = 1
        if "*" in tok:
            tok, n = tok.split("*"); n = int(n)
        for _ in range(n):
            tap(tok, a.hold); time.sleep(a.gap / 1000)
    log(f"keys: {a.seq}")
    if a.shot:
        time.sleep(a.settle / 1000); shot(a.scale)

def cmd_shot(a):
    shot(a.scale, a.tag)

def cmd_timeline(a):
    """Fresh launch with NO input; screenshot at fixed times; write a labelled contact sheet."""
    from PIL import Image, ImageDraw
    times = [float(t) for t in a.at.split(",")]
    cmd_kill(a); time.sleep(2)
    run = f"timeline-{datetime.datetime.now():%Y%m%d-%H%M%S}{'-' + a.tag if a.tag else ''}"
    out = SHOTS / run; out.mkdir(parents=True, exist_ok=True)
    p = subprocess.Popen([str(GAME_EXE)], cwd=str(paths.GAME), creationflags=0x00000008 | 0x00000200)
    t0 = time.time(); log(f"timeline {run}: launched pid {p.pid}, no input, shots at {times}")
    frames = []
    for t in times:
        while time.time() - t0 < t:
            time.sleep(0.05)
        gw = game_window()
        if not gw:
            log(f"timeline: t={t}s no window"); continue
        img = capture(gw[0])
        img = img.resize((int(img.width * a.scale), int(img.height * a.scale)))
        img.save(out / f"t{t:06.1f}.png"); frames.append((t, img))
    if a.kill:
        cmd_kill(a)
    if frames:
        cols = a.cols; w, h = frames[0][1].size; rows = (len(frames) + cols - 1) // cols
        sheet = Image.new("RGB", (cols * w, rows * (h + 18)), (20, 20, 20)); dr = ImageDraw.Draw(sheet)
        for i, (t, img) in enumerate(frames):
            x, y = (i % cols) * w, (i // cols) * (h + 18)
            sheet.paste(img, (x, y + 18)); dr.text((x + 4, y + 3), f"t={t:.1f}s", fill=(255, 255, 0))
        sheet.save(out / "sheet.png"); sheet.save(SHOTS / "latest-sheet.png")
        log(f"timeline {run}: {len(frames)} frames, sheet {out / 'sheet.png'}")

HOOK_FILES = ["dinput8.dll"]   # proxy DLLs we own; the game ships none of these names

def cmd_hook(a):
    import hashlib, shutil
    def h(p): return hashlib.sha256(p.read_bytes()).hexdigest()[:12] if p.exists() else None
    if a.action == "on":
        if ffx_pids(): print("FFX.exe is running; kill it first"); return
        for f in HOOK_FILES:
            src, dst = paths.PROJECT / "build" / f, paths.GAME / f
            shutil.copy2(src, dst)
            log(f"hook on: {f} {h(dst)}")
    elif a.action == "off":
        if ffx_pids(): print("FFX.exe is running; kill it first"); return
        for f in HOOK_FILES:
            dst = paths.GAME / f
            if dst.exists(): dst.unlink(); log(f"hook off: removed {f}")
    for f in HOOK_FILES:
        print(f"{f}: game={h(paths.GAME / f)} build={h(paths.PROJECT / 'build' / f)}")

def cmd_ini(a):
    d = read_ini()
    if a.kv:
        for kv in a.kv:
            k, v = kv.split("=", 1); d[k] = v
        write_ini(d); log(f"ini: set {a.kv}")
    print(INI); print("\n".join(f"  {k}={v}" for k, v in d.items()) or "  (missing)")

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    sp.add_parser("setup").set_defaults(f=cmd_setup)
    p = sp.add_parser("launch"); p.add_argument("--wait", type=float, default=90); p.set_defaults(f=cmd_launch)
    sp.add_parser("kill").set_defaults(f=cmd_kill)
    sp.add_parser("status").set_defaults(f=cmd_status)
    sp.add_parser("focus").set_defaults(f=cmd_focus)
    p = sp.add_parser("shot"); p.add_argument("--scale", type=float, default=0.5); p.add_argument("--tag"); p.set_defaults(f=cmd_shot)
    p = sp.add_parser("keys"); p.add_argument("seq"); p.add_argument("--hold", type=int, default=80)
    p.add_argument("--gap", type=int, default=150); p.add_argument("--shot", action="store_true")
    p.add_argument("--settle", type=int, default=600); p.add_argument("--scale", type=float, default=0.5); p.set_defaults(f=cmd_keys)
    p = sp.add_parser("ini"); p.add_argument("kv", nargs="*"); p.set_defaults(f=cmd_ini)
    p = sp.add_parser("timeline"); p.add_argument("--at", default="2,5,8,12,16,20,25,30,35,40,45,50,55,60,70,80,90,100,110,120")
    p.add_argument("--scale", type=float, default=0.25); p.add_argument("--cols", type=int, default=5)
    p.add_argument("--tag"); p.add_argument("--kill", action="store_true"); p.set_defaults(f=cmd_timeline)
    p = sp.add_parser("hook"); p.add_argument("action", choices=["on", "off", "status"]); p.set_defaults(f=cmd_hook)
    a = ap.parse_args(); a.f(a)

if __name__ == "__main__":
    main()
