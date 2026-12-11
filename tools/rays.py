"""What is in front of the camera in a captured frame?
   python rays.py <capture.ffxc> ["x,y;x,y;..."]
Casts five rays (or one per given screen point, NDC -1..1 with y up) from the captured eye (screen centre and four offsets) against the world-space triangles of every scene draw
and lists the nearest hits per ray: distance, draw seq, which side of the triangle is hit, and the draw's cull and blend state.
A nearest hit on the side the game culls means the game's camera looks through that surface (it sits behind a back face),
which a path tracer only reproduces when the mesh is sent single sided (host --cull).
"""
import sys
import numpy as np
import ffxc

def main():
    cap = ffxc.Capture(sys.argv[1])
    meshes = []; sc0 = None
    for d in cap.draws:
        if not cap.is_main3d(d): continue
        v = cap.vs(d); sc = cap.scene(d)
        a_pos, _ = ffxc.draw_attr(cap, d, "POSITION"); idx = ffxc.draw_indices(cap, d)
        if a_pos is None or idx is None or sc is None: continue
        buf, stride, off, fmt, nv = a_pos
        if idx.max() >= nv: continue
        pos = ffxc.decode_attr(buf, stride, off, fmt, nv)[:, :3]
        skinned = v.get("bones", -1) >= 0
        if skinned:
            pos = ffxc.skin(cap, d, pos, nv)
            if pos is None: continue
        else:
            W4 = cap.mat(d, v.get("world", -1))
            if W4 is None: continue
            pos = (np.c_[pos, np.ones(len(pos))] @ W4.T)[:, :3]
        if sc0 is None: sc0 = sc
        meshes.append((d, pos, idx.reshape(-1, 3), skinned))
    if sc0 is None: print("no scene draws"); return
    eye = sc0["eye"]; inv = np.linalg.inv(sc0["viewProj"])
    def unproj(x, y, z):
        p = inv @ np.array([x, y, z, 1.0]); return p[:3] / p[3]
    print("eye", eye.round(2), "scene draws", len(meshes))
    pts = [(0, 0), (-0.6, 0), (0.6, 0), (0, 0.6), (0, -0.6)]
    if len(sys.argv) > 2:   # own screen points: "x,y;x,y" in NDC (-1..1, y up)
        pts = [tuple(float(c) for c in p.split(",")) for p in sys.argv[2].split(";")]
    for nx, ny in pts:
        dr = unproj(nx, ny, 0.8) - unproj(nx, ny, 0.2); dr /= np.linalg.norm(dr)
        if np.dot(dr, unproj(nx, ny, 0.5) - eye) < 0: dr = -dr
        hits = []
        for d, pos, tri, skinned in meshes:   # Moeller-Trumbore, all triangles of the draw at once
            p0 = pos[tri[:, 0]]; e1 = pos[tri[:, 1]] - p0; e2 = pos[tri[:, 2]] - p0
            h = np.cross(dr, e2); det = (e1 * h).sum(1)
            ok = np.abs(det) > 1e-12; f = np.where(ok, 1 / np.where(ok, det, 1), 0)
            s = eye - p0; u = f * (s * h).sum(1); q = np.cross(s, e1); w = f * (q @ dr); t = f * (e2 * q).sum(1)
            m = ok & (u >= 0) & (w >= 0) & (u + w <= 1) & (t > 1e-4)
            if m.any():
                k = np.where(m)[0][np.argmin(t[m])]; n = np.cross(e1[k], e2[k])
                hits.append((t[k], d, "side A" if np.dot(n, dr) < 0 else "side B", skinned, int(m.sum())))
        hits.sort(key=lambda x: x[0])
        print(f"ray ndc ({nx:+.1f},{ny:+.1f}) dir {dr.round(3)}:")
        for t, d, side, skinned, n in hits[:7]:
            print(f"   t={t:8.2f} seq {d['seq']:3d} {'skinned' if skinned else 'static '} {side} cull={d['cull']} frontCCW={d['frontCCW']} "
                  f"blend={d['blendEnable']}({d['srcBlend']},{d['destBlend']}) ps={d['psHash']:016x} tex={d['srv0']} n={d['count']} hits={n}")
    print("side A / side B: the two faces of a triangle; draws that share cull state show the same side to the game's camera.")

if __name__ == "__main__":
    main()
