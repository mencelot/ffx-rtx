"""Watch for the "RTX Remix Crash Report" window of ffxhost.exe and answer it, so scripted runs don't hang.

Rule (C:\\ok\\WINDOWS.md): answer No to any RTX Remix Crash Report dialog. The 1.6.1 runtime also shows an
information-only notice at startup after a crashed (or force-killed) run: "The RTX Remix Runtime crashed last time ...",
whose only button is OK. That one is acknowledged with OK (the user is fine with Remix telemetry, see memory
remix-telemetry). Every answer is appended to runs/actions.log.

    import remixdlg; w = remixdlg.Watcher(); w.start(); ...; w.stop()
"""
import ctypes, ctypes.wintypes as wt, threading, time, datetime, os

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
ENUMPROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
BM_CLICK = 0x00F5
TITLE = "RTX Remix Crash Report"
LOG = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "runs", "actions.log")


def _text(h):
    n = user32.GetWindowTextLengthW(h)
    b = ctypes.create_unicode_buffer(n + 1); user32.GetWindowTextW(h, b, n + 1)
    return b.value


def _cls(h):
    b = ctypes.create_unicode_buffer(128); user32.GetClassNameW(h, b, 128)
    return b.value


def _pid_name(pid):
    h = kernel32.OpenProcess(0x1000, False, pid)   # PROCESS_QUERY_LIMITED_INFORMATION
    if not h: return ""
    try:
        b = ctypes.create_unicode_buffer(520); n = wt.DWORD(520)
        return os.path.basename(b.value).lower() if kernel32.QueryFullProcessImageNameW(h, 0, b, ctypes.byref(n)) else ""
    finally:
        kernel32.CloseHandle(h)


def _log(msg):
    line = "%s  remixdlg: %s" % (datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S"), msg)
    print(line, flush=True)
    try:
        with open(LOG, "a", encoding="utf-8") as f: f.write(line + "\n")
    except OSError:
        pass


_reported = set()


def answer_once():
    """Answer every open crash report window of ffxhost.exe; returns how many were answered."""
    wins = []
    def top(h, _):
        if user32.IsWindowVisible(h) and _text(h) == TITLE:
            pid = wt.DWORD(); user32.GetWindowThreadProcessId(h, ctypes.byref(pid))
            if _pid_name(pid.value) == "ffxhost.exe": wins.append(h)
        return True
    user32.EnumWindows(ENUMPROC(top), 0)
    done = 0
    for w in wins:
        kids = []
        user32.EnumChildWindows(w, ENUMPROC(lambda h, _: kids.append((h, _cls(h), _text(h))) or True), 0)
        buttons = {t.replace("&", "").strip().lower(): h for h, c, t in kids if c == "Button"}
        message = " ".join(t for h, c, t in kids if c == "Static" and t).replace("\r", " ").replace("\n", " ")[:160]
        if "no" in buttons:
            user32.SendMessageW(buttons["no"], BM_CLICK, 0, 0); _log("answered No: " + message); done += 1
        elif set(buttons) == {"ok"} and "crashed last time" in message:
            user32.SendMessageW(buttons["ok"], BM_CLICK, 0, 0); _log("acknowledged notice with OK: " + message); done += 1
        elif w not in _reported:
            _reported.add(w); _log("unrecognised crash report window left open, buttons %s: %s" % (sorted(buttons), message))
    return done


class Watcher:
    def __init__(self, period=1.0):
        self.period = period; self._stop = threading.Event(); self._t = None; self.answered = 0
    def start(self):
        self._t = threading.Thread(target=self._run, daemon=True); self._t.start(); return self
    def _run(self):
        while not self._stop.is_set():
            try: self.answered += answer_once()
            except Exception as e: _log("watcher error %r" % e)
            self._stop.wait(self.period)
    def stop(self):
        self._stop.set()
        if self._t: self._t.join(2)


if __name__ == "__main__":
    print("answered", answer_once())
