"""Fit the game's baked environment lighting: vertex colour luminance ~ a + b * max(0, n.L) over world-space normals.
Usage: python bakedlight.py <capture.ffxc> [...]. Prints the best light directions (direction light travels = -L)."""
import sys, numpy as np, ffxc

def gather(path):
    cap = ffxc.Capture(path)
    N, C = [], []
    for d in cap.draws:
        v = cap.vs(d)
        if not cap.is_main3d(d) or v.get("bones", -1) >= 0 or v.get("world", -1) < 0: continue
        try:
            na, _ = ffxc.draw_attr(cap, d, "NORMAL"); ca, _ = ffxc.draw_attr(cap, d, "COLOR")
        except Exception: continue
        if na is None or ca is None: continue
        n = ffxc.decode_attr(*na)[:, :3]; c = ffxc.decode_attr(*ca)[:, :3]
        idx = ffxc.draw_indices(cap, d)
        u = np.unique(idx) if idx is not None else np.arange(d["start"], d["start"] + d["count"])
        u = u[u < min(len(n), len(c))]
        W = cap.mat(d, v["world"])[:3, :3]
        wn = n[u] @ W.T; l = np.linalg.norm(wn, axis=1); ok = l > 1e-6
        N.append(wn[ok] / l[ok, None]); C.append(c[u][ok] * 2)
    return np.concatenate(N), np.concatenate(C)

N, C = zip(*(gather(p) for p in sys.argv[1:])); N = np.concatenate(N); C = np.concatenate(C)
lum = C @ np.array([0.2126, 0.7152, 0.0722])
print("vertices", len(N), "mean colour", C.mean(0).round(3), "lum mean", lum.mean().round(3))
best = []
for th in np.radians(np.arange(0, 181, 3)):
    for ph in np.radians(np.arange(0, 360, 3)):
        L = np.array([np.sin(th) * np.cos(ph), np.cos(th), np.sin(th) * np.sin(ph)])
        x = np.maximum(N @ L, 0); A = np.c_[np.ones_like(x), x]
        coef, res, *_ = np.linalg.lstsq(A, lum, rcond=None)
        r2 = 1 - ((A @ coef - lum) ** 2).sum() / ((lum - lum.mean()) ** 2).sum()
        best.append((r2, L, coef))
best.sort(key=lambda t: -t[0])
for r2, L, coef in best[:5]:
    x = np.maximum(N @ L, 0); A = np.c_[np.ones_like(x), x]
    rgb = np.linalg.lstsq(A, C, rcond=None)[0]
    print("R2 %.3f  towards light %s  travel %s  ambient rgb %s  light rgb %s" % (r2, L.round(3), (-L).round(3), rgb[0].round(3), rgb[1].round(3)))
