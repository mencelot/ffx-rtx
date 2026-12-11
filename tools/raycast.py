"""Pick world positions from a capture: cast the ray through pixel (x, y) of the captured camera against the main-pass
triangles.   python raycast.py ../runs/capture-01350.ffxc 440 630 [x y ...]"""
import sys, numpy as np, ffxc
def camera(cap):
    for d in cap.draws:
        if cap.is_main3d(d):
            vs = cap.shaders[d["vsId"]]; s = np.frombuffer(d["vsCb"], "<f4", 88, vs["scene"]).astype(np.float64)
            return s[4:20].reshape(4, 4), s[20:36].reshape(4, 4), s[68:84].reshape(4, 4)
def world_tris(cap):
    out = []
    for d in cap.draws:
        if not cap.is_main3d(d): continue
        pa, _ = ffxc.draw_attr(cap, d, "POSITION")
        if pa is None: continue
        pos = ffxc.decode_attr(*pa)[:, :3].astype(np.float64); nv = len(pos)
        idx = ffxc.draw_indices(cap, d)
        if idx is None or len(idx) < 3 or idx.max() >= nv: continue
        if cap.vs(d).get("bones", -1) >= 0:
            w = ffxc.skin(cap, d, pos, nv)
            if w is None: continue
        else:
            M = cap.mat(d, cap.vs(d)["world"]); w = pos @ M[:3, :3].T + M[:3, 3] if M is not None else pos
        t = w[idx[: len(idx) // 3 * 3].reshape(-1, 3)]
        out.append((d["seq"], t))
    return out
def cast(o, dirn, tris):
    best = (np.inf, None)
    for seq, T in tris:
        v0, e1, e2 = T[:, 0], T[:, 1] - T[:, 0], T[:, 2] - T[:, 0]
        p = np.cross(dirn, e2); det = (e1 * p).sum(1); ok = np.abs(det) > 1e-12
        inv = np.where(ok, 1 / np.where(ok, det, 1), 0); s = o - v0
        u = (s * p).sum(1) * inv; q = np.cross(s, e1); v = (q @ dirn) * inv; t = (e2 * q).sum(1) * inv
        hit = ok & (u >= 0) & (v >= 0) & (u + v <= 1) & (t > 0.01)
        if hit.any():
            k = np.argmin(np.where(hit, t, np.inf))
            if t[k] < best[0]: best = (t[k], seq)
    return best
if __name__ == "__main__":
    cap = ffxc.Capture(sys.argv[1]); V, P, VI = camera(cap); o = VI[:3, 3]; tris = world_tris(cap)
    print("camera", o.round(2), "triangles", sum(len(t) for _, t in tris))
    a = [float(x) for x in sys.argv[2:]]
    for px, py in zip(a[::2], a[1::2]):
        x = 2 * px / 1280 - 1; y = 1 - 2 * py / 720
        d = V[0, :3] * (x / P[0, 0]) + V[1, :3] * (y / P[1, 1]) - V[2, :3]; d /= np.linalg.norm(d)
        t, seq = cast(o, d, tris)
        print("pixel (%g, %g): " % (px, py) + ("hit draw %d at t=%.1f -> world %s" % (seq, t, (o + t * d).round(2)) if seq is not None else "no hit"))
