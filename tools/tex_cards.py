"""One small picture ("card") per texture for the material classification, numbered in the order of todo.tsv.
   python tex_cards.py <pbr/all dir>

Writes <dir>/cards/NNNNN.jpg: the texture fitted into 512 x 512, a caption under it (file name, folder, size) because
names like znkd06_stone_03 are a hint, and <dir>/cards/index.tsv (number, hash, path). Character textures with
transparent parts are shown over a checkerboard (hair cards make no sense without their cut-out); scenery textures are
shown without their alpha channel, which is often not transparency. A card that exists is not written again."""
import sys, os, pathlib
from multiprocessing import Pool

def card(job):
    from PIL import Image, ImageDraw, ImageFont
    n, hh, path, w, h, src, out = job
    dst = os.path.join(out, "%05d.jpg" % n)
    if os.path.exists(dst): return 0
    try:
        im = Image.open(os.path.join(src, hh + ".png")).convert("RGBA")
        k = 512 / max(im.size); size = (max(1, round(im.size[0] * k)), max(1, round(im.size[1] * k)))
        im = im.resize(size, Image.LANCZOS if k < 1 else Image.BICUBIC)
        if path.startswith("chr/") and im.getchannel("A").getextrema()[0] < 250:
            bg = Image.new("RGBA", size, (120, 120, 120, 255)); d = ImageDraw.Draw(bg)
            for y in range(0, size[1], 16):
                for x in range(0, size[0], 16):
                    if (x // 16 + y // 16) % 2: d.rectangle([x, y, x + 15, y + 15], fill=(160, 160, 160, 255))
            im = Image.alpha_composite(bg, im)
        sheet = Image.new("RGB", (512, 512 + 44), (24, 24, 24)); sheet.paste(im.convert("RGB"), ((512 - size[0]) // 2, (512 - size[1]) // 2))
        d = ImageDraw.Draw(sheet)
        try: font = ImageFont.truetype("arial.ttf", 15)
        except Exception: font = ImageFont.load_default()
        parts = path.split("/"); name = parts[-1].replace(".dds.phyre", ""); folder = "/".join(p for p in parts[:-1] if p not in ("tex", "d3d11"))
        d.text((6, 514), name[:62], fill=(255, 230, 90), font=font); d.text((6, 534), "%s   %sx%s" % (folder[:48], w, h), fill=(200, 200, 200), font=font)
        sheet.save(dst + ".tmp", "JPEG", quality=85); os.replace(dst + ".tmp", dst); return 1
    except Exception as e:
        print("FAILED", n, hh, e, flush=True); return -1

def main():
    root = pathlib.Path(sys.argv[1]); out = root / "cards"; out.mkdir(exist_ok=True)
    rows = [l.rstrip("\n").split("\t") for l in open(root / "todo.tsv", encoding="utf-8")][1:]
    with open(out / "index.tsv", "w", encoding="utf-8", newline="\n") as f:
        f.write("number\thash\tpriority\tpath\n")
        for n, r in enumerate(rows): f.write("%05d\t%s\t%s\t%s\n" % (n, r[0], r[1], r[7]))
    with Pool(10) as pool:
        res = list(pool.imap(card, [(n, r[0], r[7], r[2], r[3], str(root / "src"), str(out)) for n, r in enumerate(rows)], chunksize=32))
    print("cards: %d written, %d failed, %d already there" % (res.count(1), res.count(-1), res.count(0)))

if __name__ == "__main__":
    main()
