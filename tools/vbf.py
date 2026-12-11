"""Minimal reader for FFX/X-2 HD Remaster .vbf archives (SRYK).

Layout (little endian):
  'SRYK' u32 header_len u64 num_files
  md5[num_files][16]
  entry[num_files] { u32 block_index; u32 block_index2; u64 size; u64 offset; u64 name_off }  (32 bytes)
  u32 name_table_len; char names[name_table_len]  (NUL-terminated)
  u16 block_sizes[...] until header_len  (0 => 65536 raw; == expected => raw; else zlib)
  NOTE: name_table_len counts its own 4-byte field (names = hdr[p+4 : p+len]).

usage: python vbf.py [archive.vbf] [outdir]      (defaults: data/FFX_Data.vbf, ffx-rtx/recon)
       python vbf.py --extract <name substring> [outdir]   (extracts matching files from FFX_Data.vbf)
"""
import struct, sys, os, zlib, collections, json
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import paths

BLOCK = 0x10000

class VBF:
    def __init__(self, path):
        self.path = path
        self.f = open(path, "rb")
        magic, hlen, n = struct.unpack("<4sIQ", self.f.read(16))
        assert magic == b"SRYK", magic
        self.hlen, self.n = hlen, n
        hdr = self.f.read(hlen - 16)
        p = n * 16
        self.entries = []
        for i in range(n):
            bi, bi2, size, off, noff = struct.unpack_from("<IIQQQ", hdr, p + i * 32)
            self.entries.append([bi, bi2, size, off, noff])
        p += n * 32
        (ntl,) = struct.unpack_from("<I", hdr, p)
        names = hdr[p + 4:p + ntl]   # name_table_len includes its own 4-byte field
        p += ntl
        self.block_sizes = struct.unpack_from("<%dH" % ((len(hdr) - p) // 2), hdr, p)
        self.files = {}
        for e in self.entries:
            end = names.index(b"\0", e[4])
            name = names[e[4]:end].decode("utf-8", "replace")
            e.append(name)
            self.files[name] = e

    def read(self, name):
        bi, _, size, off, _, _ = self.files[name]
        out = bytearray()
        self.f.seek(off)
        remaining = size
        b = bi
        while remaining > 0:
            expect = min(BLOCK, remaining)
            cs = self.block_sizes[b]
            if cs == 0:
                cs = BLOCK
            chunk = self.f.read(cs)
            if cs == expect:
                out += chunk
            else:
                out += zlib.decompress(chunk)
            remaining -= expect
            b += 1
        return bytes(out[:size])

def main():
    if len(sys.argv) > 2 and sys.argv[1] == "--extract":
        flt = sys.argv[2]
        outdir = sys.argv[3] if len(sys.argv) > 3 else str(paths.RECON / "extracted")
        v = VBF(str(paths.FFX_VBF))
        hits = sorted(n for n in v.files if flt in n)
        for nm in hits:
            dst = os.path.join(outdir, *nm.split("/"))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, "wb") as fh:
                fh.write(v.read(nm))
        print(f"extracted {len(hits)} files to {outdir}")
        return
    path = sys.argv[1] if len(sys.argv) > 1 else str(paths.FFX_VBF)
    outdir = sys.argv[2] if len(sys.argv) > 2 else str(paths.RECON)
    os.makedirs(outdir, exist_ok=True)
    v = VBF(path)
    names = sorted(v.files)
    with open(os.path.join(outdir, os.path.basename(path) + ".list.tsv"), "w", encoding="utf-8") as fh:
        for nm in names:
            e = v.files[nm]
            fh.write(f"{e[2]}\t{nm}\n")
    print("files:", v.n, "header:", v.hlen, "blocks:", len(v.block_sizes))
    ext = collections.Counter(); extsz = collections.Counter()
    top = collections.Counter(); topsz = collections.Counter()
    for nm in names:
        sz = v.files[nm][2]
        base = nm.rsplit("/", 1)[-1]
        parts = base.split(".")
        e = "." + ".".join(parts[1:]) if len(parts) > 1 else "(none)"
        ext[e] += 1; extsz[e] += sz
        t = "/".join(nm.split("/")[:3])
        top[t] += 1; topsz[t] += sz
    print("\n== by extension (count, total MB) ==")
    for e, c in sorted(ext.items(), key=lambda x: -extsz[x[0]])[:45]:
        print(f"{c:7d} {extsz[e]/1e6:10.1f}  {e}")
    print("\n== by top 3 path levels ==")
    for t, c in sorted(top.items(), key=lambda x: -topsz[x[0]])[:45]:
        print(f"{c:7d} {topsz[t]/1e6:10.1f}  {t}")

if __name__ == "__main__":
    main()
