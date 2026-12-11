"""CPU evaluation of the game's opaque environment draws (phyredefaultlitshader 7bdcc3ab0b40763f / a879989d5d3dfc5f) in a screen box.
Usage: python envlayer.py <frame> --box x0,y0,x1,y1 [--scale 3]
Z-buffered perspective-correct raster of every opaque main-3D draw with a POSITION/TEXCOORD layout; per pixel the
texture (mip 0, bilinear), COLOR0, and the shader's output:
    x   = tex * MaterialColour(cb73) * COLOR * clrScaleFactor(cb63)          (character shadow map / fog ignored)
    out = 2.1 min(x, 0.4) + 1.08 clamp(x, 0.4, 0.58) - 0.47
Writes shots/envlayer-<frame>.png: game shot | formula | texture | COLOR x 2 (box, scaled), prints statistics."""
import sys, argparse, numpy as np, ffxc, fxlayer
from PIL import Image

LUMA = np.array([0.2126, 0.7152, 0.0722])

def bilinear(tex, uv):
    h, w = tex.shape[:2]
    x = (uv[:, 0] % 1.0) * w - 0.5; y = (uv[:, 1] % 1.0) * h - 0.5
    x0 = np.floor(x).astype(int); y0 = np.floor(y).astype(int); fx = (x - x0)[:, None]; fy = (y - y0)[:, None]
    x0 %= w; y0 %= h; x1 = (x0 + 1) % w; y1 = (y0 + 1) % h
    return (tex[y0, x0] * (1 - fx) * (1 - fy) + tex[y0, x1] * fx * (1 - fy) + tex[y1, x0] * (1 - fx) * fy + tex[y1, x1] * fx * fy)

