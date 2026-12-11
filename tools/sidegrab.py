"""Grab the Remix window and the game's own window in compare mode (show.py --side) for a look comparison.
   python sidegrab.py TAG [--keep AREA]            one pair -> shots/grab/TAG.png (half size, Remix left, game right);
                                                   --keep also saves the full-size pair under shots/AREA/
   python sidegrab.py TAG --burst 60 [--step 0.4]  a pair every STEP seconds for 60 s -> shots/grab/TAG-sheet.png (one row per
                                                   pair), mean brightness of both sides printed per pair
"""
import argparse, datetime, time
from PIL import Image, ImageDraw, ImageGrab, ImageStat
import ffxctl, paths

def windows():
    hw = ffxctl.user32.FindWindowW("ffxhost", None); gw = ffxctl.game_window()
    return (ffxctl.client_rect_screen(hw) if hw else None), (ffxctl.client_rect_screen(gw[0]) if gw else None)

def grab(rect):
    return ImageGrab.grab(bbox=rect, all_screens=True).convert("RGB") if rect else None

def level(im):
    return sum(ImageStat.Stat(im.resize((64, 36))).mean) / 765 if im else float("nan")

def main():
    ap = argparse.ArgumentParser(); ap.add_argument("tag"); ap.add_argument("--keep", default=""); ap.add_argument("--scale", type=float, default=0.5)
    ap.add_argument("--burst", type=float, default=0); ap.add_argument("--step", type=float, default=0.4)
    a = ap.parse_args()
    out = paths.PROJECT / "shots" / "grab"; out.mkdir(parents=True, exist_ok=True)
    rr, gr = windows()
    if not a.burst:
        r, g = grab(rr), grab(gr)
        W, H = int(1920 * a.scale), int(1080 * a.scale)
        sheet = Image.new("RGB", (2 * W, H), (40, 0, 0))
        for i, im in enumerate((r, g)):
            if im: sheet.paste(im.resize((W, H)), (i * W, 0))
        sheet.save(out / f"{a.tag}.png")
        print(out / f"{a.tag}.png", f"| remix {level(r):.3f} | game {level(g):.3f}")
        if a.keep:
            d = paths.PROJECT / "shots" / a.keep; d.mkdir(parents=True, exist_ok=True)
            ts = datetime.datetime.now().strftime("%H%M%S")
            if r: r.save(d / f"{ts}-{a.tag}-remix.png")
            if g: g.save(d / f"{ts}-{a.tag}-game.png")
            sheet.save(d / f"{ts}-{a.tag}-side.png"); print("kept in", d)
        return
    rows = []; t0 = time.time()
    while time.time() - t0 < a.burst:
        t = time.time() - t0
        r, g = grab(rr), grab(gr)
        print(f"{len(rows):3d} t={t:5.1f}s remix {level(r):.3f} game {level(g):.3f}", flush=True)
        rows.append((t, r.resize((480, 270)) if r else None, g.resize((480, 270)) if g else None))
        time.sleep(max(0, a.step - (time.time() - t0 - t)))
    sheet = Image.new("RGB", (960, 270 * len(rows))); d = ImageDraw.Draw(sheet)
    for k, (t, r, g) in enumerate(rows):
        if r: sheet.paste(r, (0, k * 270))
        if g: sheet.paste(g, (480, k * 270))
        d.text((4, k * 270 + 4), f"{k} t={t:.1f}", fill=(255, 255, 0))
    sheet.save(out / f"{a.tag}-sheet.png"); print(out / f"{a.tag}-sheet.png")

if __name__ == "__main__":
    main()
