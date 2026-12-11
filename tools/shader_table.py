r"""shader_table: read every D3D11 shader of FINAL FANTASY X offline and write the translation table.

    python shader_table.py [--no-captures] [--no-overlay] [--all-disasm]

Sources, all read-only (the game does not have to run):
  * data/FFX_Data.vbf, every file under .../shaders/d3d11/ (PhyreEngine clusters). The cluster's class descriptors and
    instance lists give the effect name, the material switches, the scene render passes, every shader pass with its
    rasterizer / depth / blend state, and the compiled programs; the packed fixups say which pass uses which program.
  * FFX.exe: the HD menu layer's programs are embedded in the executable as plain DXBC.
  * the Steam client's gameoverlayrenderer.dll (optional): the overlay's own programs show up in the hook's shader log.
  * runs/*.ffxc (optional): the blend state each program was actually drawn with, as evidence next to the file state.

Programs are identified by the FNV-1a 64 hash of their bytecode, the same hash the hook logs.

Outputs (recon/):
    shader_table.tsv        one row per distinct shader program (machine readable)
    shader_table.md         the readable summary
    shaders/table/*.asm     disassembly of the effect, 2D, post, executable and overlay programs (never tracked in git)

The colour formulas are derived by evaluating the disassembly symbolically (straight-line code and if/else); they are a
reading aid, the .asm file is the reference.
"""
import argparse, collections, ctypes, os, re, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import paths
from vbf import VBF

# ============================================================================================== hashing, DXBC
def fnv64(b):
    h = 1469598103934665603
    for x in b:
        h ^= x; h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h

def cstr(b, off):
    return b[off:b.index(b"\0", off)].decode("latin1")

SHADER_TYPES = {0xFFFE: "vs", 0xFFFF: "ps", 0x4753: "gs", 0x4853: "hs", 0x4453: "ds", 0x4353: "cs"}
SIT = {0: "cbuffer", 1: "tbuffer", 2: "texture", 3: "sampler"}

def find_dxbc(d):
    """Every DXBC container in a byte string: (offset, blob)."""
    pos = 0
    while True:
        i = d.find(b"DXBC", pos)
        if i < 0: return
        if i + 32 <= len(d):
            one, total = struct.unpack_from("<II", d, i + 20)
            if one == 1 and 32 <= total <= len(d) - i:
                yield i, d[i:i + total]; pos = i + total; continue
        pos = i + 4

def dxbc_chunks(blob):
    n = struct.unpack_from("<I", blob, 28)[0]
    out = {}
    for o in struct.unpack_from("<%dI" % n, blob, 32):
        cc, sz = struct.unpack_from("<4sI", blob, o)
        out[cc.decode("latin1")] = blob[o + 8:o + 8 + sz]
    return out

def signature(chunk):
    """ISGN / OSGN -> [(semantic + index, register, mask)]"""
    if not chunk: return []
    n = struct.unpack_from("<I", chunk, 0)[0]
    out = []
    for i in range(n):
        nm, idx, sv, ct, reg, mask = struct.unpack_from("<IIIIIB", chunk, 8 + i * 24)
        out.append((f"{cstr(chunk, nm)}{idx}", reg, mask))
    return out

def struct_members(r, to):
    """Members of a struct-typed constant: [(name, offset, size, is matrix)]"""
    cls, _typ, rows, cols, _elems, nmem, moff = struct.unpack_from("<6HI", r, to)
    out = []
    for i in range(nmem):
        nm, mto, mo = struct.unpack_from("<3I", r, moff + 12 * i)
        mcls, _t, mrows, mcols = struct.unpack_from("<4H", r, mto)
        out.append((cstr(r, nm), mo, mrows * 16 if mcls in (2, 3) else mcols * 4, mcls in (2, 3)))
    return out

def reflect(r):
    """RDEF -> stage, binds [(name, kind, slot)], cbuffers [(name, size, [(var, offset, size, used, struct members)])]"""
    cbc, cbo, bc, bo, minor, major, ptype, flags, creator = struct.unpack_from("<IIIIBBHII", r, 0)
    vsz = 40 if major >= 5 else 24
    binds = []
    for i in range(bc):
        n, t, rt, dim, ns, bp, cnt, fl = struct.unpack_from("<8I", r, bo + i * 32)
        binds.append((cstr(r, n), SIT.get(t, str(t)), bp))
    cbs = []
    for i in range(cbc):
        n, vc, vo, size, fl, t = struct.unpack_from("<6I", r, cbo + i * 24)
        vars_ = []
        for j in range(vc):
            vn, so, vs, vf, to, dv = struct.unpack_from("<6I", r, vo + j * vsz)
            vars_.append((cstr(r, vn), so, vs, bool(vf & 2), struct_members(r, to)))
        cbs.append((cstr(r, n), size, vars_))
    return SHADER_TYPES.get(ptype, hex(ptype)), binds, cbs