def main():
    ap = argparse.ArgumentParser(); ap.add_argument("frame", type=int); ap.add_argument("--box", required=True)
    ap.add_argument("--scale", type=int, default=3); a = ap.parse_args()
    x0, y0, x1, y1 = map(int, a.box.split(","))
    cap = ffxc.Capture("../runs/capture-%05d.ffxc" % a.frame)
    W, H = cap.bbw, cap.bbh; bw, bh = x1 - x0, y1 - y0
    zb = np.full((bh, bw), np.inf); draw = np.full((bh, bw), -1); UV = np.zeros((bh, bw, 2)); VC = np.zeros((bh, bw, 4))
    info = {}
    for d in cap.draws:
        v = cap.vs(d); p = cap.ps(d)
        if d["blendEnable"] or d["rtW"] != W or v.get("wvp", -1) < 0 or d["count"] < 3: continue
        try:
            pos = ffxc.decode_attr(*ffxc.draw_attr(cap, d, "POSITION")[0])[:, :3]
            uv = ffxc.decode_attr(*ffxc.draw_attr(cap, d, "TEXCOORD")[0])[:, :2]
            ca = ffxc.draw_attr(cap, d, "COLOR"); col = ffxc.decode_attr(*ca[0])[:, :4] if ca and ca[0] is not None else np.ones((len(pos), 4)) * 0.5
        except Exception: continue
        if v.get("bones", -1) >= 0: continue   # skinned characters: positions need bones; skip (pick a box without them)
        idx = ffxc.draw_indices(cap, d).reshape(-1, 3)
        M = cap.mat(d, v["wvp"]); c = np.c_[pos, np.ones(len(pos))] @ M.T
        w = c[:, 3]; ok = w > 1e-4; iw = np.where(ok, 1 / np.where(ok, w, 1), 0)
        sx = (c[:, 0] * iw * 0.5 + 0.5) * W - x0; sy = (0.5 - c[:, 1] * iw * 0.5) * H - y0; sz = c[:, 2] * iw
        hit = 0
        for t in idx:
            if not ok[t].all(): continue
            tx, ty = sx[t], sy[t]
            bx0 = max(0, int(np.floor(tx.min()))); bx1 = min(bw - 1, int(np.ceil(tx.max())))
            by0 = max(0, int(np.floor(ty.min()))); by1 = min(bh - 1, int(np.ceil(ty.max())))
            if bx0 > bx1 or by0 > by1: continue
            gx, gy = np.meshgrid(np.arange(bx0, bx1 + 1) + 0.5, np.arange(by0, by1 + 1) + 0.5)
            den = (ty[1] - ty[2]) * (tx[0] - tx[2]) + (tx[2] - tx[1]) * (ty[0] - ty[2])
            if abs(den) < 1e-9: continue
            l0 = ((ty[1] - ty[2]) * (gx - tx[2]) + (tx[2] - tx[1]) * (gy - ty[2])) / den
            l1 = ((ty[2] - ty[0]) * (gx - tx[2]) + (tx[0] - tx[2]) * (gy - ty[2])) / den
            l2 = 1 - l0 - l1
            m = (l0 >= 0) & (l1 >= 0) & (l2 >= 0)
            if not m.any(): continue
            z = l0 * sz[t[0]] + l1 * sz[t[1]] + l2 * sz[t[2]]
            sub = zb[by0:by1 + 1, bx0:bx1 + 1]; m &= z < sub
            if not m.any(): continue
            pw = np.stack([l0 * iw[t[0]], l1 * iw[t[1]], l2 * iw[t[2]]], -1); pw /= pw.sum(-1, keepdims=True)
            sub[m] = z[m]; draw[by0:by1 + 1, bx0:bx1 + 1][m] = d["seq"]
            UV[by0:by1 + 1, bx0:bx1 + 1][m] = (pw[m] @ uv[t])
            VC[by0:by1 + 1, bx0:bx1 + 1][m] = (pw[m] @ col[t])
            hit += 1
        if hit: info[d["seq"]] = (p.get("hash", 0), d["srv0"], hit, d)
    out = np.zeros((bh, bw, 3)); TX = np.zeros((bh, bw, 3))
    for s, (ph, tid, hit, d) in info.items():
        m = draw == s; n = int(m.sum())
        if not n: continue
        tex = fxlayer.tex_rgba(cap, tid)
        tx = bilinear(tex, UV[m]) if tex is not None else np.ones((n, 4))
        TX[m] = tx[:, :3]
        x = tx[:, :3] * VC[m][:, :3]
        if ph in (0x7bdcc3ab0b40763f, 0xa879989d5d3dfc5f):   # phyredefaultlitshader (with / without the character shadow map)
            o = 2.1 * np.minimum(x, 0.4) + 1.08 * np.clip(x, 0.4, 0.58) - 0.47
        else: o = np.minimum(x * 2, 1)
        out[m] = np.clip(o, 0, 1)
        l = o @ LUMA
        print("draw %d ps %016x tex %d: %d px  tex luma p5/50/95 %s  COLORx2 luma p5/50/95 %s  out p5/50/95 %s" % (s, ph, tid, n,
              np.round(np.percentile(tx[:, :3] @ LUMA, [5, 50, 95]), 3), np.round(np.percentile(VC[m][:, :3] @ LUMA * 2, [5, 50, 95]), 3), np.round(np.percentile(l, [5, 50, 95]), 3)))
    lo = out @ LUMA; print("formula: mean %s luma std %.3f p5/p95 %.3f/%.3f" % (np.round(out.reshape(-1, 3).mean(0), 3), lo.std(), *np.percentile(lo, [5, 95])))
    lt = TX @ LUMA; print("texture: mean %s luma std %.3f p5/p95 %.3f/%.3f" % (np.round(TX.reshape(-1, 3).mean(0), 3), lt.std(), *np.percentile(lt, [5, 95])))
    panels = [out, TX, np.clip(VC[..., :3] * 2, 0, 1)]
    img = np.concatenate([np.kron(pn, np.ones((a.scale, a.scale, 1))) for pn in panels], 1)
    Image.fromarray((img * 255).astype(np.uint8)).save("../shots/envlayer-%d.png" % a.frame)
    print("../shots/envlayer-%d.png (formula | texture | COLOR x 2)" % a.frame)

if __name__ == "__main__":
    main()
