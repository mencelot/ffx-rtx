"""ffxc: read a frame capture written by ffxhook (runs/capture-NNNNN.ffxc).

  python ffxc.py summary <capture>          # shaders, layouts, draws grouped by render target / shader
  python ffxc.py draws <capture> [--all]    # one line per draw
  python ffxc.py render <capture> [--out x.png]   # software render of the 3D draws (decode check vs the game's BMP)
"""
import argparse, struct, sys, os, collections
import numpy as np

REC_SHADER, REC_LAYOUT, REC_BUFFER, REC_TEXTURE, REC_DRAW, REC_FRAME_END = 1, 2, 3, 4, 5, 6

DRAW_FIELDS = ("kind count start base inst topo layoutId vsId psId seq vsHash psHash".split()
               + [f"{n}{i}" for n in ("vb", "vbVer", "stride", "vbOff") for i in range(8)]
               + ("ib ibVer ibFmt ibOff srv0 srv1 srv2 srv3 srv4 srv5 srv6 srv7 rtTex rtW rtH rtFmt hasDsv rtCount "
                  "blendEnable srcBlend destBlend blendOp srcBlendA destBlendA writeMask alphaToCoverage "
                  "depthEnable depthWrite depthFunc stencilEnable cull frontCCW fill scissor "
                  "vpX vpY vpW vpH vpMin vpMax vsCbSize psCbSize").split())
DRAW_FMT = "<3Ii2I4I2Q" + "32I" + "4I" + "8I" + "6I" + "8I" + "4I" + "4I" + "6f" + "2I"
assert struct.calcsize(DRAW_FMT) == 352 and len(DRAW_FIELDS) == 86, struct.calcsize(DRAW_FMT)

DXGI = {2: ("f4", 4), 6: ("f4", 3), 16: ("f4", 2), 41: ("f4", 1), 10: ("f2", 4), 34: ("f2", 2), 54: ("f2", 1),
        28: ("u1n", 4), 29: ("u1n", 4), 87: ("u1n", 4), 30: ("u1", 4), 32: ("i1", 4), 31: ("i1n", 4),
        13: ("i2n", 4), 37: ("i2n", 2), 11: ("u2n", 4), 35: ("u2n", 2), 12: ("u2", 4), 14: ("i2", 4),
        36: ("u2", 2), 38: ("i2", 2), 42: ("u4", 1), 3: ("u4", 4), 4: ("i4", 4), 57: ("u2", 1), 24: ("rgb10a2", 4)}

