"""Full-resolution crops of capture replays for several host-arg variants, side by side with the game.
   python cropgrid.py <frame> <x0,y0,x1,y1> "<host args A>" "<host args B>" ... [--tag t] [--scale 2]  -> shots/crop-<tag>.png
   A variant "conf:<rtx.conf line>[;<line>...] | <host args>" also appends rtx.conf lines for that run (restored after);
   "light:<lights.ini line>[;<line>...] | <host args>" replaces host/lights.ini for that run (restored after)."""
import argparse, sys
from PIL import Image, ImageDraw
import paths, replay, remixdlg

def main():
    remixdlg.Watcher().start()
    ap = argparse.ArgumentParser(); ap.add_argument("frame", type=int); ap.add_argument("box"); ap.add_argument("variants", nargs="+")
    ap.add_argument("--tag", default="latest"); ap.add_argument("--scale", type=float, default=1.0); ap.add_argument("--seconds", type=float, default=10)
    a = ap.parse_args()
    box = tuple(int(v) for v in a.box.split(","))
    crops = [("game %d" % a.frame, Image.open(paths.PROJECT / "runs" / f"capture-{a.frame:05d}.bmp").convert("RGB").crop(box))]
    conf = paths.PROJECT / "host" / "rtx.conf"; conf0 = conf.read_text()
    lini = paths.PROJECT / "host" / "lights.ini"; lini0 = lini.read_text()
    for v in a.variants:
        args = v
        try:
            if v.strip().startswith("conf:"):
                c, _, args = v.strip()[5:].partition("|")
                conf.write_text(conf0 + "\n# --- cropgrid.py variant (temporary)\n" + "\n".join(x.strip() for x in c.split(";")) + "\n")
            elif v.strip().startswith("light:"):
                c, _, args = v.strip()[6:].partition("|")
                lini.write_text("# cropgrid.py variant (temporary)\n" + "\n".join(x.strip() for x in c.split(";")) + "\n")
            im = replay.run(a.frame, a.seconds, 400, args.split())
        finally:
            conf.write_text(conf0); lini.write_text(lini0)
        if im: crops.append((v or "(default)", im.convert("RGB").crop(box)))
    W, H = box[2] - box[0], box[3] - box[1]
    sheet = Image.new("RGB", (W * len(crops), H))
    for i, (n, c) in enumerate(crops):
        sheet.paste(c, (W * i, 0)); ImageDraw.Draw(sheet).text((W * i + 4, 4), n, fill=(255, 255, 0))
    if a.scale != 1: sheet = sheet.resize((int(sheet.width * a.scale), int(sheet.height * a.scale)))
    out = paths.PROJECT / "shots" / f"crop-{a.tag}.png"; sheet.save(out); print(out)

if __name__ == "__main__":
    main()
