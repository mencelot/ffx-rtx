"""Find shaders in FFX_Data.vbf by the hook's FNV-1a 64 bytecode hash (hook-shaders.txt) and disassemble them.
   python shader_find.py <hash16> [<hash16> ...] [--name-filter chr]   -> recon/shaders/found/<hash>.asm"""
import os, struct, sys
import paths
from vbf import VBF
from shader_recon import disasm

def fnv(b):
    h = 1469598103934665603
    for x in b:
        h ^= x; h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h

def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    flt = sys.argv[sys.argv.index("--name-filter") + 1] if "--name-filter" in sys.argv else ""
    want = {int(h, 16) for h in args if h != flt}
    out = os.path.join(str(paths.RECON), "shaders", "found"); os.makedirs(out, exist_ok=True)
    v = VBF(str(paths.FFX_VBF))
    names = sorted(n for n in v.files if "/shaders/d3d11/" in n and flt in n)
    for nm in names:
        data = v.read(nm); pos = 0
        while want:
            i = data.find(b"DXBC", pos)
            if i < 0: break
            total = struct.unpack_from("<I", data, i + 24)[0]; pos = i + 4
            blob = data[i:i + total]
            if len(blob) != total: continue
            h = fnv(blob)
            if h in want:
                p = os.path.join(out, f"{h:016x}.asm")
                open(p, "w").write(f"// {nm} @ {i:#x}\n" + disasm(blob))
                print(f"{h:016x} found in {nm} -> {p}"); want.discard(h)
        if not want: break
    for h in want: print(f"{h:016x} not found")

if __name__ == "__main__":
    main()