class Capture:
    def __init__(self, path):
        self.path = path
        data = open(path, "rb").read()
        magic, self.version, self.frame, self.bbw, self.bbh = struct.unpack_from("<5I", data, 0)
        assert magic == 0x43584646, hex(magic)
        self.shaders, self.layouts, self.buffers, self.textures, self.draws = {}, {}, {}, {}, []
        p = 20
        while p < len(data):
            typ, size = struct.unpack_from("<2I", data, p); p += 8
            pl = memoryview(data)[p:p + size]; p += size
            if typ == REC_SHADER:
                sid, isps, h = struct.unpack_from("<IIQ", pl, 0)
                noff = 16 if self.version >= 3 else 8
                offs = struct.unpack_from(f"<{noff}i", pl, 16) + (-1,) * (16 - noff)
                q = 16 + 4 * noff; n = struct.unpack_from("<I", pl, q)[0]; inputs = bytes(pl[q + 4:q + 4 + n]).decode(); q += 4 + n
                n = struct.unpack_from("<I", pl, q)[0]; binds = bytes(pl[q + 4:q + 4 + n]).decode()
                self.shaders[sid] = dict(id=sid, ps=bool(isps), hash=h, cbSize=offs[0], scene=offs[1], world=offs[2], worldView=offs[3],
                                         wvp=offs[4], viewProj=offs[5], bones=offs[6], bonesSize=offs[7], cloth=offs[8],
                                         lgtVec=offs[9], lgtClr=offs[10], alphaThr=offs[11], inputs=inputs, binds=binds)
            elif typ == REC_LAYOUT:
                lid, n = struct.unpack_from("<2I", pl, 0)
                els = []
                for i in range(n):
                    sem = bytes(pl[8 + i * 52:8 + i * 52 + 32]).split(b"\0")[0].decode()
                    semIdx, fmt, slot, off, inst = struct.unpack_from("<5I", pl, 8 + i * 52 + 32)
                    els.append(dict(sem=sem, idx=semIdx, fmt=fmt, slot=slot, off=off, inst=inst))
                self.layouts[lid] = els
            elif typ == REC_BUFFER:
                bid, bver, bind, usage, bw, dsz = struct.unpack_from("<6I", pl, 0)
                self.buffers[(bid, bver)] = dict(id=bid, ver=bver, bind=bind, usage=usage, size=bw, data=bytes(pl[24:24 + dsz]))
            elif typ == REC_TEXTURE:
                tid, w, h, mips, arr, fmt, bind, misc, nsub = struct.unpack_from("<9I", pl, 0)
                subs = []; q = 36
                for i in range(nsub):
                    subs.append(struct.unpack_from("<5I", pl, q)); q += 20
                datas = []
                for s in subs:
                    datas.append(bytes(pl[q:q + s[4]])); q += s[4]
                self.textures[tid] = dict(id=tid, w=w, h=h, mips=mips, arr=arr, fmt=fmt, bind=bind, misc=misc, subs=subs, data=datas)
            elif typ == REC_DRAW:
                vals = struct.unpack_from(DRAW_FMT, pl, 0)
                d = dict(zip(DRAW_FIELDS, vals))
                q = struct.calcsize(DRAW_FMT)
                d["vsCb"] = bytes(pl[q:q + d["vsCbSize"]]); q += d["vsCbSize"]
                d["psCb"] = bytes(pl[q:q + d["psCbSize"]])
                self.draws.append(d)
            elif typ == REC_FRAME_END:
                pass

    def vs(self, d): return self.shaders.get(d["vsId"], {})
    def ps(self, d): return self.shaders.get(d["psId"], {})

    def mat(self, d, off):
        """4x4 float matrix at byte offset off of the draw's VS cbuffer (as stored: row i = 4 floats)."""
        if off < 0 or off + 64 > len(d["vsCb"]): return None
        return np.frombuffer(d["vsCb"], "<f4", 16, off).reshape(4, 4).astype(np.float64)

    def scene(self, d):
        s = self.vs(d).get("scene", -1)
        if s < 0 or s + 352 > len(d["vsCb"]): return None
        cb = d["vsCb"]
        f = lambda o, n: np.frombuffer(cb, "<f4", n, s + o).astype(np.float64)
        return dict(eye=f(0, 3), view=f(16, 16).reshape(4, 4), proj=f(80, 16).reshape(4, 4), viewProj=f(144, 16).reshape(4, 4),
                    viewInv=f(272, 16).reshape(4, 4), nearFar=f(336, 2))

    def is_main3d(self, d):
        v = self.vs(d)
        return (v.get("scene", -1) >= 0 and d["hasDsv"] and d["rtW"] == self.bbw and d["rtH"] == self.bbh
                and d["kind"] in (0, 2) and d["topo"] == 4)

def decode_attr(buf, stride, off, fmt, count, first=0):
    kind, n = DXGI.get(fmt, (None, 0))
    if kind is None:
        raise ValueError(f"unknown DXGI format {fmt}")
    raw = np.frombuffer(buf, np.uint8)
    idx = (np.arange(count) + first) * stride + off
    if kind in ("f4", "u4", "i4"):
        dt = {"f4": "<f4", "u4": "<u4", "i4": "<i4"}[kind]; sz = 4
    elif kind in ("f2", "u2", "i2", "u2n", "i2n"):
        dt = {"f2": "<f2", "u2": "<u2", "i2": "<i2", "u2n": "<u2", "i2n": "<i2"}[kind]; sz = 2
    elif kind in ("u1", "u1n", "i1", "i1n"):
        dt = {"u1": "u1", "u1n": "u1", "i1": "i1", "i1n": "i1"}[kind]; sz = 1
    elif kind == "rgb10a2":
        v = np.frombuffer(raw[(idx[:, None] + np.arange(4)).ravel()].tobytes(), "<u4")
        return np.stack([(v & 1023) / 1023.0, ((v >> 10) & 1023) / 1023.0, ((v >> 20) & 1023) / 1023.0, (v >> 30) / 3.0], 1)
    gather = (idx[:, None] + np.arange(n * sz)).ravel()
    vals = np.frombuffer(raw[gather].tobytes(), dt).reshape(count, n).astype(np.float64)
    if kind == "u1n": vals /= 255.0
    if kind == "i1n": vals = np.maximum(vals / 127.0, -1)
    if kind == "u2n": vals /= 65535.0
    if kind == "i2n": vals = np.maximum(vals / 32767.0, -1)
    return vals

def draw_indices(cap, d):
    ib = cap.buffers.get((d["ib"], d["ibVer"]))
    if ib is None: return None
    dt = "<u2" if d["ibFmt"] == 57 else "<u4"
    sz = 2 if dt == "<u2" else 4
    idx = np.frombuffer(ib["data"], dt, d["count"], d["ibOff"] + d["start"] * sz).astype(np.int64) + d["base"]
    return idx

