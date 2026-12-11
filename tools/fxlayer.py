"""CPU evaluation of the game's effect draws (PS dcd859b2 family) for one capture: what each blended effect draw adds.

Game (VS 026378183b9bc98b passes o1 = 2 * COLOR0; PS dcd859b2e33c28a2):
    a   = tex.a * 2c.a            (times soft-particle / distance fades, ignored here: no depth buffer in the capture)
    rgb = min(tex.rgb * 2c.rgb, 1) * a      (premultiplied), o.a = a
    blend ONE/ONE (2/2): dest += rgb;  SRC_ALPHA/ONE (5/2): dest += rgb * a;  SRC_ALPHA/INV_SRC_ALPHA (5/6): lerp
No depth test either, so effects behind geometry show here. Writes shots/fxlayer-<frame>.png (sum of the additive draws,
1/2 resolution, clamped) and prints each draw's share.

    python fxlayer.py 1000 [--seq 180,257] [--box x0,y0,x1,y1] [--scale 2]
"""
import argparse, io, os, struct, sys
import numpy as np
from PIL import Image
import ffxc

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
FX_PS = {0xdcd859b2e33c28a2, 0xb08d6ba085560253, 0xa7f564f9729de741, 0x5041113418efdc4a, 0xdc8d087b034b49f9}   # + the comet ribbons (vfxetnbleding..., vfxnoiseblur...)
_texcache = {}


def tex_rgba(cap, tid):
    """Mip 0 of a capture texture as float RGBA [h, w, 4]."""
    if tid in _texcache: return _texcache[tid]
    t = cap.textures.get(tid)
    if t is None: return None
    w, h, fmt, data = t["w"], t["h"], t["fmt"], t["data"][0]
    if fmt in (28, 29, 87, 91):
        a = np.frombuffer(data, np.uint8)[:w * h * 4].reshape(h, w, 4).astype(np.float32) / 255
        if fmt in (87, 91): a = a[..., [2, 1, 0, 3]]
    else:
        cc = {70: b"DXT1", 71: b"DXT1", 72: b"DXT1", 73: b"DXT3", 74: b"DXT3", 75: b"DXT3", 76: b"DXT5", 77: b"DXT5", 78: b"DXT5"}.get(fmt)
        if cc is None: return None
        hdr = struct.pack("<4s7I44x2I4s5I5I", b"DDS ", 124, 0x1007 | 0x80000, h, w, len(data), 0, 1,
                          32, 4, cc, 0, 0, 0, 0, 0, 0x1000, 0, 0, 0, 0)
        a = np.asarray(Image.open(io.BytesIO(hdr + data)).convert("RGBA"), np.float32) / 255
    _texcache[tid] = a
    return a


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("frame", type=int)
    ap.add_argument("--seq", default="")
    ap.add_argument("--box", default="")
    ap.add_argument("--scale", type=int, default=2)
    a = ap.parse_args()
    cap = ffxc.Capture(os.path.join(ROOT, "runs", "capture-%05d.ffxc" % a.frame))
    W, H = cap.bbw // a.scale, cap.bbh // a.scale
    only = {int(x) for x in a.seq.split(",") if x}
    box = [int(x) // a.scale for x in a.box.split(",")] if a.box else [0, 0, W, H]
    acc = np.zeros((H, W, 3), np.float32)
    rows = []
    for d in cap.draws:
        p = cap.ps(d); v = cap.vs(d)
        if p.get("hash") not in FX_PS or not d["blendEnable"] or d["rtW"] != cap.bbw or v.get("wvp", -1) < 0: continue
        if only and d["seq"] not in only: continue
        try:
            pos = ffxc.decode_attr(*ffxc.draw_attr(cap, d, "POSITION")[0])[:, :3]
            col = ffxc.decode_attr(*ffxc.draw_attr(cap, d, "COLOR")[0])
            uv = ffxc.decode_attr(*ffxc.draw_attr(cap, d, "TEXCOORD")[0])[:, :2]
        except Exception:
            continue
        tex = tex_rgba(cap, d["srv1"] or d["srv0"])
        if tex is None: continue
        th, tw = tex.shape[:2]
        idx = ffxc.draw_indices(cap, d).reshape(-1, 3)
        M = cap.mat(d, v["wvp"]); P = np.c_[pos, np.ones(len(pos))] @ M.T
        layer = np.zeros((H, W, 3), np.float32)
        for t in idx:
            w = P[t, 3]
            if (w <= 1e-4).any(): continue
            sx = (P[t, 0] / w * 0.5 + 0.5) * W; sy = (0.5 - P[t, 1] / w * 0.5) * H
            x0, x1 = int(max(0, np.floor(sx.min()))), int(min(W - 1, np.ceil(sx.max())))
            y0, y1 = int(max(0, np.floor(sy.min()))), int(min(H - 1, np.ceil(sy.max())))
            if x0 > x1 or y0 > y1: continue
            area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0])
            if abs(area) < 1e-9: continue
            xs, ys = np.meshgrid(np.arange(x0, x1 + 1) + 0.5, np.arange(y0, y1 + 1) + 0.5)
            b0 = ((sx[1] - xs) * (sy[2] - ys) - (sx[2] - xs) * (sy[1] - ys)) / area
            b1 = ((sx[2] - xs) * (sy[0] - ys) - (sx[0] - xs) * (sy[2] - ys)) / area
            b2 = 1 - b0 - b1
            ins = (b0 >= 0) & (b1 >= 0) & (b2 >= 0)
            if not ins.any(): continue
            q = np.stack([b0[ins] / w[0], b1[ins] / w[1], b2[ins] / w[2]], 1); q /= q.sum(1, keepdims=True)   # perspective-correct
            c = 2 * (q @ col[t]); u = q @ uv[t]
            ti = np.clip((u[:, 1] % 1) * th, 0, th - 1).astype(int); tj = np.clip((u[:, 0] % 1) * tw, 0, tw - 1).astype(int)
            s = tex[ti, tj]
            al = s[:, 3] * c[:, 3]
            rgb = np.minimum(s[:, :3] * c[:, :3], 1) * al[:, None]
            if d["srcBlend"] == 5: rgb = rgb * al[:, None]
            sub = layer[y0:y1 + 1, x0:x1 + 1]
            if d["destBlend"] == 6: sub[ins] = sub[ins] * (1 - np.clip(al, 0, 1))[:, None] + rgb
            else: sub[ins] += rgb
        acc += layer
        bx = layer[box[1]:box[3], box[0]:box[2]]
        rows.append((bx.sum(), d["seq"], d["srv1"] or d["srv0"], d["srcBlend"], d["destBlend"], len(idx), bx.max(), bx.reshape(-1, 3).mean(0), col.max(0)))
    tot = sum(r[0] for r in rows) or 1
    for r in sorted(rows, reverse=True)[:25]:
        print("#%-4d tex %-6d blend %d/%d tris %-4d share %5.1f%%  max %7.2f  mean rgb %s  colour max %s" %
              (r[1], r[2], r[3], r[4], r[5], 100 * r[0] / tot, r[6], np.round(r[7], 3), np.round(r[8], 2)))
    out = os.path.join(ROOT, "shots", "fxlayer-%05d.png" % a.frame)
    Image.fromarray((np.clip(acc, 0, 1) ** (1 / 1.0) * 255).astype(np.uint8)).save(out)
    print(out)


if __name__ == "__main__":
    main()
