"""Index of every texture file in the game's archive, with the hash the host gives the texture when the game uploads it.
   python tex_index.py [out.tsv]            (default: recon/tex_index.tsv; reads data/FFX_Data.vbf, about 44,000 files)
   python tex_index.py --check <host tex dir>   after the index exists: how many cached host textures it explains

A texture file (`*.dds.phyre`, PhyreEngine cluster "RYHP"): class table, the asset name ("PS3Data/.../x.dds"), mip count
and width/height, then the instance "PTexture2D\\0<format>\\0", 38 more bytes, then the pixel data of all mips, largest
first, to the end of the file. The host's cache hash is FNV-1a 64 over that pixel data, started at format * 31 + width
(format = the DXGI number), so the index tells which file a texture seen in the game is, and lets maps be made for
textures the game has not shown yet.

Columns: hash, dxgi, format, w, h, mips, bytes, group (first two folders), path. Unreadable files get hash "-" and a note.
The hash runs in C (build/fnv64.dll, built from tools/fnv64.c by tools/build_fnv.ps1): 9.7 GB is too much for Python."""
import sys, struct, ctypes, pathlib, collections, time
import paths, vbf

# format name in the file -> (DXGI format the game creates, bytes per 4x4 block or 0, bytes per pixel or 0)
FORMATS = {"DXT1": (71, 8, 0), "DXT3": (74, 16, 0), "DXT5": (77, 16, 0), "BC5": (83, 16, 0), "BC7": (98, 16, 0),
           "ARGB8": (87, 0, 4), "RGBA8": (28, 0, 4), "L8": (61, 0, 1), "A8": (65, 0, 1), "LA8": (49, 0, 2)}

def chain(blk, bpp, w, h, mips):
    n = 0
    for _ in range(mips):
        n += max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * blk if blk else w * h * bpp
        w, h = max(1, w // 2), max(1, h // 2)
    return n

def parse(b):
    """(format name, w, h, mips, data offset) or a string saying why not."""
    if b[:4] != b"RYHP": return "not a Phyre file"
    first = b.find(b"PTexture2D\x00"); i = b.find(b"PTexture2D\x00", first + 1) if first >= 0 else -1
    if i < 0: return "no texture instance"
    j = b.find(b"\x00", i + 11); name = b[i + 11: j].decode("ascii", "replace"); data = j + 38; size = len(b) - data
    if name not in FORMATS: return "format " + name
    dx, blk, bpp = FORMATS[name]
    gap = b[max(first, i - 400): i]   # width and height are two equal-sized ints in the instance data before the class name
    for o in range(len(gap) - 8, -1, -1):
        w, h = struct.unpack_from("<II", gap, o)
        if not (1 <= w <= 16384 and 1 <= h <= 16384) or (w & (w - 1)) or (h & (h - 1)): continue
        for mips in range(1, 16):
            c = chain(blk, bpp, w, h, mips)
            if c == size: return name, w, h, mips, data
            if c > size or (w >> mips == 0 and h >> mips == 0): break
    return "size not explained (%s, %d bytes)" % (name, size)

def main():
    if len(sys.argv) > 2 and sys.argv[1] == "--check": return check(pathlib.Path(sys.argv[2]))
    out = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else paths.PROJECT / "recon" / "tex_index.tsv"
    lib = ctypes.CDLL(str(paths.PROJECT / "build" / "fnv64.dll")); lib.fnv64.restype = ctypes.c_uint64
    lib.fnv64.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint64]
    names = [l.rstrip("\n").split("\t")[1] for l in open(paths.PROJECT / "recon" / "FFX_Data.vbf.list.tsv", encoding="utf-8", errors="replace")
             if l.rstrip("\n").lower().endswith(".dds.phyre")]
    v = vbf.VBF(str(paths.GAME / "data" / "FFX_Data.vbf")); t0 = time.time(); bad = collections.Counter(); rows = 0
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write("hash\tdxgi\tformat\tw\th\tmips\tbytes\tgroup\tpath\n")
        for n, name in enumerate(names):
            short = name.split("ps3data/", 1)[-1]; group = "/".join(short.split("/")[:2])
            try: b = v.read(name); r = parse(b)
            except Exception as e: r = "read failed: %r" % (e,)
            if isinstance(r, str):
                bad[r.split("(")[0].strip()] += 1; f.write("-\t0\t%s\t0\t0\t0\t0\t%s\t%s\n" % (r, group, short)); continue
            fmt, w, h, mips, off = r; dx = FORMATS[fmt][0]
            hh = lib.fnv64(b[off:], len(b) - off, dx * 31 + w)
            f.write("%016x\t%d\t%s\t%d\t%d\t%d\t%d\t%s\t%s\n" % (hh, dx, fmt, w, h, mips, len(b) - off, group, short)); rows += 1
            if n % 4000 == 0: print("%d / %d files, %.0f s" % (n, len(names), time.time() - t0), flush=True)
    print("done: %d textures indexed, %d not read, %.0f s -> %s" % (rows, sum(bad.values()), time.time() - t0, out), flush=True)
    for k, c in bad.most_common(): print("   %6d  %s" % (c, k))

def check(texdir):
    idx = {}
    for l in open(paths.PROJECT / "recon" / "tex_index.tsv", encoding="utf-8"):
        p = l.rstrip("\n").split("\t")
        if p[0] not in ("hash", "-"): idx.setdefault(p[0], p[8])
    have = [f.stem for f in texdir.glob("*.dds")]; hit = [h for h in have if h in idx]
    print("%d distinct hashes in the index; host cache: %d files, %d found in the index (%.0f %%)" % (len(idx), len(have), len(hit), 100.0 * len(hit) / max(1, len(have))))
    for h in hit[:5]: print("   ", h, idx[h])

if __name__ == "__main__":
    main()
