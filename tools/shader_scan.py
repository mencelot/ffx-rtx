"""Scan ALL D3D11 shaders in FFX_Data.vbf; aggregate cbuffer layouts and key matrix offsets.
Also dumps struct members of the 'scene' variable once, and per-shader-family VS input signatures.
usage: shader_scan.py [archive.vbf] [outdir]     (defaults: data/FFX_Data.vbf, ffx-rtx/recon/shaders)
"""
import sys, os, struct, collections, json
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import paths
from vbf import VBF
from shader_recon import parse_dxbc, cstr, SHADER_TYPES, SIT, disasm

KEYS = ("World", "WorldView", "WorldViewProjection", "WorldInverse", "WorldViewInverse", "View", "Projection",
        "ViewProjection", "ViewInverse", "BoneTransforms", "scene", "EyePosition", "CameraPosition")

def type_members(r, to, depth=0, base=0, out=None, prefix=""):
    cls, typ, rows, cols, elems, members, moff = struct.unpack_from("<HHHHHHI", r, to)
    out = out if out is not None else []
    if members:
        for m in range(members):
            mn, mt, mo = struct.unpack_from("<III", r, moff + m * 12)
            name = cstr(r, mn)
            mcls, mtyp, mrows, mcols, melems, mmembers, _ = struct.unpack_from("<HHHHHHI", r, mt)
            out.append((base + mo, f"{prefix}{name}", mrows, mcols, melems))
            if mmembers:
                type_members(r, mt, depth + 1, base + mo, out, prefix + name + ".")
    return out

def reflect(r):
    cbc, cbo, bc, bo, minor, major, ptype, flags, creator = struct.unpack_from("<IIIIBBHII", r, 0)
    vsz = 40 if major >= 5 else 24
    binds = []
    for i in range(bc):
        n, t, rt, dim, ns, bp, cnt, fl = struct.unpack_from("<8I", r, bo + i * 32)
        binds.append((cstr(r, n), SIT.get(t, t), bp))
    cbs = []
    for i in range(cbc):
        n, vc, vo, size, fl, t = struct.unpack_from("<6I", r, cbo + i * 24)
        vars_ = []
        for j in range(vc):
            vn, so, vs, vf, to, dv = struct.unpack_from("<6I", r, vo + j * vsz)
            vars_.append((cstr(r, vn), so, vs, bool(vf & 2), to))
        cbs.append((cstr(r, n), size, vars_))
    return SHADER_TYPES.get(ptype, hex(ptype)), f"{major}_{minor}", binds, cbs

def isgn(chunk):
    if not chunk: return []
    n, _ = struct.unpack_from("<II", chunk, 0)
    out = []
    for i in range(n):
        nm, idx, sv, ct, reg, mask = struct.unpack_from("<IIIIIB", chunk, 8 + i * 24)
        out.append(f"{cstr(chunk, nm)}{idx}")
    return out

def main():
    v = VBF(sys.argv[1] if len(sys.argv) > 1 else str(paths.FFX_VBF))
    outdir = sys.argv[2] if len(sys.argv) > 2 else str(paths.SHADERS_OUT)
    os.makedirs(outdir, exist_ok=True)
    names = sorted(n for n in v.files if "/shaders/d3d11/" in n)
    layouts = collections.Counter(); fam_layout = collections.defaultdict(collections.Counter)
    vs_inputs = collections.defaultdict(collections.Counter)
    scene_dumped = False; types = collections.Counter(); total_blobs = 0
    cb_names = collections.Counter()
    for nm in names:
        fam = nm.rsplit("/", 1)[-1].split(".")[0].split("#")[0]
        data = v.read(nm)
        pos = 0
        while True:
            i = data.find(b"DXBC", pos)
            if i < 0: break
            pos = i + 4
            try:
                total = struct.unpack_from("<I", data, i + 24)[0]
                blob = data[i:i + total]
                _, ch = parse_dxbc(blob)
                if "RDEF" not in ch: continue
                st, sm, binds, cbs = reflect(ch["RDEF"])
            except Exception:
                continue
            total_blobs += 1; types[f"{st}_{sm}"] += 1
            for cbn, size, vars_ in cbs:
                cb_names[(st, cbn, size)] += 1
                key = tuple((vn, so) for vn, so, vs, u, to in vars_ if vn in KEYS)
                if key:
                    layouts[(st, cbn, size, key)] += 1
                    fam_layout[fam][(st, cbn, size, key)] += 1
                if not scene_dumped:
                    for vn, so, vs, u, to in vars_:
                        if vn == "scene" and to:
                            mem = type_members(ch["RDEF"], to, base=so)
                            with open(os.path.join(outdir, "scene_struct.txt"), "w") as fh:
                                for off, mn, rr, cc, el in mem:
                                    fh.write(f"+{off:<5} {rr}x{cc}{'['+str(el)+']' if el else ''} {mn}\n")
                            scene_dumped = True
            if st == "vs":
                vs_inputs[fam][" ".join(isgn(ch.get("ISGN")))] += 1
    print("files:", len(names), "blobs:", total_blobs, "types:", dict(types))
    print("\n== cbuffers (stage, name, size): count ==")
    for k, c in cb_names.most_common(40): print(f"  {c:6d}  {k}")
    print("\n== distinct key-matrix layouts ==")
    for (st, cbn, size, key), c in layouts.most_common(30):
        print(f"  {c:6d}  {st} {cbn}({size}): " + ", ".join(f"{a}@{b}" for a, b in key))
    print("\n== per-family VS input signatures ==")
    for fam in sorted(vs_inputs):
        for sig, c in vs_inputs[fam].most_common(4):
            print(f"  {fam:<40} x{c:<4} {sig}")
    print("\nscene struct ->", os.path.join(outdir, "scene_struct.txt") if scene_dumped else "not found")

if __name__ == "__main__":
    main()