_d3dc = None
def disasm(blob):
    global _d3dc
    if _d3dc is None:
        try: _d3dc = ctypes.WinDLL("d3dcompiler_47.dll")
        except OSError: _d3dc = False
    if not _d3dc: return None
    f = _d3dc.D3DDisassemble
    f.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint, ctypes.c_char_p, ctypes.POINTER(ctypes.c_void_p)]
    buf = ctypes.create_string_buffer(blob, len(blob)); out = ctypes.c_void_p()
    if f(buf, len(blob), 0, None, ctypes.byref(out)) != 0 or not out.value: return None
    vt = ctypes.cast(ctypes.cast(out, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
    get_ptr = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(vt[3])
    get_size = ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)(vt[4])
    release = ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(vt[2])
    text = ctypes.string_at(get_ptr(out), get_size(out)).decode("latin1", "replace").rstrip("\0")
    release(out)
    return text

def program_info(blob):
    ch = dxbc_chunks(blob)
    stage, binds, cbs = reflect(ch["RDEF"])
    return dict(stage=stage, size=len(blob), isgn=signature(ch.get("ISGN")), osgn=signature(ch.get("OSGN")), binds=binds, cbs=cbs,
                inputs=[s for s, _r, _m in signature(ch.get("ISGN"))],
                textures=[f"{n}:t{s}" for n, k, s in binds if k == "texture"], samplers=[f"{n}:s{s}" for n, k, s in binds if k == "sampler"],
                cb=[f"{n}({sz})" for n, sz, _v in cbs], used=[f"{v}@{o}" for _cb, _sz, vars_ in cbs for v, o, _s, u, _m in vars_ if u])

# ============================================================================================== PhyreEngine cluster
BLEND = {1: "ZERO", 2: "ONE", 3: "SRC_COLOR", 4: "INV_SRC_COLOR", 5: "SRC_ALPHA", 6: "INV_SRC_ALPHA", 7: "DEST_ALPHA",
         8: "INV_DEST_ALPHA", 9: "DEST_COLOR", 10: "INV_DEST_COLOR", 11: "SRC_ALPHA_SAT", 14: "BLEND_FACTOR", 15: "INV_BLEND_FACTOR"}
BLENDOP = {1: "ADD", 2: "SUBTRACT", 3: "REV_SUBTRACT", 4: "MIN", 5: "MAX"}
CMP = {1: "NEVER", 2: "LESS", 3: "EQUAL", 4: "LESS_EQUAL", 5: "GREATER", 6: "NOT_EQUAL", 7: "GREATER_EQUAL", 8: "ALWAYS"}
CULL = {1: "NONE", 2: "FRONT", 3: "BACK"}

def enc_varint(v):
    out = bytearray()
    while True:
        b = v & 0x7F; v >>= 7
        if v: out.append(b | 0x80)
        else: out.append(b); return bytes(out)

def dec_varints(b, i, n):
    vals = []
    for _ in range(n):
        v = 0; sh = 0
        while True:
            if i >= len(b): return None
            c = b[i]; i += 1; v |= (c & 0x7F) << sh; sh += 7
            if not c & 0x80: break
        vals.append(v)
    return vals

class Cluster:
    """One .phyre file: header, packed namespace (types, classes, members), instance lists, fixups."""
    HDR = ("marker size nsSize platform instLists arrFixSize arrFixCount ptrFixSize ptrFixCount ptrArrFixSize ptrArrFixCount "
           "ptrsInArrays userFixCount userFixDataSize totalDataSize hdrClassInst hdrClassChild physics").split()
    def __init__(self, d):
        self.d = d
        if d[:4] != b"RYHP": raise ValueError("not a PhyreEngine cluster")
        self.hdr = dict(zip(self.HDR, struct.unpack_from("<18I", d, 0)))
        p = self.hdr["size"]
        magic, ns, nT, nC, nM, _strSize, _dc, _ds = struct.unpack_from("<8I", d, p)
        if magic != 0x01020304: raise ValueError("unexpected namespace marker")
        tp = p + 32; cp = tp + 4 * nT; mp = cp + 36 * nC; self.sp = mp + 24 * nM
        self.types = [self._s(o) for o in struct.unpack_from(f"<{nT}I", d, tp)]
        self.classes = []; self.member_index = {}; mi = 0
        for i in range(nC):
            sup, sz, nm, mc, _ofp, _otb, _otbab, _fl, _dbo = struct.unpack_from("<9I", d, cp + 36 * i)
            cname = self._s(nm); mem = {}
            for j in range(mc):
                mn, mt, mo, ms, mf, mfa = struct.unpack_from("<6I", d, mp + 24 * (mi + j))
                mem[self._s(mn)] = (mo, ms, mt, mf, mfa); self.member_index[(cname, self._s(mn))] = mi + j
            mi += mc
            self.classes.append(dict(name=cname, sup=sup, size=sz & 0x0FFFFFFF, mem=mem))
        self.by_name = {c["name"]: c for c in self.classes}
        ip = p + ns; off = ip + 36 * self.hdr["instLists"]
        self.lists = {}; self.list_index = {}
        for i in range(self.hdr["instLists"]):
            cid, cnt, size, osz, _asz, _pia, _afc, _pfc, _pafc = struct.unpack_from("<9I", d, ip + 36 * i)
            c = self.classes[cid - 1]
            self.lists[c["name"]] = dict(cls=c, count=cnt, off=off, objs=osz, size=size); self.list_index[c["name"]] = i
            off += size
        # user fixups: strings that name engine objects (render pass types, stream render types, class names)
        ud = d[off:off + self.hdr["userFixDataSize"]]; up = off + self.hdr["userFixDataSize"]
        self.user = []
        for i in range(self.hdr["userFixCount"]):
            t, n, o = struct.unpack_from("<3I", d, up + 12 * i)
            self.user.append((self.type_name(t), ud[o:o + n].rstrip(b"\0").decode("latin1")))
        self.fixups = d[up + 12 * self.hdr["userFixCount"]:]          # object links, then the packed array / pointer fixups
    def _s(self, off): return cstr(self.d, self.sp + off)
    def type_name(self, t): return self.types[t] if t < len(self.types) else self.classes[t - len(self.types) - 1]["name"]
    def count(self, cls): return self.lists[cls]["count"] if cls in self.lists else 0
    def member(self, cls, name):
        """Offset of a member, searching the class and its base classes."""
        c = self.by_name[cls]
        while True:
            if name in c["mem"]: return c["mem"][name][0]
            if not c["sup"]: raise KeyError(f"{cls}.{name}")
            c = self.classes[c["sup"] - 1]
    def objects(self, cls):
        L = self.lists.get(cls)
        if not L or not L["count"]: return []
        n = L["cls"]["size"]; pad = L["objs"] // L["count"]
        return [self.d[L["off"] + i * pad:L["off"] + i * pad + n] for i in range(L["count"])]
    def arrays(self, cls):
        L = self.lists.get(cls)
        return self.d[L["off"] + L["objs"]:L["off"] + L["size"]] if L else b""
    def strings(self, cls):
        return [s.decode("latin1") for s in self.arrays(cls).split(b"\0") if s]
    def blobs(self, cls):
        return [b for _o, b in find_dxbc(self.arrays(cls))]
    def run(self, base, code, target, n, pairs, ok):
        """One packed fixup run for a member of all n objects of an instance list -> a value per object (None: no link).
        base: 0x68 user fixup, 0x70 array (start, count), 0x78 pointer; code: member index * 2, or member offset * 2 + 1;
        flag bit 2: a bit mask of the objects that have a link comes first; flag bit 0: values are grouped as
        (objects in the group, value, bit mask of those objects)."""
        fx = self.fixups; nb = (n + 7) // 8; width = 2 if pairs else 1
        bits = lambda m: [i for i in range(n) if m[i >> 3] >> (i & 7) & 1]
        for flags in (base, base | 1, base | 4, base | 5):
            prefix = bytes([flags]) + enc_varint(code) + target; pos = 0
            while True:
                i = fx.find(prefix, pos)
                if i < 0: break
                pos = i + 1; q = i + len(prefix); out = [None] * n
                present = list(range(n))
                if flags & 4:
                    if q + nb > len(fx): continue
                    present = bits(fx[q:q + nb]); q += nb
                if flags & 1:
                    left = set(present); good = bool(left)
                    while left and good:
                        v = dec_varints(fx, q, 1 + width)
                        if v is None: good = False; break
                        q += sum(len(enc_varint(x)) for x in v)
                        objs = bits(fx[q:q + nb]) if q + nb <= len(fx) else []; q += nb
                        if len(objs) != v[0] or not set(objs) <= left: good = False; break
                        for o in objs: out[o] = tuple(v[1:]) if pairs else v[1]
                        left -= set(objs)
                    if not good: continue
                else:
                    v = dec_varints(fx, q, width * len(present))
                    if v is None: continue
                    for k, o in enumerate(present): out[o] = (v[2 * k], v[2 * k + 1]) if pairs else v[k]
                if present and all(ok(out[o]) for o in present): return out
        return None

def pass_states(cl):
    """Every PShaderPass: rasterizer, depth and blend state as stored in the file."""
    if "PShaderPass" not in cl.lists: return []
    so = cl.member("PShaderPassD3D11", "m_state")
    ro = so + cl.member("PShaderPassStateD3D11", "m_rasterDesc"); do = so + cl.member("PShaderPassStateD3D11", "m_depthDesc")
    bo = so + cl.member("PShaderPassStateD3D11", "m_blendDesc"); sr = so + cl.member("PShaderPassStateD3D11", "m_stencilRef")
    M = lambda c, n: cl.by_name[c]["mem"][n][0]
    rt = bo + M("CD3D11_BLEND_DESC", "RenderTarget")
    out = []
    for o in cl.objects("PShaderPass"):
        u = lambda off: struct.unpack_from("<I", o, off)[0]
        R = lambda n: u(rt + M("D3D11_RENDER_TARGET_BLEND_DESC", n))
        out.append(dict(
            cull=CULL.get(u(ro + M("CD3D11_RASTERIZER_DESC", "CullMode")), "?"),
            depth=bool(u(do + M("CD3D11_DEPTH_STENCIL_DESC", "DepthEnable"))),
            zwrite=bool(u(do + M("CD3D11_DEPTH_STENCIL_DESC", "DepthWriteMask"))),
            zfunc=CMP.get(u(do + M("CD3D11_DEPTH_STENCIL_DESC", "DepthFunc")), "?"),
            stencil=bool(u(do + M("CD3D11_DEPTH_STENCIL_DESC", "StencilEnable"))),
            a2c=bool(u(bo + M("CD3D11_BLEND_DESC", "AlphaToCoverageEnable"))),
            blend=bool(R("BlendEnable")), src=BLEND.get(R("SrcBlend"), "?"), dst=BLEND.get(R("DestBlend"), "?"), op=BLENDOP.get(R("BlendOp"), "?"),
            srcA=BLEND.get(R("SrcBlendAlpha"), "?"), dstA=BLEND.get(R("DestBlendAlpha"), "?"), opA=BLENDOP.get(R("BlendOpAlpha"), "?"),
            mask=o[rt + M("D3D11_RENDER_TARGET_BLEND_DESC", "RenderTargetWriteMask")], stencilRef=o[sr]))
    return out

def blend_text(st, alpha=True):
    if not st["blend"]: return "opaque"
    s = f"{st['src']}/{st['dst']}" + ("" if st["op"] == "ADD" else f" {st['op']}")
    if alpha and (st["srcA"], st["dstA"], st["opA"]) != ("ONE", "ZERO", "ADD"):
        s += f" (alpha {st['srcA']}/{st['dstA']}" + ("" if st["opA"] == "ADD" else f" {st['opA']}") + ")"
    return s
def depth_text(st):
    if not st["depth"]: return "no depth test"
    return f"z {st['zfunc']}" + (", z write" if st["zwrite"] else ", no z write")
def state_text(st):
    return (f"{blend_text(st)}; {depth_text(st)}; cull {st['cull']}" + ("" if st["mask"] == 15 else f"; write mask {st['mask']:x}")
            + ("; stencil" if st["stencil"] else "") + ("; alpha to coverage" if st["a2c"] else ""))

def pass_links(cl, n_vs, n_ps):
    """Which scene render pass type, vertex program and fragment program each PShaderPass uses (from the packed fixups).
    -> (type names per pass, vs index per pass, ps index per pass, note); an index is None where the pass has no program."""
    n_scene, n_shader, n_pass = cl.count("PSceneRenderPass"), cl.count("PShader"), cl.count("PShaderPass")
    li = cl.list_index; note = []
    names = [s for t, s in cl.user if t == "PSceneRenderPassType"]
    stype = None
    if n_scene:                                        # scene render pass -> type name (user fixup index + 1)
        key = cl.member_index.get(("PSceneRenderPass", "m_passType"))
        v = cl.run(0x68, 2 * key, b"\x00", n_scene, False,
                   lambda x: 1 <= x <= len(cl.user) and cl.user[x - 1][0] == "PSceneRenderPassType") if key is not None else None
        if v: stype = [cl.user[x - 1][1] if x else None for x in v]
        elif n_scene == len(names):
            stype = names
            if n_scene > 1: note.append("pass types taken in file order")
    def ranges(member_off, target, n_src, n_dst):
        v = cl.run(0x70, 2 * (member_off + 4) + 1, enc_varint(li[target]), n_src, True, lambda x: x[1] >= 1 and x[0] + x[1] <= n_dst)
        return v if v else [(0, n_dst)] if n_src == 1 else None
    def pointers(member, target, n_dst):
        key = cl.member_index.get(("PShaderPassBase", member))
        v = cl.run(0x78, 2 * key, enc_varint(li[target]), n_pass, False, lambda x: x < n_dst) if key is not None and target in li else None
        if v: return v
        if n_pass == 1 and n_dst == 1: return [0]
        note.append(f"{member} not resolved"); return [None] * n_pass
    types = [set() for _ in range(n_pass)]
    if n_pass and n_shader and n_scene:
        sh = ranges(cl.member("PSceneRenderPass", "m_shaders"), "PShader", n_scene, n_shader)
        ps = ranges(cl.member("PShader", "m_passes"), "PShaderPass", n_shader, n_pass)
        if sh and ps and stype:
            for r, t in zip(sh, stype):
                for s in range(r[0], r[0] + r[1]) if r and t else ():
                    for p in range(ps[s][0], ps[s][0] + ps[s][1]) if ps[s] else (): types[p].add(t)
        else: note.append("pass types not resolved")
    vs = pointers("m_vertexProgram", "PShaderVertexProgram", n_vs) if n_pass else []
    fp = pointers("m_fragmentProgram", "PShaderFragmentProgram", n_ps) if n_pass else []
    return types, vs, fp, "; ".join(note)

def read_shader_file(name, data):
    cl = Cluster(data)
    base = name.rsplit("/", 1)[-1]
    ps = cl.blobs("PShaderFragmentProgram"); vs = cl.blobs("PShaderVertexProgram")
    states = pass_states(cl)
    types, vsi, psi, how = pass_links(cl, len(vs), len(ps))
    sw = cl.strings("PMaterialSwitch")
    return dict(file=base, fx=base.split(".")[0].split("#")[0], switches=list(zip(sw[0::2], sw[1::2])), ps=ps, vs=vs, how=how,
                n_obj=(len(ps), len(vs), cl.count("PShaderFragmentProgram"), cl.count("PShaderVertexProgram")),
                passes=[dict(types=sorted(types[i]), state=states[i], vs=vsi[i], ps=psi[i]) for i in range(len(states))])

# ============================================================================================== symbolic evaluation
class Unsupported(Exception): pass
NUM = re.compile(r"^-?\d+(\.\d+)?(e[-+]?\d+)?$")
def K(v):
    s = f"{v:.6g}"
    return ("0" if s == "-0" else s, 9, False)
def isnum(e): return bool(NUM.match(e[0]))
def par(e, p): return e[0] if e[1] >= p else f"({e[0]})"
def neg(a):
    if isnum(a): return K(-float(a[0]))
    if a[0].startswith("-") and a[1] == 2: return (a[0][1:], 2, False)
    return ("-" + par(a, 2), 2, False)
def mul(a, b):
    if isnum(b): a, b = b, a
    if not isnum(a) and b[0].startswith("-") and b[1] == 2: return neg(mul(a, (b[0][1:], 2, False)))
    if not isnum(b) and not isnum(a) and a[0].startswith("-") and a[1] == 2: return neg(mul((a[0][1:], 2, False), b))
    if isnum(a):
        if isnum(b): return K(float(a[0]) * float(b[0]))
        v = float(a[0])
        if v == 1: return b
        if v == 0: return K(0)
        if v == -1: return neg(b)
        return (a[0] + "*" + par(b, 2), 2, False)
    return (par(a, 2) + "*" + par(b, 2), 2, False)
def add(a, b):
    if isnum(a) and isnum(b): return K(float(a[0]) + float(b[0]))
    if isnum(a) and float(a[0]) == 0: return b
    if isnum(b) and float(b[0]) == 0: return a
    if a[0] == b[0]: return mul(K(2), a)
    if b[0].startswith("-") and b[1] >= 2: return (par(a, 1) + " - " + b[0][1:], 1, False)
    if a[0].startswith("-") and a[1] >= 2: return (par(b, 1) + " - " + a[0][1:], 1, False)
    return (par(a, 1) + " + " + par(b, 1), 1, False)
def div(a, b):
    if isnum(a) and isnum(b) and float(b[0]) != 0: return K(float(a[0]) / float(b[0]))
    if isnum(b) and float(b[0]) == 1: return a
    return (par(a, 2) + "/" + par(b, 3), 2, False)
def fn(name, *args): return (f"{name}({', '.join(a[0] for a in args)})", 9, False)
def sat(e):
    if isnum(e): return K(min(max(float(e[0]), 0.0), 1.0))
    return e if e[0].startswith("saturate(") and e[1] == 9 else fn("saturate", e)
def cmp_(op, a, b):
    if isnum(a) and not isnum(b): a, b, op = b, a, {"<": ">", ">=": "<=", "==": "==", "!=": "!="}[op]
    return (f"{par(a, 1)} {op} {par(b, 1)}", 0, True)
def cond_text(c): return c[0] if c[2] else f"{par(c, 1)} != 0"
def tern(c, a, b):
    if a[0] == b[0]: return a
    if a[0].startswith(b[0] + "*") and b[1] >= 2:      # x*k inside the branch only: x * (cond ? k : 1)
        return mul(b, (f"({cond_text(c)} ? {a[0][len(b[0]) + 1:]} : 1)", 9, False))
    if a[0].endswith("*" + b[0]) and b[1] >= 2 and a[1] == 2:
        return mul((f"({cond_text(c)} ? {a[0][:-len(b[0]) - 1]} : 1)", 9, False), b)
    return (f"({cond_text(c)} ? {a[0]} : {b[0]})", 9, a[2] and b[2])

def split_ops(s):
    out = []; depth = 0; cur = ""
    for ch in s:
        if ch in "([": depth += 1
        elif ch in ")]": depth -= 1
        if ch == "," and depth == 0: out.append(cur.strip()); cur = ""
        else: cur += ch
    if cur.strip(): out.append(cur.strip())
    return out

OPND = re.compile(r"^(-)?(\|)?([a-zA-Z]+)(\d*)(\[[^\]]*\])?(?:\.([xyzw]+))?\|?$")
COMP = "xyzw"
UNKNOWN = ("?", 9, False)

class Evaluator:
    """Evaluate a vs_4_0 / ps_4_0 disassembly symbolically: every output component becomes an expression string."""
    def __init__(self, info, text, inputs=None, long=150):
        self.info = info; self.long = long
        self.state = {}; self.where = collections.OrderedDict(); self.wname = {}; self.samples = collections.OrderedDict()
        self.discards = []; self.conds = []
        self.tex = {s: n for n, k, s in info["binds"] if k == "texture"}
        self.cbslot = {s: n for n, k, s in info["binds"] if k == "cbuffer"}
        self.cbvars = {n: v for n, _sz, v in info["cbs"]}
        self.inputs = dict(inputs or {})
        for sem, reg, mask in info["isgn"]:
            for c in range(4):
                if mask >> c & 1 and (reg, c) not in self.inputs:
                    ps = info["stage"] == "ps"
                    self.inputs[(reg, c)] = (("pixel." if sem.startswith("SV_P") else "vs." + sem + ".") + COMP[c] if ps else f"{sem}.{COMP[c]}", 9, False)
        self.run(text)

    # ---- operands
    def const(self, slot, idx_text, c):
        name = self.cbslot.get(slot, f"cb{slot}")
        m = re.match(r"^(?:(.*?)\s*\+\s*)?(\d+)$", idx_text.strip())
        dyn, idx = (m.group(1), int(m.group(2))) if m else (idx_text, 0)
        byte = idx * 16 + c * 4
        for v, off, size, _u, members in self.cbvars.get(name, []):
            if off <= byte < off + size or (dyn and off <= byte and size > 16):
                rel = byte - off
                for mn, mo, msize, mat in members if not dyn else ():
                    if mo <= rel < mo + msize:
                        return (f"{v}.{mn}" + (f"[{(rel - mo) // 16}]" if mat else "") + (f".{COMP[(rel - mo) % 16 // 4]}" if msize > 4 else ""), 9, False)
                s = v + (f"[{'i' if dyn else rel // 16}]" if size > 16 else "") + (f".{COMP[rel % 16 // 4]}" if size > 4 else "")
                return (s, 9, False)
        return (f"{name}[{idx_text}].{COMP[c]}", 9, False)
    def src(self, text):
        """-> f(i): the expression that feeds destination component i"""
        t = text.strip()
        if t.startswith("l("):
            vals = [x.strip() for x in t[2:-1].split(",")]
            def imm(i):
                x = vals[min(i, len(vals) - 1)]
                return K(int(x, 16)) if x.lower().startswith("0x") else K(float(x))
            return imm
        m = OPND.match(t)
        if not m: raise Unsupported(f"operand {t}")
        sign, ab, kind, num, index, sw = m.groups()
        kind = kind.lower()
        def get(i):
            c = COMP.index(sw[min(i, len(sw) - 1)] if sw else COMP[i])
            if kind == "r": e = self.state.get(f"r{num}", [UNKNOWN] * 4)[c]
            elif kind == "v": e = self.inputs.get((int(num), c), (f"v{num}.{COMP[c]}", 9, False))
            elif kind == "cb": e = self.const(int(num), index[1:-1], c)
            elif kind == "icb": e = (f"icb[{index[1:-1]}].{COMP[c]}", 9, False)
            else: raise Unsupported(f"operand {t}")
            if ab: e = fn("abs", e)
            return neg(e) if sign else e
        return get
    def store(self, dest, vals, saturate=False):
        m = re.match(r"^([a-zA-Z]+\d*)(?:\.([xyzw]+))?$", dest.strip())
        if not m: raise Unsupported(f"dest {dest}")
        reg, mask = m.group(1), m.group(2) or "x"
        if reg.lower() == "null": return
        cur = list(self.state.get(reg, [UNKNOWN] * 4)); new = {}
        for ch in mask:                                    # all sources are read before any component is written
            i = COMP.index(ch); e = vals(i)
            if saturate: e = sat(e)
            if len(e[0]) > self.long:                      # name long sub-expressions once
                n = self.wname.get(e[0])
                if n is None:
                    n = self.wname[e[0]] = f"k{len(self.wname) + 1}"; self.where[n] = e[0]
                e = (n, 9, e[2])
            new[i] = e
        for i, e in new.items(): cur[i] = e
        self.state[reg] = cur

    # ---- instructions
    def run(self, text):
        stack = []
        un = {"mov": lambda a: a, "rsq": lambda a: div(K(1), fn("sqrt", a)), "sqrt": lambda a: fn("sqrt", a), "log": lambda a: fn("log2", a),
              "frc": lambda a: fn("frac", a), "round_ni": lambda a: fn("floor", a), "round_pi": lambda a: fn("ceil", a),
              "round_z": lambda a: fn("trunc", a), "round_ne": lambda a: fn("round", a), "itof": lambda a: a, "utof": lambda a: a,
              "ftoi": lambda a: fn("int", a), "ftou": lambda a: fn("int", a), "deriv_rtx": lambda a: fn("ddx", a), "deriv_rty": lambda a: fn("ddy", a),
              "not": lambda a: ("!" + par(a, 9), 9, True) if a[2] else fn("not", a), "ineg": neg}
        bi = {"add": add, "iadd": add, "mul": mul, "div": div, "min": lambda a, b: fn("min", a, b), "max": lambda a, b: fn("max", a, b),
              "lt": lambda a, b: cmp_("<", a, b), "ge": lambda a, b: cmp_(">=", a, b), "eq": lambda a, b: cmp_("==", a, b), "ne": lambda a, b: cmp_("!=", a, b),
              "ilt": lambda a, b: cmp_("<", a, b), "ige": lambda a, b: cmp_(">=", a, b), "ieq": lambda a, b: cmp_("==", a, b), "ine": lambda a, b: cmp_("!=", a, b),
              "ult": lambda a, b: cmp_("<", a, b), "uge": lambda a, b: cmp_(">=", a, b),
              "ishl": lambda a, b: fn("shl", a, b), "ishr": lambda a, b: fn("shr", a, b), "ushr": lambda a, b: fn("shr", a, b),
              "xor": lambda a, b: fn("xor", a, b), "imax": lambda a, b: fn("max", a, b), "imin": lambda a, b: fn("min", a, b),
              "umax": lambda a, b: fn("max", a, b), "umin": lambda a, b: fn("min", a, b)}
        lines = [l.strip() for l in text.splitlines()]
        start = [i for i, l in enumerate(lines) if re.match(r"^[vp]s_[45]_\d$", l)]
        if not start: raise Unsupported("not shader model 4 or 5 code")
        for line in lines[start[0] + 1:]:                  # a feature level 9 program lists its Direct3D 9 form first
            if not line or line.startswith("//") or line[0] in "{}": continue
            parts = line.split(None, 1); op = parts[0].lower(); ops = split_ops(parts[1]) if len(parts) > 1 else []
            if op.startswith("dcl_") or op == "nop": continue
            op = re.sub(r"_(indexable|aoffimmi).*$|_(coarse|fine)$", "", op)
            s = op.endswith("_sat"); op = op[:-4] if s else op
            if op in un:
                a = self.src(ops[1]); self.store(ops[0], lambda i: un[op](a(i)), s)
            elif op == "exp":
                a = self.src(ops[1])
                def ex(i):
                    x = a(i); m = re.match(r"^log2\((.*)\)\*(.+)$", x[0]) if x[1] == 2 else None
                    if m: return (f"pow({m.group(1)}, {m.group(2)})", 9, False)
                    m = re.match(r"^(-?[\d.]+)\*log2\((.*)\)$", x[0]) if x[1] == 2 else None
                    return (f"pow({m.group(2)}, {m.group(1)})", 9, False) if m else fn("exp2", x)
                self.store(ops[0], ex, s)
            elif op in bi:
                a, b = self.src(ops[1]), self.src(ops[2]); self.store(ops[0], lambda i: bi[op](a(i), b(i)), s)
            elif op in ("and", "or"):
                a, b = self.src(ops[1]), self.src(ops[2])
                def ao(i):
                    x, y = a(i), b(i)
                    if op == "and":
                        for p, q in ((x, y), (y, x)):
                            if p[2] and isnum(q) and float(q[0]) == 0x3F800000: return tern(p, K(1), K(0))
                        for p, q in ((x, y), (y, x)):
                            if p[2] and not q[2]: return tern(p, q, K(0))
                    if x[2] and y[2]: return (f"{par(x, 1)} {'&&' if op == 'and' else '||'} {par(y, 1)}", 0, True)
                    return fn(op, x, y)
                self.store(ops[0], ao, s)
            elif op in ("mad", "imad"):
                a, b, c = self.src(ops[1]), self.src(ops[2]), self.src(ops[3]); self.store(ops[0], lambda i: add(mul(a(i), b(i)), c(i)), s)
            elif op == "movc":
                a, b, c = self.src(ops[1]), self.src(ops[2]), self.src(ops[3]); self.store(ops[0], lambda i: tern(a(i), b(i), c(i)), s)
            elif op in ("dp2", "dp3", "dp4"):
                a, b = self.src(ops[1]), self.src(ops[2]); n = int(op[2]); e = None
                for i in range(n):
                    t = mul(a(i), b(i)); e = t if e is None else add(e, t)
                if len(e[0]) > 70: e = (f"dot(({', '.join(a(i)[0] for i in range(n))}), ({', '.join(b(i)[0] for i in range(n))}))", 9, False)
                self.store(ops[0], lambda i, e=e: e, s)
            elif op in ("sample", "sample_l", "sample_b", "sample_c", "sample_c_lz", "ld", "ldms"):
                a = self.src(ops[1]); tm = OPND.match(ops[2]); slot = int(tm.group(4)); tsw = tm.group(6) or COMP
                tname = self.tex.get(slot, f"t{slot}")
                coord = ", ".join(a(i)[0] for i in range(3 if "cube" in tname.lower() and not op.startswith("ld") else 2))
                if op == "ldms" and len(ops) > 3: coord += ", sample " + self.src(ops[3])(0)[0]   # each sample of a multisampled texture is its own read
                key = (tname, coord, op.startswith("ld"))
                leaf = self.samples.get(key)
                if leaf is None:
                    k = sum(1 for (t, _c, _l) in self.samples if t == tname)
                    leaf = self.samples[key] = tname if k == 0 else f"{tname}#{k + 1}"
                self.store(ops[0], lambda i: (f"{leaf}.{tsw[min(i, len(tsw) - 1)]}", 9, False), s)
            elif op in ("imul", "umul"):
                a, b = self.src(ops[2]), self.src(ops[3]); self.store(ops[1], lambda i: mul(a(i), b(i)))
            elif op == "resinfo":
                tm = OPND.match(ops[2]); tname = self.tex.get(int(tm.group(4)), f"t{tm.group(4)}")
                self.store(ops[0], lambda i: (f"size({tname}).{COMP[i]}", 9, False))
            elif op == "sincos":
                a = self.src(ops[2])
                self.store(ops[0], lambda i: fn("sin", a(i))); self.store(ops[1], lambda i: fn("cos", a(i)))
            elif op in ("discard_nz", "discard_z", "discard"):
                c = self.src(ops[0])(0); c = (cond_text(c), 0, True)
                if op == "discard_z": c = ("!" + par(c, 9), 9, True)
                self.discards.append(" && ".join([par(x, 1) for x in self.conds] + [par(c, 1)]) if self.conds else c[0])
            elif op in ("if_nz", "if_z"):
                c = self.src(ops[0])(0); c = (cond_text(c), 0, True)
                if op == "if_z": c = ("!" + par(c, 9), 9, True)
                stack.append([c, {k: list(v) for k, v in self.state.items()}, None]); self.conds.append(c)
            elif op == "else":
                fr = stack[-1]; fr[2] = self.state; self.state = {k: list(v) for k, v in fr[1].items()}
                self.conds[-1] = ("!" + par(fr[0], 9), 9, True)
            elif op == "endif":
                c, before, then = stack.pop(); self.conds.pop()
                then, els = (self.state, before) if then is None else (then, self.state)
                merged = {}
                for reg in set(then) | set(els):
                    a = then.get(reg, [UNKNOWN] * 4); b = els.get(reg, [UNKNOWN] * 4)
                    merged[reg] = [a[i] if a[i][0] == b[i][0] else tern(c, a[i], b[i]) for i in range(4)]
                self.state = merged
            elif op == "ret":
                if stack: raise Unsupported("return inside a branch")
                break
            else: raise Unsupported(op)

    def out(self, reg):
        return self.state.get(reg)

LEAF = re.compile(r"(?<=[\w\]#])\.([xyzw])\b")
def collapse(exprs, comps, label=None):
    """Component expressions -> one vector expression when they are the same function of their own component."""
    if len({LEAF.sub(".@", e) for e in exprs}) != 1: return None
    found = [LEAF.findall(e) for e in exprs]
    it = iter(range(len(found[0])))
    def rep(m):
        k = next(it); letters = "".join(f[k] for f in found)
        if letters == comps: return "." + (label or comps)
        if len(set(letters)) == 1: return "." + letters[0]
        raise ValueError
    try: return LEAF.sub(rep, exprs[0])
    except ValueError: return None

def colour_text(o):
    """o0 -> (rgb text, alpha text)"""
    e = [x[0] for x in o]
    rgb = collapse(e[:3], "xyz", "rgb")
    rgb = rgb if rgb is not None else "(" + ", ".join(e[:3]) + ")"
    fix = lambda s: LEAF.sub(lambda m: ".a" if m.group(1) == "w" else m.group(0), s)
    return fix(rgb), fix(e[3])

def vec_text(comps):
    """[(letter, expr)] -> short text of a varying"""
    if len(comps) == 1: return comps[0][1]
    v = collapse([e for _c, e in comps], "".join(c for c, _e in comps))
    return v if v is not None else "(" + ", ".join(e for _c, e in comps) + ")"

# ============================================================================================== classification
FAMILY = {
    "phyredefaultlitshader": "scenery", "phyreuvanimationshader": "scenery", "phyreiceshader": "scenery", "additiveeffectsshader": "scenery",
    "phyrechrlitshader": "character", "chreasyshadow": "character", "chry0shadow": "character", "characterbtmtotop": "character",
    "phyrewatershader": "water", "phyrewaveshader": "water",
    "phyreprerenderedshader": "other",
    "abmapshadercone": "effect", "abmapshaderwave": "effect", "magicfile249": "effect", "magicfile297": "effect",
    "menudefaultshader": "2D/menu", "menudefaultshaderna": "2D/menu", "menudefaultshadernb": "2D/menu", "menudefaultshadernt": "2D/menu",
    "menudefaultshaderntnb": "2D/menu", "menudefaultshaderntztest": "2D/menu", "optimizedfontshader": "2D/menu", "phyretext": "2D/menu",
    "pausemenushader": "2D/menu", "video": "2D/menu",
}
POST = ("blendframe brightnessshader copybuffer cutbuffer hdao ssao smaa phyremlaa phyrefxaa phyreblur phyrebrokenscreen phyrecolorcorrection "
        "phyredepthoffield phyredistortionshader phyrefocuseffect phyreglow shadowblur unsharpmask screenfade").split()
FAMILIES = ("scenery", "character", "water", "sky", "effect", "post", "2D/menu", "other")
FAMILY_NOTE = {
    "scenery": "lit world geometry (many material variants per name), UV-animated and ice materials, additive scenery materials",
    "character": "lit characters (skinned), character blob shadows, character fade helper",
    "water": "water surfaces and waves",
    "sky": "no shader name of its own: a sky dome cannot be told from scenery by shader",
    "effect": "particle and magic effects: the 66 vfx* names and four special effect files",
    "post": "full-screen passes: copies, fades, glow, ambient occlusion, anti-aliasing, depth of field, colour correction",
    "2D/menu": "engine 2D sprites, fonts, text, pause menu, video",
    "other": "phyreprerenderedshader: prerendered layers (logo and background quads)",
}
def family_of(fx):
    if fx in FAMILY: return FAMILY[fx]
    if fx.startswith("vfx"): return "effect"
    if fx in POST: return "post"
    return "other"

# What the host translates today (Scene::IsEffect / Scene::UiKind in src/host/ffxhost.cpp), by program hash.
HANDLED_PS = {
    0xdcd859b2e33c28a2: ("additive effect sheet", {"ONE/ONE"}), 0xb08d6ba085560253: ("additive effect sheet", {"SRC_ALPHA/ONE"}),
    0x5041113418efdc4a: ("additive effect sheet", {"ONE/ONE"}), 0xdc8d087b034b49f9: ("additive effect sheet", {"SRC_ALPHA/ONE"}),
    0xa377bbac22c47c36: ("alpha-blended sheet", {"SRC_ALPHA/INV_SRC_ALPHA"}),
    0xa7f564f9729de741: ("premultiplied glow sheet; with an orthographic matrix the 2D credits layer", {"ONE/INV_SRC_ALPHA"}),
}
# the effect name each of those rules was written against (several names share one pixel program)
HANDLED_REF = {0xdcd859b2e33c28a2: "vfxadditiveshader", 0xb08d6ba085560253: "vfxadditiveshader", 0x5041113418efdc4a: "vfxnzadditiveshader",
               0xdc8d087b034b49f9: "vfxnoiseblurshaderadditive", 0xa377bbac22c47c36: "vfxdefaultshader", 0xa7f564f9729de741: "vfxdefaultshader"}
OVERLAY_LOGGED = {0xed6d0b2a85bed8dd, 0x529d6238d813a0a4}   # overlay programs that showed up in the hook's frame dumps
HANDLED_VS = {0x09d9c35315771609: "2D layer: prerendered quad with an orthographic matrix", 0x96a928ed381d65c1: "2D layer: HD menu sprite"}

def blend_class(st):
    """Blend state -> (class, how a path tracer can carry it)"""
    if st["mask"] == 0: return "no colour", "writes no colour (depth or stencil helper)"
    if not st["blend"]:
        return "opaque", "opaque surface" + (" with depth write" if st["zwrite"] and st["depth"] else ", no depth write (painted over what is there)")
    k = (st["src"], st["dst"], st["op"])
    if k == ("ONE", "ONE", "ADD"): return "additive", "emissive additive sheet: emission = rgb"
    if k == ("SRC_ALPHA", "ONE", "ADD"): return "additive", "emissive additive sheet: emission = rgb x a"
    if k == ("SRC_ALPHA", "INV_SRC_ALPHA", "ADD"): return "alpha blend", "alpha-blended sheet: colour rgb, opacity a"
    if k == ("ONE", "INV_SRC_ALPHA", "ADD"): return "premultiplied", "premultiplied sheet: emission rgb over opacity a (purely additive where a = 0)"
    if k == ("ZERO", "INV_SRC_ALPHA", "ADD"): return "darken", "darkening sheet: destination x (1 - a), adds no colour"
    if k in (("ZERO", "SRC_COLOR", "ADD"), ("DEST_COLOR", "ZERO", "ADD")): return "multiply", "multiply sheet: destination x rgb (a coloured filter)"
    if k == ("DEST_COLOR", "SRC_COLOR", "ADD"): return "multiply", "2x multiply sheet: destination x 2 rgb"
    if k == ("ZERO", "ONE", "ADD"): return "no colour", "destination kept: depth or stencil helper"
    if st["op"] == "REV_SUBTRACT": return "subtract", f"subtractive sheet: destination x {st['dst']} - rgb x {st['src']} (darkens)"
    if st["op"] == "SUBTRACT": return "subtract", f"reverse subtractive sheet: rgb x {st['src']} - destination x {st['dst']}"
    return "other", f"blend {blend_text(st, False)}: no direct equivalent"

def effect_tags(p):
    """Features of a pixel shader read from its reflection."""
    used = {u.split("@")[0] for u in p["used"]}; tex = {t.split(":")[0] for t in p["textures"]}
    t = []
    if "ZBufferSampler" in tex: t.append("soft particles (reads scene depth)")
    if used & {"colBs", "colSs", "lv"}: t.append("palette (CLUT) lookup")
    if used & {"YIQscale", "YIQshift"}: t.append("YIQ colour shift")
    if "TargetTexture" in tex: t.append("reads the rendered frame")
    if tex & {"CubeSampler", "CubeMapSampler"}: t.append("cube map reflection")
    if tex & {"NormalSampler", "NormalMapSampler", "NormalMap2Sampler"}: t.append("normal map")
    if tex & {"TextureSamplerY", "YChannel"}: t.append("YUV video")
    if "CCTexture" in tex: t.append("second lookup texture")
    if used & {"cameraFadeoutFactor", "doCameraFadeout"}: t.append("camera-distance fade")
    if p.get("discard"): t.append("alpha test / clip")
    if not tex - {"ZBufferSampler"}: t.append("no texture")
    return t

WORK = [("palette (CLUT) lookup", "palette lookup in the pixel shader: has to be evaluated when the sheet's texture is built"),
        ("YIQ colour shift", "per-pixel colour-space shift: bake into the texture or approximate with a tint"),
        ("reads the rendered frame", "reads the frame behind it: a screen-space pass, not a surface"),
        ("cube map reflection", "reflective water: needs a water material"), ("normal map", "normal-mapped: needs a surface material"),
        ("YUV video", "three video planes: convert to RGB first"), ("second lookup texture", "second lookup texture: bake or approximate")]

# ============================================================================================== scanning
def new_program(blob, source):
    try: p = program_info(blob)
    except Exception as ex:
        p = dict(stage="?", size=len(blob), isgn=[], osgn=[], binds=[], cbs=[], inputs=[], textures=[], samplers=[], cb=[], used=[], error=str(ex))
    p.update(hash=fnv64(blob), blob=blob, sources=[source], fx=collections.Counter(), passes=[], partners=collections.Counter(),
             seen=collections.Counter(), seen_with=collections.Counter())
    return p

VFX_PROPS = {}       # effect name -> property flags, from the list the game ships next to its shaders
VFX_FLAGS = []       # (flag, value, the list's own comment)

def read_vfx_list(text):
    for line in text.splitlines():
        line = line.strip()
        m = re.match(r"^//\s*VSP_(\w+)\s*=\s*(0x[0-9a-fA-F]+)\s*,?\s*(?://\s*(.*))?$", line)
        if m: VFX_FLAGS.append((m.group(1), m.group(2), (m.group(3) or "").strip())); continue
        if line.startswith("//") or ":" not in line: continue
        name, flags = line.split(":", 1)
        VFX_PROPS[name.split(".")[0].lower()] = [x.strip().replace("VSP_", "") for x in flags.split("|") if x.strip()]

def scan_archive(programs, log):
    v = VBF(str(paths.FFX_VBF))
    for n in v.files:
        if n.endswith("/shaders/vfxshader_fx.txt"): read_vfx_list(v.read(n).decode("utf-8", "replace"))
    names = sorted(n for n in v.files if "/shaders/d3d11/" in n and n.endswith(".phyre"))
    files = []
    for k, nm in enumerate(names):
        f = read_shader_file(nm, v.read(nm))
        hs = {}
        for stage in ("ps", "vs"):
            hs[stage] = []
            for blob in f[stage]:
                h = fnv64(blob); hs[stage].append(h)
                if h not in programs: programs[h] = new_program(blob, "archive")
                programs[h]["fx"][f["fx"]] += 1
            del f[stage]
        f["ps_hash"], f["vs_hash"] = hs["ps"], hs["vs"]
        for ps_ in f["passes"]:
            ph = hs["ps"][ps_["ps"]] if ps_["ps"] is not None else None; vh = hs["vs"][ps_["vs"]] if ps_["vs"] is not None else None
            ps_["ps_hash"], ps_["vs_hash"] = ph, vh
            for h, other in ((ph, vh), (vh, ph)):
                if h is None: continue
                programs[h]["passes"].append((f["fx"], tuple(ps_["types"]), ps_["state"]))
                if other is not None: programs[h]["partners"][other] += 1
        files.append(f)
        if (k + 1) % 200 == 0: log(f"  {k + 1} / {len(names)} files")
    return files

def scan_binary(path, source, programs):
    n = 0
    with open(path, "rb") as fh: d = fh.read()
    for _off, blob in find_dxbc(d):
        h = fnv64(blob); n += 1
        if h not in programs: programs[h] = new_program(blob, source)
        elif source not in programs[h]["sources"]: programs[h]["sources"].append(source)
    return n

def scan_captures(programs, log):
    """Blend / depth state per program as drawn in the frame captures (only the headers of the draw records are read)."""
    try: import ffxc
    except Exception as ex:
        log(f"  captures skipped ({ex})"); return []
    runs = paths.PROJECT / "runs"; done = []
    size = struct.calcsize(ffxc.DRAW_FMT)
    for path in sorted(runs.glob("*.ffxc")) if runs.is_dir() else []:
        n = 0
        with open(path, "rb") as fh:
            head = fh.read(20)
            if len(head) < 20 or struct.unpack_from("<I", head)[0] != 0x43584646: continue
            if struct.unpack_from("<I", head, 4)[0] < 3: log(f"  {path.name}: older capture format, skipped"); continue
            while True:
                h = fh.read(8)
                if len(h) < 8: break
                typ, sz = struct.unpack("<2I", h)
                if typ != ffxc.REC_DRAW or sz < size: fh.seek(sz, 1); continue
                d = dict(zip(ffxc.DRAW_FIELDS, struct.unpack(ffxc.DRAW_FMT, fh.read(size)))); fh.seek(sz - size, 1); n += 1
                st = dict(blend=bool(d["blendEnable"]), src=BLEND.get(d["srcBlend"], "?"), dst=BLEND.get(d["destBlend"], "?"), op=BLENDOP.get(d["blendOp"], "?"),
                          depth=bool(d["depthEnable"]), zwrite=bool(d["depthWrite"]), zfunc=CMP.get(d["depthFunc"], "?"))
                txt = blend_text(st, False) + "; " + depth_text(st)
                for h1, h2 in ((d["psHash"], d["vsHash"]), (d["vsHash"], d["psHash"])):
                    p = programs.get(h1)
                    if p is not None: p["seen"][txt] += 1; p["seen_with"][h2] += 1
        done.append((path.name, n))
    return done

# ============================================================================================== formulas
def derive(programs, hashes):
    """Disassemble and evaluate the given programs; pixel shaders take their inputs from the vertex shader they are used with."""
    def ev(p, inputs=None):
        if "asm" not in p: p["asm"] = disasm(p["blob"])
        if not p["asm"]: p["formula_note"] = "no disassembly"; return None
        try: return Evaluator(p, p["asm"], inputs)
        except Unsupported as ex: p["formula_note"] = f"not derived ({ex})"
        except Exception as ex: p["formula_note"] = f"not derived ({type(ex).__name__}: {ex})"
        return None
    for h in hashes:                                   # vertex shaders first: what each varying carries
        p = programs[h]
        if p["stage"] != "vs": continue
        e = ev(p)
        if e is None: continue
        p["vout"] = {}; txt = []
        for sem, reg, mask in p["osgn"]:
            o = e.out(f"o{reg}")
            if o is None: continue
            comps = [(COMP[c], o[c]) for c in range(4) if mask >> c & 1]
            p["vout"][sem] = dict(comps)
            if not sem.startswith("SV_P"): txt.append(f"{sem} = {vec_text([(c, x[0]) for c, x in comps])}")
        p["varyings"] = "; ".join(txt); p["where"] = "; ".join(f"{k} = {v}" for k, v in e.where.items())
    for h in hashes:
        p = programs[h]
        if p["stage"] != "ps": continue
        r = ps_formula(programs, p)
        if "rgb" in r: p.update(rgb=r["rgb"], a=r["a"], discard=r["discard"], where=r["where"])
        else: p["formula_note"] = r["note"]

KNAME = re.compile(r"\bk\d+\b")
def ps_formula(programs, p, partners=None):
    """Colour formula of a pixel program -> dict(rgb, a, discard, where) or dict(note).
    A varying is replaced by what the vertex programs put in it when that is short and all the given vertex programs agree
    (default: every vertex program the pixel program is stored or was captured with); otherwise it stays vs.<SEMANTIC>."""
    if partners is None: partners = list(p["partners"] + p["seen_with"])
    vs = [programs[h] for h in dict.fromkeys(partners) if h in programs and "vout" in programs[h]]
    key = frozenset(v["hash"] for v in vs)
    cache = p.setdefault("formulas", {})
    if key in cache: return cache[key]
    inputs = {}
    for sem, reg, mask in p["isgn"]:
        if sem.startswith("SV_P"): continue                # the rasteriser's pixel position, not the vertex shader's output
        for c in range(4):
            if not mask >> c & 1: continue
            xs = {v["vout"].get(sem, {}).get(COMP[c], UNKNOWN) for v in vs}
            if len(xs) != 1: continue
            x = next(iter(xs))
            if x[0] != "?" and len(x[0]) <= 48 and not KNAME.search(x[0]): inputs[(reg, c)] = x
    r = {}
    if "asm" not in p: p["asm"] = disasm(p["blob"])
    if not p["asm"]: r["note"] = "no disassembly"
    else:
        try:
            e = Evaluator(p, p["asm"], inputs); o = e.out("o0")
            if o is None: r["note"] = "writes no colour"
            else:
                r["rgb"], r["a"] = colour_text(o)
                r["discard"] = "; ".join(LEAF.sub(lambda m: ".a" if m.group(1) == "w" else m.group(0), x) for x in e.discards)
                r["where"] = "; ".join([f"{leaf} = {t}{'.Load' if ld else ''}({c})" for (t, c, ld), leaf in e.samples.items()] + [f"{k} = {v}" for k, v in e.where.items()])
        except Unsupported as ex: r["note"] = f"not derived ({ex})"
        except Exception as ex: r["note"] = f"not derived ({type(ex).__name__}: {ex})"
    cache[key] = r
    return r

# ============================================================================================== output
def top(counter, n=6, fmt=str):
    items = counter.most_common()
    return " | ".join(f"{fmt(k)} x{c}" for k, c in items[:n]) + (f" | (+{len(items) - n} more)" if len(items) > n else "")

def tsv_clean(s, cap=1800):
    s = "" if s is None else str(s).replace("\t", " ").replace("\r", " ").replace("\n", " ")
    return s if len(s) <= cap else s[:cap] + " ..."

def program_states(p):
    c = collections.Counter()
    for _fx, types, st in p["passes"]: c[("/".join(types) or "?") + ": " + state_text(st)] += 1
    return c

GDRAW = set("world0 world1 x_off texgen_s texgen_t x3d y3d w3d color_mul color_add focal rescale1 clamp0 clamp1 color color2 tc_off "
            "clampv tap data tex0 tex1 tex2".split())
def families_of(p):
    fam = sorted({family_of(fx) for fx in p["fx"]})
    if fam: return fam
    if p["sources"][0].startswith("Steam"): return ["Steam overlay (not the game)"]
    names = {u.split("@")[0] for u in p["used"]} | {t.split(":")[0] for t in p["textures"]}
    return ["2D/menu: Iggy GDraw (in the executable)"] if names and names <= GDRAW else ["engine built-in (in the executable)"]

def formula_sig(f):
    return (f.get("rgb"), f.get("a"), f.get("discard"), f.get("where"))

def effect_rows(files_of, programs):
    """One record per effect name and pixel program; the formula is the one with the vertex programs of that name's passes."""
    rows = []
    for fx in sorted((n for n in files_of if family_of(n) == "effect"), key=lambda n: (not n.startswith("vfx"), n)):
        groups = collections.OrderedDict()
        for ps_ in files_of[fx][0]["passes"]: groups.setdefault(ps_["ps_hash"], []).append(ps_)
        for ph, plist in groups.items():
            if ph is None: rows.append(dict(fx=fx, ps=None, status="not resolved", why="pass links not read", states={}, classes=[], tags=[], f={})); continue
            p = programs[ph]
            states = collections.OrderedDict()
            for ps_ in plist: states.setdefault(state_text(ps_["state"]), []).extend(ps_["types"])
            rows.append(dict(fx=fx, ps=ph, p=p, plist=plist, states=states, seen=bool(p["seen"]), tags=effect_tags(p),
                             f=ps_formula(programs, p, [ps_["vs_hash"] for ps_ in plist if ps_["vs_hash"] is not None]),
                             blends=[blend_text(ps_["state"], False) for ps_ in plist],
                             classes=list(collections.OrderedDict((blend_class(ps_["state"]), None) for ps_ in plist))))
    ref_sig = {}                                        # handled pixel program -> formula with the vertex shader of its reference name
    for r in rows:
        if r["ps"] in HANDLED_PS and r["fx"] == HANDLED_REF[r["ps"]] and r["f"].get("rgb") is not None: ref_sig[r["ps"]] = formula_sig(r["f"])
    sig_handled = {s: h for h, s in reversed(list(ref_sig.items()))}
    HARD = ("darken", "multiply", "subtract", "opaque", "other")
    for r in rows:
        if r["ps"] is None: continue
        cl = [c for c, _t in r["classes"]]; sig = formula_sig(r["f"])
        reasons = [x for t, x in WORK if t in r["tags"]]
        if any(c in ("darken", "multiply", "subtract") for c in cl): reasons.append("darkens what is behind it: an emissive sheet cannot, needs an absorbing or filter sheet, or a composite step")
        if "opaque" in cl: reasons.append("drawn without blending: ordinary geometry with this colour (the host's effect path skips unblended draws)")
        if "other" in cl: reasons.append("unusual blend")
        known = r["ps"] if r["ps"] in HANDLED_PS else sig_handled.get(sig) if r["f"].get("rgb") is not None else None
        if set(cl) <= {"no colour"}: status, why = "nothing to translate", "writes no colour"
        elif known is None:
            status = "needs work"
            if r["f"].get("rgb") is None: reasons.append("formula not derived: read the disassembly")
            elif not reasons: reasons.append("own colour formula, standard blend: add it to the effect path with its colour rule")
            why = "; ".join(reasons)
        else:
            what, rule = HANDLED_PS[known]; own = r["ps"] in HANDLED_PS
            diffs = []
            other = sorted(set(r["blends"]) - rule)
            if other: diffs.append(f"the host's colour rule is for {', '.join(sorted(rule))}, here it is drawn {', '.join(other)}")
            if own and known in ref_sig and sig != ref_sig[known]:
                diffs.append(f"this name's vertex shader gives another formula than {HANDLED_REF[known]}, the name the rule was written against (compare the formula columns)")
            lead = what if own else f"colour formula identical to handled {known:016x} in {HANDLED_REF[known]} ({what}): add this hash"
            if not diffs: status, why = ("handled" if own else "same math"), lead
            elif any(c in HARD for c in cl): status, why = "needs work", "; ".join([("pixel program known to the host" if own else lead)] + diffs + reasons)
            else: status, why = "variant of handled", "; ".join([("pixel program known to the host" if own else lead)] + diffs + reasons)
        r["status"], r["why"] = status, why
    return rows

def write_outputs(files, programs, captures, args, log):
    recon = paths.RECON; recon.mkdir(exist_ok=True)
    files_of = collections.defaultdict(list)
    for f in files: files_of[f["fx"]].append(f)
    # ---- which programs get disassembly and formulas: everything but the lit scenery / character / water families
    big = ("scenery", "character", "water")
    small = {h for h, p in programs.items() if "archive" not in p["sources"] or any(family_of(fx) not in big for fx in p["fx"])}
    for h in list(small): small.update(programs[h]["partners"])
    small = sorted(small)
    derive(programs, small)
    out_asm = paths.SHADERS_OUT / "table"; out_asm.mkdir(parents=True, exist_ok=True)
    n_asm = 0
    for h in (sorted(programs) if args.all_disasm else small):
        p = programs[h]
        if "asm" not in p: p["asm"] = disasm(p["blob"])
        if not p["asm"]: continue
        head = [f"// {h:016x} {p['stage']}  source: {', '.join(p['sources'])}  names: {', '.join(sorted(p['fx'])) or '-'}"]
        head += [f"//   {k}  x{c}" for k, c in program_states(p).most_common(12)]
        if p.get("rgb") is not None: head += [f"//   rgb = {p['rgb']}", f"//   a = {p['a']}"] + ([f"//   discard if {p['discard']}"] if p.get("discard") else [])
        if p.get("where"): head += [f"//   where {p['where']}"]
        if p.get("varyings"): head += [f"//   {p['varyings']}"]
        with open(out_asm / f"{h:016x}.{p['stage']}.asm", "w", encoding="utf-8", newline="\n") as fh: fh.write("\n".join(head) + "\n" + p["asm"].replace("\r\n", "\n"))
        n_asm += 1
    eff = effect_rows(files_of, programs)
    eff_status = collections.defaultdict(list)
    for r in eff:
        if r["ps"] is not None and r["status"] not in eff_status[r["ps"]]: eff_status[r["ps"]].append(r["status"])
    # ---- tsv
    cols = ("hash stage source family names files size pass_states seen_in_captures drawn_with vertex_inputs inputs textures samplers cbuffers "
            "used_constants varyings rgb alpha discard where tags blend_classes status effect_properties note").split()
    order = lambda h: (programs[h]["sources"][0] != "archive", families_of(programs[h]), sorted(programs[h]["fx"]), programs[h]["stage"], h)
    with open(recon / "shader_table.tsv", "w", encoding="utf-8", newline="\n") as fh:
        fh.write("\t".join(cols) + "\n")
        for h in sorted(programs, key=order):
            p = programs[h]; partners = p["partners"] + p["seen_with"]
            vin = next((" ".join(programs[c]["inputs"]) for c, _n in partners.most_common() if c in programs), "") if p["stage"] == "ps" else ""
            status = "; ".join(eff_status[h]) if h in eff_status else "handled" if h in HANDLED_PS else "handled: " + HANDLED_VS[h] if h in HANDLED_VS else ""
            row = [f"{h:016x}", p["stage"], ", ".join(p["sources"]), ", ".join(families_of(p)), ", ".join(sorted(p["fx"])), sum(p["fx"].values()), p["size"],
                   top(program_states(p), 8), top(p["seen"], 6), top(partners, 4, lambda k: f"{k:016x}"), vin, " ".join(p["inputs"]),
                   " ".join(p["textures"]), " ".join(p["samplers"]), " ".join(p["cb"]), " ".join(p["used"]), p.get("varyings", ""),
                   p.get("rgb", ""), p.get("a", ""), p.get("discard", ""), p.get("where", ""), ", ".join(effect_tags(p)) if p["stage"] == "ps" else "",
                   ", ".join(sorted({blend_class(st)[0] for _fx, _t, st in p["passes"]})) if p["stage"] == "ps" else "", status,
                   "; ".join(f"{fx}: {' '.join(VFX_PROPS[fx])}" for fx in sorted(p["fx"]) if fx in VFX_PROPS),
                   p.get("formula_note", p.get("error", ""))]
            fh.write("\t".join(tsv_clean(x) for x in row) + "\n")
    md = build_md(files, files_of, programs, captures, eff)
    with open(recon / "shader_table.md", "w", encoding="utf-8", newline="\n") as fh: fh.write(md)
    log(f"wrote shader_table.tsv ({len(programs)} rows), shader_table.md ({len(md.splitlines())} lines), {n_asm} disassemblies")
    return eff

def h8(h): return f"`{h:016x}`"
def esc(s): return str(s).replace("|", "\\|").replace("*", "\\*").replace("_", "\\_").replace("<", "&lt;")
def cut(s, n=230): return s if len(s) <= n else s[:n] + " ..."
def formula_md(p, n=230):
    """p: a program or a formula record"""
    if p is None: return ""
    if p.get("rgb") is None: return esc(p.get("note", p.get("formula_note", "")))
    return f"rgb = {esc(cut(p['rgb'], n))}<br>a = {esc(cut(p['a'], n))}" + (f"<br>discard if {esc(cut(p['discard'], 120))}" if p.get("discard") else "")

def build_md(files, files_of, programs, captures, eff):
    L = []; A = L.append
    arch = [p for p in programs.values() if "archive" in p["sources"]]
    n_pass = sum(len(f["passes"]) for f in files)
    n_res = sum(1 for f in files for ps_ in f["passes"] if ps_["ps_hash"] is not None and ps_["vs_hash"] is not None and ps_["types"])
    n_none = sum(1 for f in files for ps_ in f["passes"] if ps_["ps_hash"] is None and ps_["vs_hash"] is None and not f["how"])
    A("# FINAL FANTASY X shader table\n")
    A("Generated by `tools/shader_table.py` from the game's own files; regenerate rather than edit. The machine-readable form is "
      "`shader_table.tsv` (one row per distinct shader program). Disassembly is written under `shaders/table/` and is not part of the repository.\n")
    A("## Counts\n")
    A(f"- {len(files)} shader files under `shaders/d3d11/` in the main archive, {len(files_of)} distinct names, "
      f"{sum(1 for n in files_of if n.startswith('vfx'))} of them `vfx*`.")
    A(f"- {sum(len(f['ps_hash']) for f in files)} pixel and {sum(len(f['vs_hash']) for f in files)} vertex programs stored; "
      f"{sum(1 for p in arch if p['stage'] == 'ps')} pixel and {sum(1 for p in arch if p['stage'] == 'vs')} vertex programs are distinct by bytecode hash.")
    A(f"- {n_pass} shader passes; {n_res} resolved to pass type, vertex program and pixel program through the file's fixups, "
      f"{n_none} have no D3D11 program (variants for another platform), {n_pass - n_res - n_none} not resolved.")
    for s, n in sorted(collections.Counter(s for p in programs.values() for s in p["sources"] if s != "archive").items()):
        A(f"- {n} programs embedded in {s}" + (f", {sum(1 for p in programs.values() if s in p['sources'] and 'archive' in p['sources'])} of them also in the archive." if s == "FFX.exe" else "."))
    A("\nA program is identified by the FNV-1a 64 hash of its DXBC container, the hash the hook logs.\n")
    A("## Where render state lives\n")
    A("Every `.fx.phyre` file is a PhyreEngine cluster: a header, a packed namespace (type names, class descriptors with members and "
      "offsets), instance lists, and fixups. The files carry the complete render state per pass, so blend, depth and cull are read, not "
      "guessed from captures:\n")
    A("- `PEffect` / `PEffectVariant`: source name and the material switches of the variant (the `#<md5>` in a file name is one switch combination).")
    A("- `PSceneRenderPass`: one per pass type (`Opaque`, `Transparent`, `Shadow`, `ZPrePass`, ...; effects use `Transparent`, `OptimizedTrans`, "
      "`DepthTestDisable`, `DepthTestDisableWithOptimize`), each with its context variants (`PShader`).")
    A("- `PShaderPass`: `m_state` is a `PShaderPassStateD3D11` with a full `D3D11_RASTERIZER_DESC`, `D3D11_DEPTH_STENCIL_DESC` and "
      "`D3D11_BLEND_DESC` plus the stencil reference, followed by the constant and texture parameter locations.")
    A("- `PShaderVertexProgram` / `PShaderFragmentProgram`: the compiled DXBC and, for vertex programs, the input layout.")
    A("- The packed fixups link scene pass, shader, pass and programs. Programs are shared between passes and are not stored in pass order, "
      "so the links are read from the fixups.\n")
    A("The engine can still set state at draw time; the cross-check at the end lists where a captured draw differed from its file.\n")
    # ---- families
    A("## Families\n")
    A("| family | names | files | pixel programs | vertex programs | what it is |\n|---|---|---|---|---|---|")
    fams = collections.defaultdict(list)
    for fx in files_of: fams[family_of(fx)].append(fx)
    for fam in FAMILIES:
        names = sorted(fams.get(fam, []))
        ps = {h for fx in names for f in files_of[fx] for h in f["ps_hash"]}; vs = {h for fx in names for f in files_of[fx] for h in f["vs_hash"]}
        A(f"| {fam} | {len(names)} | {sum(len(files_of[fx]) for fx in names)} | {len(ps)} | {len(vs)} | {FAMILY_NOTE[fam]} |")
    A("\nNames per family: " + "; ".join(f"**{fam}**: " + ", ".join(f"{fx}" + (f" ({len(files_of[fx])})" if len(files_of[fx]) > 1 else "") for fx in sorted(fams[fam]) if not fx.startswith("vfx"))
                                           + (f", and the {sum(1 for fx in fams[fam] if fx.startswith('vfx'))} vfx names" if fam == "effect" else "") for fam in FAMILIES if fams.get(fam)) + ".\n")
    for fam in ("scenery", "character", "water", "other"):
        for fx in sorted(fams.get(fam, [])):
            fs = files_of[fx]
            if len(fs) < 2: continue
            A(f"### {fx} ({fam}, {len(fs)} files)\n")
            sw = collections.Counter(f"{k}={v}" if v else k for f in fs for k, v in f["switches"])
            if sw: A("Material switches (files): " + ", ".join(f"`{k}` {n}" for k, n in sw.most_common(24)) + ("" if len(sw) <= 24 else f", and {len(sw) - 24} more") + "\n")
            st = collections.defaultdict(collections.Counter)
            for f in fs:
                for ps_ in f["passes"]:
                    for t in ps_["types"] or ["?"]: st[t][state_text(ps_["state"])] += 1
            A("| pass type | passes | state (most common first) |\n|---|---|---|")
            for t in sorted(st, key=lambda t: -sum(st[t].values())):
                A(f"| {t} | {sum(st[t].values())} | " + "<br>".join(f"{esc(k)} x{n}" for k, n in st[t].most_common(4)) + (f"<br>(+{len(st[t]) - 4} more)" if len(st[t]) > 4 else "") + " |")
            tex = collections.Counter(t.split(":")[0] for f in fs for h in set(f["ps_hash"]) for t in programs[h]["textures"])
            A("\nTextures (file uses): " + ", ".join(f"`{k}` {n}" for k, n in tex.most_common(16)) + "\n")
            vin = collections.Counter(" ".join(programs[h]["inputs"]) for h in {h for f in fs for h in f["vs_hash"]})
            A("Vertex inputs (distinct vertex programs): " + "; ".join(f"`{k}` {n}" for k, n in vin.most_common(6)) + ("" if len(vin) <= 6 else f"; and {len(vin) - 6} more layouts") + "\n")
    # ---- effects
    A("## Effect shaders\n")
    A("One row per effect name and pixel program. `rgb` / `a` are the pixel shader's output before blending, derived from the disassembly. "
      "A texture's `x y z w` are its `r g b a`. A varying is replaced by what the vertex shader puts in it where that is short and the vertex "
      "shaders of the row agree: `COLOR0` is then the vertex colour, and the effects keep the PlayStation 2 convention in which 0.5 is full "
      "brightness, hence the factors of 2. A varying that is not replaced is written `vs.<SEMANTIC>` (see the vertex program's `varyings` in "
      "the TSV); `pixel` is the pixel position and depth. `k1`, `k2`, ... are longer sub-expressions (in the soft-particle shaders: the depth "
      "fade) spelled out in the `where` column of the TSV for the program.\n")
    if VFX_PROPS:
        vfx = sorted(n for n in files_of if n.startswith("vfx"))
        A(f"The archive also ships the engine's own list of effect shaders, `shaders/vfxshader_fx.txt`: {len(VFX_PROPS)} names with property flags "
          f"({sum(1 for n in vfx if n in VFX_PROPS)} of the {len(vfx)} `vfx*` names; not listed: {', '.join(n for n in vfx if n not in VFX_PROPS) or 'none'}"
          + (f"; listed without a D3D11 file: {', '.join(sorted(n for n in VFX_PROPS if n not in files_of))}" if any(n not in files_of for n in VFX_PROPS) else "")
          + "). The flags are the `properties` column below. Flags that carry a comment in that list:\n")
        A("| flag | value | the list's comment |\n|---|---|---|")
        for flag, val, note in VFX_FLAGS:
            if note: A(f"| {esc(flag)} | {val} | {esc(note)} |")
        A("")
    A("Status: **handled** = the host has a colour rule for this pixel program, this blend and this formula; **same math** = another hash "
      "with the identical formula and a blend the rule covers: add the hash; **variant of handled** = program or formula known to the host, "
      "but the blend (still additive, premultiplied or alpha) or the vertex shader's colour scale differs from the rule; **needs work** = not "
      "translated, with the reason (this includes known programs stored opaque, darkening or subtractive); **nothing to translate** = writes "
      "no colour.\n")
    A("| name | properties | pixel program | passes: blend; depth; cull | colour formula | translation | status |\n|---|---|---|---|---|---|---|")
    for r in eff:
        props = esc(" ".join(VFX_PROPS.get(r["fx"], [])))
        if r["ps"] is None: A(f"| {r['fx']} | {props} | not resolved | | | | |"); continue
        st_txt = "<br>".join(f"{'/'.join(dict.fromkeys(t))}: {esc(s)}" for s, t in r["states"].items())
        form = formula_md(r["f"]) + ("<br>[" + "; ".join(r["tags"]) + "]" if r["tags"] else "")
        trans = "<br>".join(dict.fromkeys(esc(t) for _c, t in r["classes"]))
        A(f"| {r['fx']} | {props} | {h8(r['ps'])}{' (seen in a capture)' if r['seen'] else ''} | {st_txt} | {form} | {trans} | **{r['status']}**{': ' + esc(r['why']) if r['why'] else ''} |")
    A("")
    by_name = collections.defaultdict(list)
    for r in eff: by_name[r["fx"]].append(r["status"])
    RANK = ["needs work", "variant of handled", "same math", "handled", "nothing to translate"]
    def name_status(s):
        real = [x for x in s if x != "nothing to translate"] or s
        return min(real, key=RANK.index)
    ns = collections.defaultdict(list)
    for fx, s in by_name.items(): ns[name_status(s)].append(fx)
    A("Rows by status: " + ", ".join(f"{k} {n}" for k, n in collections.Counter(r["status"] for r in eff).most_common()) + ".\n")
    A("Effect names by the least translated of their pixel programs:\n")
    for k in ("handled", "same math", "variant of handled", "needs work", "nothing to translate"):
        if ns.get(k): A(f"- **{k}** ({len(ns[k])}): " + ", ".join(sorted(ns[k])))
    A("\nPixel programs the host knows, and every effect name and blend they are stored with:\n")
    A("| pixel program | host rule | names and blends in the files | drawn in captures |\n|---|---|---|---|")
    for h, (what, rule) in HANDLED_PS.items():
        use = collections.defaultdict(set)
        for r in eff:
            if r["ps"] == h:
                for s in r["states"]: use[s.split(";")[0]].add(r["fx"])
        p = programs.get(h)
        seen = "<br>".join(f"{esc(k)} x{n}" for k, n in p["seen"].most_common(4)) if p else ""
        withvs = "<br>".join(f"with {h8(k)} ({cut(', '.join(sorted(programs[k]['fx'])), 70) if k in programs else 'unknown'}) x{n}" for k, n in p["seen_with"].most_common(5)) if p else ""
        A(f"| {h8(h)} | {what}, {esc(', '.join(sorted(rule)))} | " + "<br>".join(f"{esc(b)}: {', '.join(sorted(n))}" for b, n in sorted(use.items())) + f" | {seen}<br>{withvs} |")
    A("\nThe host's effect path also requires a vertex shader without the scene constant block and with a `World` matrix, blending on, the main "
      "colour target and a triangle list, so a handled hash drawn another way is not picked up. Several effect names share one pixel program "
      "and differ only in pass state (depth test, depth write, cull) or in the vertex shader.\n")
    # ---- 2D, post
    def rowf(ps_):
        p = programs.get(ps_["ps_hash"])
        return None if p is None else ps_formula(programs, p, [ps_["vs_hash"]] if ps_["vs_hash"] is not None else [])
    for title, fam in (("2D and menu shaders in the archive", "2D/menu"), ("Post-processing and full-screen shaders", "post")):
        A(f"## {title}\n")
        A("| name | pass type | pixel program | vertex program | state | colour formula |\n|---|---|---|---|---|---|")
        for fx in sorted(fams.get(fam, [])):
            for ps_ in files_of[fx][0]["passes"]:
                if ps_["ps_hash"] is None and ps_["vs_hash"] is None: continue
                A(f"| {fx} | {'/'.join(ps_['types']) or '?'} | {h8(ps_['ps_hash']) if ps_['ps_hash'] is not None else '?'} | "
                  f"{h8(ps_['vs_hash']) if ps_['vs_hash'] is not None else '?'} | {esc(state_text(ps_['state']))} | {formula_md(rowf(ps_), 150)} |")
        A("")
    A("## Single-file names of the other families\n")
    A("| name | family | pass type | pixel program | vertex program | state | colour formula |\n|---|---|---|---|---|---|---|")
    for fam in ("scenery", "character", "water", "other"):
        for fx in sorted(fams.get(fam, [])):
            if len(files_of[fx]) > 1 and fam != "other": continue
            for ps_ in files_of[fx][0]["passes"]:
                A(f"| {fx} | {fam} | {'/'.join(ps_['types']) or '?'} | {h8(ps_['ps_hash']) if ps_['ps_hash'] is not None else '?'} | "
                  f"{h8(ps_['vs_hash']) if ps_['vs_hash'] is not None else '?'} | {esc(state_text(ps_['state']))} | {formula_md(rowf(ps_), 150)} |")
    A("")
    # ---- outside the archive
    A("## Programs outside the archive\n")
    A("The HD menu layer does not use `.fx.phyre` files. The executable links the Iggy Flash UI library, and that library's Direct3D "
      "renderer (GDraw) carries its programs as plain DXBC inside the executable, with no stored render state: the renderer sets blend and "
      "depth itself. They are told apart here by the names of their constants and textures (`world0`, `x3d`, `color_mul`, `tex0`, ...); "
      "the remaining executable programs are engine built-ins (clear, debug). The states below are the ones seen in frame captures; "
      "programs never seen in a capture are listed in the TSV only. The Steam overlay draws with its own programs from the Steam client's "
      "`gameoverlayrenderer.dll`; they are not part of the game.\n")
    A("| program | stage | kind | inputs | textures | constants used | drawn with | state seen in captures | colour formula / varyings |\n|---|---|---|---|---|---|---|---|---|")
    ext = [h for h, p in programs.items() if "archive" not in p["sources"]]
    shown = [h for h in ext if programs[h]["seen"] or h in OVERLAY_LOGGED]
    for h in sorted(shown, key=lambda h: (programs[h]["sources"][0], programs[h]["stage"], -sum(programs[h]["seen"].values()), h)):
        p = programs[h]
        form = formula_md(p, 170) if p.get("rgb") is not None else esc(cut(p.get("varyings", "") or p.get("formula_note", ""), 170))
        A(f"| {h8(h)} | {p['stage']} | {families_of(p)[0]} | {' '.join(p['inputs'])} | {esc(' '.join(t.split(':')[0] for t in p['textures']))} | "
          f"{esc(' '.join(u.split('@')[0] for u in p['used']))} | {'<br>'.join(h8(k) for k, _n in p['seen_with'].most_common(3))} | "
          f"{'<br>'.join(f'{esc(k)} x{n}' for k, n in p['seen'].most_common(4))} | {form} |")
    rest = collections.Counter(programs[h]["sources"][0].split(" (")[0] for h in ext if h not in shown)
    A("\nNot drawn in any capture and listed in the TSV only: " + ", ".join(f"{n} programs of {s}" for s, n in sorted(rest.items()))
      + ". The two overlay programs above are the ones the hook logged; captures do not record overlay draws.\n")
    # ---- capture cross-check
    A("## Cross-check against frame captures\n")
    if not captures: A("No captures were read.\n")
    else:
        A(f"{len(captures)} captures, {sum(n for _f, n in captures)} draws. For every pixel program of the archive that was drawn, the blend state of "
          "the draw is compared with the blend states of the file passes that use the program.\n")
        ok = 0; lines = []
        for h, p in sorted(programs.items()):
            if p["stage"] != "ps" or "archive" not in p["sources"] or not p["seen"] or not p["passes"]: continue
            file_b = {blend_text(st, False) for _fx, _t, st in p["passes"]}
            seen_b = collections.Counter()
            for k, n in p["seen"].items(): seen_b[k.split(";")[0]] += n
            miss = {k: n for k, n in seen_b.items() if k not in file_b}
            if miss: lines.append(f"| {h8(h)} | {cut(', '.join(sorted(p['fx'])), 60)} | {esc(', '.join(sorted(file_b)))} | {esc(', '.join(f'{k} x{n}' for k, n in miss.items()))} |")
            else: ok += 1
        A(f"- {ok} programs: every captured draw used a blend state that a file pass has.\n- {len(lines)} programs: at least one draw used a blend state that no file pass has (set by the engine at draw time).\n")
        if lines:
            A("| pixel program | names | blend in the files | blend seen only in captures |\n|---|---|---|---|"); L.extend(lines); A("")
    A("## Not determined\n")
    unresolved = sorted({f["fx"] + ": " + f["how"] for f in files if f["how"]})
    nf = [p for h, p in programs.items() if p.get("formula_note") and p["stage"] == "ps" and not p["formula_note"].startswith("writes")]
    A(f"- Pass links not fully read from the fixups: {len([f for f in files if f['how']])} files" + (" (" + "; ".join(unresolved[:14]) + ")" if unresolved else "") + ".")
    A(f"- Colour formula not derived for {len(nf)} pixel programs outside the lit families (loops or instructions the evaluator does not model); the TSV `note` column gives the reason.")
    A("- The lit scenery, character and water programs are listed with inputs, textures, constants and pass state only; their lighting is not reduced to a formula here.")
    A("- Which effect name a given in-game effect uses is not in the shader files: it comes from the effect data and shows only in captures.")
    A("- Sky has no shader name of its own, so sky draws cannot be told from scenery by shader alone.")
    A("- Blend and depth state of the executable's programs that no capture has drawn: the renderer sets them in code, not in a file.")
    A("- A pixel program shared by several effect names cannot be attributed to one name from the hash alone; the vertex program, the blend "
      "and the depth state narrow it down (see the table of programs the host knows).")
    return "\n".join(L) + "\n"

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--no-captures", action="store_true", help="do not read runs/*.ffxc")
    ap.add_argument("--no-overlay", action="store_true", help="do not read the Steam overlay DLL")
    ap.add_argument("--all-disasm", action="store_true", help="also write disassembly of the lit scenery / character / water programs")
    a = ap.parse_args()
    log = lambda s: print(s, flush=True)
    try: ctypes.windll.kernel32.SetPriorityClass(ctypes.windll.kernel32.GetCurrentProcess(), 0x4000)   # below normal: the game may be running
    except Exception: pass
    programs = {}
    log("archive ...")
    files = scan_archive(programs, log)
    log(f"  {len(files)} files, {len({f['fx'] for f in files})} names, {len(programs)} distinct programs")
    if paths.FFX_EXE.exists(): log(f"executable: {scan_binary(paths.FFX_EXE, 'FFX.exe', programs)} programs")
    overlay = paths.GAME.parents[2] / "gameoverlayrenderer.dll" if len(paths.GAME.parents) > 2 else None
    if overlay is not None and overlay.exists() and not a.no_overlay:
        log(f"Steam overlay: {scan_binary(overlay, 'Steam overlay (gameoverlayrenderer.dll)', programs)} programs")
    captures = [] if a.no_captures else scan_captures(programs, log)
    if captures: log(f"captures: {len(captures)} files, {sum(n for _f, n in captures)} draws")
    return files, programs, write_outputs(files, programs, captures, a, log)

if __name__ == "__main__":
    main()
