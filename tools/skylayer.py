"""CPU evaluation of the sky draws (phyre sky PS f4ee4b33991208db): the opaque dome halves and the blended
horizon/cloud layer, in draw order, at reduced resolution.  python skylayer.py <frame> [--div 4]
Per pixel: x = sat(tex * cb63 * COLOR * (cb65 + 1) * cb53); y = 0.3 x + x^0.588; out = 0.5 - 0.5 cos(pi min(y, 1));
the layer blends SRC_ALPHA / INV_SRC_ALPHA with a = sat(tex.a cb63.a COLOR.a cb53.a).
Writes shots/skylayer-<frame>.png: game | dome only | dome + layer | layer alpha; prints the sky-pixel error of both."""
import argparse, numpy as np, ffxc, fxlayer, envlayer
from PIL import Image

SKY = 0xf4ee4b33991208db

def shade(tx, vc, cb):
    x = np.clip(tx * cb[63] * vc * np.r_[cb[65][:3] + 1, 1] * cb[53], 0, 1)
    y = np.minimum(0.3 * x[:, :3] + x[:, :3] ** 0.588235, 1)
    return 0.5 - 0.5 * np.cos(np.pi * y), x[:, 3]

def main():
    ap = argparse.ArgumentParser(); ap.add_argument("frame", type=int); ap.add_argument("--div", type=int, default=4); a = ap.parse_args()
    cap = ffxc.Capture("../runs/capture-%05d.ffxc" % a.frame)
    W, H = cap.bbw // a.div, cap.bbh // a.div
    dome = np.zeros((H, W, 3)); full = np.zeros((H, W, 3)); cov = np.zeros((H, W), bool); al = np.zeros((H, W))
    for d in cap.draws:
        if cap.ps(d).get("hash") != SKY: continue
        v = cap.vs(d)
        pos = ffxc.decode_attr(*ffxc.draw_attr(cap, d, "POSITION")[0])[:, :3]
        uv = ffxc.decode_attr(*ffxc.draw_attr(cap, d, "TEXCOORD")[0])[:, :2]
        col = ffxc.decode_attr(*ffxc.draw_attr(cap, d, "COLOR")[0])[:, :4]
        cb = np.frombuffer(d["psCb"], np.float32).reshape(-1, 4)
        tex = fxlayer.tex_rgba(cap, d["srv0"])
        idx = ffxc.draw_indices(cap, d).reshape(-1, 3)
        c = np.c_[pos, np.ones(len(pos))] @ cap.mat(d, v["wvp"]).T
        w = c[:, 3]; ok = w > 1e-4; iw = np.where(ok, 1 / np.where(ok, w, 1), 0)
        sx = (c[:, 0] * iw * 0.5 + 0.5) * W; sy = (0.5 - c[:, 1] * iw * 0.5) * H
        UV = np.zeros((H, W, 2)); VC = np.zeros((H, W, 4)); m_all = np.zeros((H, W), bool)
        for t in idx:
            if not ok[t].all(): continue
            tx, ty = sx[t], sy[t]
            bx0 = max(0, int(np.floor(tx.min()))); bx1 = min(W - 1, int(np.ceil(tx.max())))
            by0 = max(0, int(np.floor(ty.min()))); by1 = min(H - 1, int(np.ceil(ty.max())))
            if bx0 > bx1 or by0 > by1: continue
            gx, gy = np.meshgrid(np.arange(bx0, bx1 + 1) + 0.5, np.arange(by0, by1 + 1) + 0.5)
            den = (ty[1] - ty[2]) * (tx[0] - tx[2]) + (tx[2] - tx[1]) * (ty[0] - ty[2])
            if abs(den) < 1e-9: continue
            l0 = ((ty[1] - ty[2]) * (gx - tx[2]) + (tx[2] - tx[1]) * (gy - ty[2])) / den
            l1 = ((ty[2] - ty[0]) * (gx - tx[2]) + (tx[0] - tx[2]) * (gy - ty[2])) / den
            l2 = 1 - l0 - l1; m = (l0 >= 0) & (l1 >= 0) & (l2 >= 0)
            if not m.any(): continue
            pw = np.stack([l0 * iw[t[0]], l1 * iw[t[1]], l2 * iw[t[2]]], -1); pw /= pw.sum(-1, keepdims=True)
            UV[by0:by1 + 1, bx0:bx1 + 1][m] = pw[m] @ uv[t]; VC[by0:by1 + 1, bx0:bx1 + 1][m] = pw[m] @ col[t]
            m_all[by0:by1 + 1, bx0:bx1 + 1] |= m
        if not m_all.any(): continue
        o, alpha = shade(envlayer.bilinear(tex, UV[m_all]), VC[m_all], cb)
        if d["blendEnable"]:
            full[m_all] = o * alpha[:, None] + full[m_all] * (1 - alpha[:, None]); al[m_all] = alpha
        else:
            dome[m_all] = o; full[m_all] = o; cov |= m_all
        print("#%d blend %d: %d px, out mean %s alpha mean %.3f" % (d["seq"], d["blendEnable"], m_all.sum(), np.round(o.mean(0), 3), alpha.mean()))
    game = np.asarray(Image.open("../runs/capture-%05d.bmp" % a.frame).convert("RGB").resize((W, H), Image.BILINEAR)).astype(float) / 255
    sky = cov & (al > 0.02)
    for name, img in (("dome only", dome), ("dome + layer", full)):
        e = (img - game)[sky]; print("%-13s layer px %d: mean diff %s  |diff| %.4f" % (name, sky.sum(), np.round(e.mean(0), 3), np.abs(e).mean()))
    img = np.concatenate([game, dome, full, np.repeat(al[..., None], 3, -1)], 1)
    Image.fromarray((np.clip(img, 0, 1) * 255).astype(np.uint8)).save("../shots/skylayer-%05d.png" % a.frame)
    print("../shots/skylayer-%05d.png (game | dome | dome + layer | layer alpha)" % a.frame)

if __name__ == "__main__":
    main()