def draw_attr(cap, d, sem, semIdx=0):
    lay = cap.layouts.get(d["layoutId"], [])
    for e in lay:
        if e["sem"] == sem and e["idx"] == semIdx:
            slot = e["slot"]
            vb = cap.buffers.get((d[f"vb{slot}"], d[f"vbVer{slot}"]))
            if vb is None: return None, e
            stride = d[f"stride{slot}"]; base = d[f"vbOff{slot}"]
            nverts = (len(vb["data"]) - base) // stride if stride else 0
            return (vb["data"], stride, base + e["off"], e["fmt"], nverts), e
    return None, None

def cmd_summary(a):
    cap = Capture(a.capture)
    print(f"frame {cap.frame} backbuffer {cap.bbw}x{cap.bbh}: {len(cap.draws)} draws, {len(cap.shaders)} shaders, {len(cap.layouts)} layouts, "
          f"{len(cap.buffers)} buffers ({sum(len(b['data']) for b in cap.buffers.values()) >> 10} KB), {len(cap.textures)} textures")
    groups = collections.Counter((d["rtW"], d["rtH"], d["rtFmt"], d["hasDsv"]) for d in cap.draws)
    print("draws by render target (w, h, fmt, dsv):")
    for k, v in groups.most_common(): print(f"   {v:4d}  {k}")
    main = [d for d in cap.draws if cap.is_main3d(d)]
    print(f"main 3D draws: {len(main)} (skinned {sum(1 for d in main if cap.vs(d).get('bones', -1) >= 0)})")
    lays = collections.Counter(d["layoutId"] for d in main)
    print("layouts used by main 3D draws:")
    for lid, n in lays.most_common():
        print(f"   {n:4d}  IL {lid}: " + " ".join(f"{e['sem']}{e['idx']}:{e['fmt']}@s{e['slot']}+{e['off']}" for e in cap.layouts.get(lid, [])))
    pss = collections.Counter(d["psId"] for d in main)
    print("pixel shaders of main 3D draws (binds):")
    for pid, n in pss.most_common(12):
        print(f"   {n:4d}  PS {pid}: {cap.shaders.get(pid, {}).get('binds', '?')}")
    vss = collections.Counter(d["vsId"] for d in main)
    print("vertex shaders of main 3D draws:")
    for vid, n in vss.most_common(12):
        v = cap.shaders.get(vid, {})
        print(f"   {n:4d}  VS {vid}: cb={v.get('cbSize')} scene={v.get('scene')} World={v.get('world')} WVP={v.get('wvp')} bones={v.get('bones')}({v.get('bonesSize')}) in=[{v.get('inputs')}]")
    texfmts = collections.Counter((t["fmt"], t["bind"] & 0x20 != 0) for t in cap.textures.values())
    print("textures by (format, is RT):", dict(texfmts))

def cmd_draws(a):
    cap = Capture(a.capture)
    for d in cap.draws:
        if not a.all and not cap.is_main3d(d): continue
        v = cap.vs(d)
        print(f"#{d['seq']:3d} k{d['kind']} n={d['count']:6d} il={d['layoutId']} vs={d['vsId']} ps={d['psId']} rt={d['rtW']}x{d['rtH']} dsv={d['hasDsv']} "
              f"blend={d['blendEnable']}({d['srcBlend']},{d['destBlend']}) z={d['depthEnable']}/{d['depthWrite']} cull={d['cull']} srv={[d[f'srv{i}'] for i in range(4)]} "
              f"bones={v.get('bones')}")

def cmd_render(a):
    """Software z-buffered render of the main 3D draws with the game's matrices: checks decoding before Remix is involved."""
    cap = Capture(a.capture)
    W, H = cap.bbw, cap.bbh
    zbuf = np.full((H, W), np.inf); img = np.zeros((H, W, 3))
    ndraw = 0
    for d in cap.draws:
        if not cap.is_main3d(d): continue
        v = cap.vs(d); sc = cap.scene(d)
        a_pos, _ = draw_attr(cap, d, "POSITION")
        idx = draw_indices(cap, d)
        if a_pos is None or idx is None or sc is None: continue
        buf, stride, off, fmt, nv = a_pos
        if idx.max() >= nv: print(f"draw {d['seq']}: index {idx.max()} >= {nv} verts"); continue
        pos = decode_attr(buf, stride, off, fmt, nv)[:, :3]
        if v.get("bones", -1) >= 0:
            pos = skin(cap, d, pos, nv)
            if pos is None: continue
            clipM = sc["viewProj"]
        else:
            W4 = cap.mat(d, v.get("world", -1))
            if W4 is None: continue
            clipM = sc["viewProj"] @ W4
        P = np.c_[pos, np.ones(len(pos))] @ clipM.T          # out = M v (row i of M dotted with v)
        tri = idx.reshape(-1, 3)
        raster(P, tri, img, zbuf, W, H, color=np.random.default_rng(d["seq"]).uniform(0.3, 1, 3))
        ndraw += 1
    from PIL import Image
    out = a.out or os.path.splitext(a.capture)[0] + "-sw.png"
    Image.fromarray((img * 255).astype(np.uint8)).save(out)
    print(f"rendered {ndraw} draws -> {out}")

