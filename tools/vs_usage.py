"""Group every shader family by which cbuffer variables its vertex shader actually uses.
Separates world-space draws (WVP / World / scene) from screen-space passes (no cbuffer, UvScaleBias...).
usage: vs_usage.py [archive.vbf]
"""
import sys, os, struct, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import paths
from vbf import VBF
from shader_recon import parse_dxbc
from shader_scan import reflect

def main():
    v = VBF(sys.argv[1] if len(sys.argv) > 1 else str(paths.FFX_VBF))
    seen = collections.OrderedDict()
    for nm in sorted(n for n in v.files if "/shaders/d3d11/" in n):
        fam = nm.rsplit("/", 1)[-1].split(".")[0].split("#")[0]
        if fam in seen:
            continue
        d = v.read(nm); pos = 0
        while True:
            i = d.find(b"DXBC", pos)
            if i < 0: break
            pos = i + 4
            tot = struct.unpack_from("<I", d, i + 24)[0]
            try:
                _, ch = parse_dxbc(d[i:i + tot]); st, sm, b, cbs = reflect(ch["RDEF"])
            except Exception:
                continue
            if st != "vs":
                continue
            used = [f"{vn}@{so}" for cbn, size, vs_ in cbs for vn, so, sz, u, to in vs_ if u]
            seen[fam] = " ".join(used) or "(no cbuffer use)"
            break
    groups = collections.defaultdict(list)
    for f, u in seen.items():
        groups[u].append(f)
    for u, fs in sorted(groups.items(), key=lambda x: -len(x[1])):
        print(f"[{len(fs)}] VS uses: {u}\n      {', '.join(fs)}")

if __name__ == "__main__":
    main()
