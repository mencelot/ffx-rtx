"""Picture-in-picture of the game's own window on top of the path-traced host (stopgap until the 2D layer is drawn by the host).
A topmost, click-through window that never takes focus shows a live DWM thumbnail of the FFX window (menus, dialogue text, movies).
It closes by itself when the game window goes away.
    python pip.py [--pos br|bl|tr|tl|full] [--scale 1.0] [--opacity 255] [--margin 24]"""
import argparse, ctypes, sys, time
import ctypes.wintypes as wt
import ffxctl

user32, dwm, kernel32 = ctypes.windll.user32, ctypes.windll.dwmapi, ctypes.windll.kernel32

class TNP(ctypes.Structure):
    _fields_ = [("dwFlags", wt.DWORD), ("rcDestination", wt.RECT), ("rcSource", wt.RECT), ("opacity", ctypes.c_ubyte),
                ("fVisible", wt.BOOL), ("fSourceClientAreaOnly", wt.BOOL)]

class WNDCLASS(ctypes.Structure):
    _fields_ = [("style", wt.UINT), ("lpfnWndProc", ctypes.c_void_p), ("cbClsExtra", ctypes.c_int), ("cbWndExtra", ctypes.c_int),
                ("hInstance", wt.HINSTANCE), ("hIcon", wt.HICON), ("hCursor", wt.HANDLE), ("hbrBackground", wt.HBRUSH),
                ("lpszMenuName", wt.LPCWSTR), ("lpszClassName", wt.LPCWSTR)]

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pos", default="br", choices=["br", "bl", "tr", "tl", "full"])
    ap.add_argument("--scale", type=float, default=1.0)
    ap.add_argument("--opacity", type=int, default=255)
    ap.add_argument("--margin", type=int, default=24)
    a = ap.parse_args()
    try: ctypes.windll.shcore.SetProcessDpiAwareness(2)
    except Exception: pass
    gw = ffxctl.game_window()
    if not gw:
        print("pip: no FFX window"); return 1
    src = gw[0]
    r = wt.RECT(); user32.GetClientRect(src, ctypes.byref(r))
    sw, sh = user32.GetSystemMetrics(0), user32.GetSystemMetrics(1)
    if a.pos == "full":
        k = min(sw / r.right, sh / r.bottom); w, h = int(r.right * k), int(r.bottom * k); x, y = (sw - w) // 2, (sh - h) // 2
    else:
        w, h = int(r.right * a.scale), int(r.bottom * a.scale)
        x = a.margin if a.pos[1] == "l" else sw - w - a.margin
        y = a.margin if a.pos[0] == "t" else sh - h - a.margin
    user32.DefWindowProcW.restype = ctypes.c_ssize_t
    user32.CreateWindowExW.restype = wt.HWND
    user32.CreateWindowExW.argtypes = [wt.DWORD, wt.LPCWSTR, wt.LPCWSTR, wt.DWORD, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                                       wt.HWND, wt.HMENU, wt.HINSTANCE, wt.LPVOID]
    wc = WNDCLASS(); wc.lpfnWndProc = ctypes.cast(user32.DefWindowProcW, ctypes.c_void_p).value
    wc.hInstance = kernel32.GetModuleHandleW(None); wc.lpszClassName = "ffxpip"
    wc.hbrBackground = ctypes.windll.gdi32.GetStockObject(4)   # BLACK_BRUSH
    user32.RegisterClassW(ctypes.byref(wc))
    EX = 0x8 | 0x08000000 | 0x80 | 0x20 | 0x80000   # TOPMOST | NOACTIVATE | TOOLWINDOW | TRANSPARENT | LAYERED
    hwnd = user32.CreateWindowExW(EX, "ffxpip", "FFX picture-in-picture", 0x80000000, x, y, w, h, None, None, wc.hInstance, None)   # WS_POPUP
    if not hwnd:
        print("pip: CreateWindowEx failed", kernel32.GetLastError()); return 1
    user32.SetLayeredWindowAttributes(hwnd, 0, 255, 2)
    thumb = wt.HANDLE()
    hr = dwm.DwmRegisterThumbnail(hwnd, src, ctypes.byref(thumb))
    if hr != 0:
        print("pip: DwmRegisterThumbnail failed %08x" % (hr & 0xFFFFFFFF)); return 1
    p = TNP(); p.dwFlags = 0x1 | 0x4 | 0x8 | 0x10
    p.rcDestination = wt.RECT(0, 0, w, h); p.opacity = max(0, min(255, a.opacity)); p.fVisible = True; p.fSourceClientAreaOnly = True
    hr = dwm.DwmUpdateThumbnailProperties(thumb, ctypes.byref(p))
    SWP = 0x1 | 0x2 | 0x10   # NOSIZE | NOMOVE | NOACTIVATE
    user32.SetWindowPos.argtypes = [wt.HWND, wt.HWND, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, wt.UINT]
    user32.ShowWindow(hwnd, 4)   # SW_SHOWNOACTIVATE
    user32.SetWindowPos(hwnd, wt.HWND(-1), 0, 0, 0, 0, SWP)
    print(f"pip: {w}x{h} at {x},{y} (game client {r.right}x{r.bottom}, screen {sw}x{sh}), thumbnail hr {hr}", flush=True)
    msg = wt.MSG(); last = 0.0
    while user32.IsWindow(src):
        while user32.PeekMessageW(ctypes.byref(msg), None, 0, 0, 1):
            user32.TranslateMessage(ctypes.byref(msg)); user32.DispatchMessageW(ctypes.byref(msg))
        if time.time() - last > 2.0:
            user32.SetWindowPos(hwnd, wt.HWND(-1), 0, 0, 0, 0, SWP); last = time.time()   # stay above the host
        time.sleep(0.05)
    dwm.DwmUnregisterThumbnail(thumb); user32.DestroyWindow(hwnd)
    print("pip: game window gone, closed")
    return 0

if __name__ == "__main__":
    sys.exit(main())