def skin(cap, d, pos, nv):
    v = cap.vs(d)
    bi, _ = draw_attr(cap, d, "BLENDINDICES"); bw, _ = draw_attr(cap, d, "BLENDWEIGHTS")
    if bw is None: bw, _ = draw_attr(cap, d, "BLENDWEIGHT")
    if bi is None or bw is None: return None
    I = decode_attr(*bi).astype(np.int64); Wt = decode_attr(*bw)
    if Wt.shape[1] == 3: Wt = np.c_[Wt, 1 - Wt.sum(1)]
    nb = v["bonesSize"] // 64                            # float4x4 per bone (VS: cb0[84 + 4*idx]), rows 0..2 used
    B = np.frombuffer(d["vsCb"], "<f4", nb * 16, v["bones"]).reshape(nb, 4, 4)[:, :3, :].astype(np.float64)
    ph = np.c_[pos, np.ones(nv)]
    out = np.zeros((nv, 3))
    for k in range(I.shape[1]):
        m = B[np.clip(I[:, k], 0, nb - 1)]               # (nv, 3, 4)
        out += Wt[:, k:k + 1] * np.einsum("nij,nj->ni", m, ph)
    c, _ = draw_attr(cap, d, "COLOR", 1)
    if c is not None and v.get("cloth", -1) >= 0:          # cloth: blend toward ClothWorld * COLOR1 where COLOR1 != 0
        C = decode_attr(*c)[:nv, :3]                     # the stream may be a big dynamic ring: this draw's vertices only
        if len(C) < nv: C = np.r_[C, np.zeros((nv - len(C), 3))]
        t = np.minimum((C * C).sum(1) * 10000.0, 1.0)[:, None]
        M = np.frombuffer(d["vsCb"], "<f4", 16, v["cloth"]).reshape(4, 4).astype(np.float64)
        sim = np.c_[C, np.ones(nv)] @ M[:3].T
        out = out + t * (sim - out)
    return out

def raster(P, tri, img, zbuf, W, H, color):
    w = P[:, 3]
    ok = w > 1e-6
    ndc = P[:, :3] / np.where(ok, w, 1)[:, None]
    sx = (ndc[:, 0] * 0.5 + 0.5) * W; sy = (0.5 - ndc[:, 1] * 0.5) * H; z = ndc[:, 2]
    for t in tri:
        if not ok[t].all(): continue
        x0, x1, x2 = sx[t]; y0, y1, y2 = sy[t]
        minx, maxx = int(max(0, np.floor(min(x0, x1, x2)))), int(min(W - 1, np.ceil(max(x0, x1, x2))))
        miny, maxy = int(max(0, np.floor(min(y0, y1, y2)))), int(min(H - 1, np.ceil(max(y0, y1, y2))))
        if minx > maxx or miny > maxy: continue
        area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0)
        if abs(area) < 1e-9: continue
        xs, ys = np.meshgrid(np.arange(minx, maxx + 1) + 0.5, np.arange(miny, maxy + 1) + 0.5)
        w0 = ((x1 - xs) * (y2 - ys) - (x2 - xs) * (y1 - ys)) / area
        w1 = ((x2 - xs) * (y0 - ys) - (x0 - xs) * (y2 - ys)) / area
        w2 = 1 - w0 - w1
        inside = (w0 >= 0) & (w1 >= 0) & (w2 >= 0)
        if not inside.any(): continue
        zz = w0 * z[t[0]] + w1 * z[t[1]] + w2 * z[t[2]]
        sub = zbuf[miny:maxy + 1, minx:maxx + 1]
        upd = inside & (zz < sub)
        sub[upd] = zz[upd]
        shade = 0.4 + 0.6 * (1 - np.clip(zz, 0, 1)) ** 0.2
        img[miny:maxy + 1, minx:maxx + 1][upd] = color * np.clip(shade[upd], 0, 1)[:, None]

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    p = sp.add_parser("summary"); p.add_argument("capture"); p.set_defaults(f=cmd_summary)
    p = sp.add_parser("draws"); p.add_argument("capture"); p.add_argument("--all", action="store_true"); p.set_defaults(f=cmd_draws)
    p = sp.add_parser("render"); p.add_argument("capture"); p.add_argument("--out"); p.set_defaults(f=cmd_render)
    a = ap.parse_args(); a.f(a)

if __name__ == "__main__":
    main()
