"""Lighting / tonemapping variants side by side.
   python tune.py variants.txt [--frames 1000,1350] [--tag x]
variants.txt: blocks separated by lines '== <name>'; inside a block, lines 'conf <rtx option line>' are appended to
host/rtx.conf, 'args <host args>' go to ffxhost, every other non-empty line is a lights.ini line. A block without light
lines keeps the current lights.ini. rtx.conf and lights.ini are restored afterwards. Output: shots/tune-<tag>.png"""
import argparse, shutil
from PIL import Image, ImageDraw
import paths, replay, remixdlg
HOST = paths.PROJECT / "host"
def parse(path):
    blocks, cur = [], None
    for line in open(path, encoding="utf-8"):
        s = line.rstrip("\n")
        if s.startswith("=="): cur = dict(name=s[2:].strip(), conf=[], args=[], lights=[]); blocks.append(cur); continue
        if cur is None or not s.strip() or s.strip().startswith("#"): continue
        if s.startswith("conf "): cur["conf"].append(s[5:])
        elif s.startswith("args "): cur["args"] += s[5:].split()
        else: cur["lights"].append(s)
    return blocks
def main():
    remixdlg.Watcher().start()   # answers Remix crash report windows (No; OK on the 'crashed last time' notice)
    ap = argparse.ArgumentParser(); ap.add_argument("variants"); ap.add_argument("--frames", default="1000,1350"); ap.add_argument("--tag", default="latest")
    ap.add_argument("--shot-frame", type=int, default=600); ap.add_argument("--seconds", type=float, default=13)
    a = ap.parse_args()
    frames = [int(f) for f in a.frames.split(",")]; blocks = parse(a.variants)
    conf, lights = HOST / "rtx.conf", HOST / "lights.ini"
    conf0, lights0 = conf.read_text(), lights.read_text() if lights.exists() else None
    W, H = 480, 270
    sheet = Image.new("RGB", (W * (len(blocks) + 1), H * len(frames)), (20, 20, 20)); dr = ImageDraw.Draw(sheet)
    try:
        for r, f in enumerate(frames):
            sheet.paste(Image.open(paths.PROJECT / "runs" / f"capture-{f:05d}.bmp").convert("RGB").resize((W, H)), (0, r * H)); dr.text((4, r * H + 3), f"game {f}", fill=(255, 255, 0))
        for c, b in enumerate(blocks, 1):
            conf.write_text(conf0 + "\n# --- tune.py variant (temporary)\n" + "\n".join(b["conf"]) + "\n")
            lights.write_text("\n".join(b["lights"]) + "\n" if b["lights"] else (lights0 or ""))
            for r, f in enumerate(frames):
                img = replay.run(f, a.seconds, a.shot_frame, b["args"])
                if img: sheet.paste(img.convert("RGB").resize((W, H)), (c * W, r * H))
                dr.text((c * W + 4, r * H + 3), b["name"], fill=(255, 255, 0))
    finally:
        conf.write_text(conf0)
        if lights0 is not None: lights.write_text(lights0)
    out = paths.PROJECT / "shots" / f"tune-{a.tag}.png"; sheet.save(out); print(out)
if __name__ == "__main__":
    main()
