"""Pictures of every surface texture in the game's archive, named by the host's hash, in the order the maps should be made.
   python tex_export.py <out dir> [--list-only]

Reads recon/tex_index.tsv (tools/tex_index.py) and the archive. Chooses the textures that can be on scenery or characters:
folders map/, btlmap/, chr/, event/, without 2D backdrops (/2d/), fonts (/font/) and textures under 64 pixels. One
picture per distinct hash (many files repeat across maps). Writes <out>/src/<hash>.png (top mip, RGBA) and <out>/todo.tsv:
hash, priority, w, h, format, group, files, path. Priority: 0 = already seen in the game (host/tex or pbr/src), then the
areas in roughly the order of the story, characters after the first areas, swap frames of animated textures last.
A picture that exists is not written again."""
import sys, os, io, struct, pathlib, collections, time
from multiprocessing import Pool
import paths

AREAS = ("znkd cdsp bjyt slik bsil bsvr bsyt ssbt klyt ptkl kino luca mihn genk djyt swin guad kami maca mcfr mcyt lchb "
         "bika azit hiku bvyt nagi mtgz dome zkrn sins stbv lmyt").split()
FOURCC = {"DXT1": b"DXT1", "DXT3": b"DXT3", "DXT5": b"DXT5"}

def wanted(path, w, h):
    return path.startswith(("map/", "btlmap/", "chr/", "event/")) and "/2d/" not in path and "/font/" not in path and max(w, h) >= 64

def priority(path, seen):
    if seen: return 0
    p = path.split("/")
    if "/texswap/" in path: return 900
    if p[0] == "chr": return 35 if p[1] in ("pc", "wep", "sum") else 45
    if p[0] == "event": return 55
    area = p[1] if len(p) > 1 else ""
    base = (AREAS.index(area) * 10 + 10) if area in AREAS else 500
    return base + (5 if p[0] == "btlmap" else 0)

_v = None
def export(job):
    global _v
    import vbf
    from PIL import Image
    import numpy as np
    hh, path, fmt, w, h, out = job
    png = os.path.join(out, hh + ".png")
    if os.path.exists(png): return 0
    try:
        if _v is None: _v = vbf.VBF(str(paths.GAME / "data" / "FFX_Data.vbf"))
        b = _v.read("ffx_data/gamedata/ps3data/" + path)
        first = b.find(b"PTexture2D\x00"); i = b.find(b"PTexture2D\x00", first + 1); data = b.find(b"\x00", i + 11) + 38
        if fmt in FOURCC:
            size = max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * (8 if fmt == "DXT1" else 16)
            hdr = (b"DDS " + struct.pack("<7I", 124, 0x1007 | 0x80000, h, w, size, 0, 1) + b"\0" * 44 +
                   struct.pack("<2I", 32, 4) + FOURCC[fmt] + b"\0" * 20 + struct.pack("<I", 0x1000) + b"\0" * 16)
            im = Image.open(io.BytesIO(hdr + b[data: data + size])).convert("RGBA")
        elif fmt == "ARGB8":
            a = np.frombuffer(b, np.uint8, w * h * 4, data).reshape(h, w, 4)[:, :, [2, 1, 0, 3]]; im = Image.fromarray(a.copy(), "RGBA")
        else: return -1
        im.save(png + ".tmp", "PNG", compress_level=1); os.replace(png + ".tmp", png); return 1
    except Exception as e:
        print("FAILED", hh, path, e, flush=True); return -1

def main():
    out = pathlib.Path(sys.argv[1]); src = out / "src"; src.mkdir(parents=True, exist_ok=True)
    seen = {f.stem for f in (paths.PROJECT / "host" / "tex").glob("*.dds")} | {f.stem for f in (paths.PROJECT / "pbr" / "src").glob("*.png")}
    first = {}; count = collections.Counter()
    for l in open(paths.PROJECT / "recon" / "tex_index.tsv", encoding="utf-8"):
        p = l.rstrip("\n").split("\t")
        if p[0] in ("hash", "-"): continue
        if not wanted(p[8], int(p[3]), int(p[4])): continue
        count[p[0]] += 1
        if p[0] not in first or ("/texswap/" in first[p[0]][8] and "/texswap/" not in p[8]): first[p[0]] = p
    rows = sorted(((priority(p[8], h in seen), p[8], h, p) for h, p in first.items()))
    with open(out / "todo.tsv", "w", encoding="utf-8", newline="\n") as f:
        f.write("hash\tpriority\tw\th\tformat\tgroup\tfiles\tpath\n")
        for pr, _, h, p in rows: f.write("%s\t%d\t%s\t%s\t%s\t%s\t%d\t%s\n" % (h, pr, p[3], p[4], p[2], p[7], count[h], p[8]))
    by = collections.Counter((pr // 100 * 100 if pr >= 100 else pr) for pr, _, _, _ in rows)
    print("%d textures chosen; by priority band: %s" % (len(rows), sorted(by.items())), flush=True)
    if "--list-only" in sys.argv: return
    t0 = time.time(); made = bad = 0
    with Pool(10) as pool:
        for n, r in enumerate(pool.imap(export, [(h, p[8], p[2], int(p[3]), int(p[4]), str(src)) for _, _, h, p in rows], chunksize=16)):
            made += r == 1; bad += r == -1
            if n % 2000 == 0: print("%d / %d, %.0f s" % (n, len(rows), time.time() - t0), flush=True)
    print("done: %d written, %d failed, %d already there, %.0f s" % (made, bad, len(rows) - made - bad, time.time() - t0), flush=True)

if __name__ == "__main__":
    main()
