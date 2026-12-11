"""Extract PhyreEngine D3D11 shaders from FFX_Data.vbf, find DXBC blobs, dump RDEF reflection
(cbuffers/variables/bindings) and full disassembly via d3dcompiler_47.

usage: shader_recon.py <FFX_Data.vbf> <outdir> <substring filter> [max_files]
"""
import sys, os, struct, ctypes, re, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import paths
from vbf import VBF

def cstr(b, off):
    return b[off:b.index(b"\0", off)].decode("latin1")

SHADER_TYPES = {0xFFFE: "vs", 0xFFFF: "ps", 0x4753: "gs", 0x4853: "hs", 0x4453: "ds", 0x4353: "cs"}
SIT = {0: "cbuffer", 1: "tbuffer", 2: "texture", 3: "sampler", 4: "uav_rwtyped", 5: "structured", 6: "uav_rwstructured",
       7: "byteaddress", 8: "uav_rwbyteaddress"}

def parse_dxbc(blob):
    magic, _chk, one, total, nchunks = struct.unpack_from("<4s16sIII", blob, 0)
    offs = struct.unpack_from("<%dI" % nchunks, blob, 32)
    chunks = {}
    for o in offs:
        cc, sz = struct.unpack_from("<4sI", blob, o)
        chunks[cc.decode("latin1")] = blob[o + 8:o + 8 + sz]
    return total, chunks

def rdef(r):
    cbc, cbo, bc, bo, minor, major, ptype, flags, creator = struct.unpack_from("<IIIIBBHII", r, 0)
    out = {"type": SHADER_TYPES.get(ptype, hex(ptype)), "sm": f"{major}_{minor}", "creator": cstr(r, creator),
           "binds": [], "cbs": []}
    for i in range(bc):
        n, t, rt, dim, ns, bp, cnt, fl = struct.unpack_from("<8I", r, bo + i * 32)
        out["binds"].append((cstr(r, n), SIT.get(t, t), bp, cnt))
    vsz = 40 if major >= 5 else 24
    for i in range(cbc):
        n, vc, vo, size, fl, t = struct.unpack_from("<6I", r, cbo + i * 24)
        vars_ = []
        for j in range(vc):
            vn, so, vs, vf, to, dv = struct.unpack_from("<6I", r, vo + j * vsz)
            cls, typ, rows, cols, elems, members = struct.unpack_from("<HHHHHH", r, to) if to else (0,) * 6
            vars_.append((cstr(r, vn), so, vs, bool(vf & 2), rows, cols, elems))
        out["cbs"].append((cstr(r, n), size, vars_))
    return out

def disasm(blob):
    try:
        d3dc = ctypes.WinDLL("d3dcompiler_47.dll")
    except OSError:
        return None
    D3DDisassemble = d3dc.D3DDisassemble
    D3DDisassemble.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint, ctypes.c_char_p, ctypes.POINTER(ctypes.c_void_p)]
    buf = ctypes.create_string_buffer(blob, len(blob))
    out = ctypes.c_void_p()
    hr = D3DDisassemble(buf, len(blob), 0, None, ctypes.byref(out))
    if hr != 0 or not out.value:
        return f"(D3DDisassemble hr={hr & 0xffffffff:#x})"
    vt = ctypes.cast(ctypes.cast(out, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
    GetPtr = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(vt[3])
    GetSize = ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)(vt[4])
    Release = ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(vt[2])
    text = ctypes.string_at(GetPtr(out), GetSize(out)).decode("latin1", "replace")
    Release(out)
    return text

def main():
    # usage: shader_recon.py <name filter> [max_files] [outdir] [archive.vbf]
    flt = sys.argv[1] if len(sys.argv) > 1 else "phyredefaultlitshader"
    maxf = int(sys.argv[2]) if len(sys.argv) > 2 else 3
    outdir = sys.argv[3] if len(sys.argv) > 3 else str(paths.SHADERS_OUT)
    vbf_path = sys.argv[4] if len(sys.argv) > 4 else str(paths.FFX_VBF)
    os.makedirs(outdir, exist_ok=True)
    v = VBF(vbf_path)
    names = sorted(n for n in v.files if "/shaders/d3d11/" in n and flt in n)[:maxf]
    summary = collections.Counter()
    for nm in names:
        data = v.read(nm)
        base = nm.rsplit("/", 1)[-1]
        open(os.path.join(outdir, base), "wb").write(data)
        print("=" * 100)
        print(nm, f"{len(data):,} bytes, magic={data[:4]!r}")
        # strings of interest in the phyre container
        strs = [m.group().decode() for m in re.finditer(rb"[A-Za-z_][A-Za-z0-9_]{3,40}", data)]
        print("  container strings (first 80 unique):", ", ".join(list(dict.fromkeys(strs))[:80]))
        pos = 0; k = 0
        while True:
            i = data.find(b"DXBC", pos)
            if i < 0: break
            total = struct.unpack_from("<I", data, i + 24)[0]
            blob = data[i:i + total]
            pos = i + 4
            try:
                _, chunks = parse_dxbc(blob)
            except Exception as ex:
                continue
            if "RDEF" not in chunks:
                continue
            info = rdef(chunks["RDEF"])
            summary[info["type"]] += 1
            k += 1
            print(f"  -- blob #{k} @{i:#x} size {total} {info['type']}_{info['sm']} ({info['creator']})")
            for b in info["binds"]:
                print(f"     bind {b[1]:<10} slot {b[2]:<2} x{b[3]} {b[0]}")
            for cbn, size, vars_ in info["cbs"]:
                used = [x for x in vars_ if x[3]]
                print(f"     cbuffer {cbn} ({size} B, {len(vars_)} vars, {len(used)} used)")
                for vn, so, vs, u, rows, cols, el in vars_:
                    print(f"        {'*' if u else ' '} +{so:<5} {vs:<4} {rows}x{cols}{'['+str(el)+']' if el else ''} {vn}")
            if k <= 2:
                txt = disasm(blob)
                if txt:
                    fn = os.path.join(outdir, f"{base}.blob{k}.{info['type']}.asm")
                    open(fn, "w").write(txt)
                    print("     disasm ->", fn)
    print("blob type counts:", dict(summary))

if __name__ == "__main__":
    main()
