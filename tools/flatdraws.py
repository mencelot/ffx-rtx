"""Find the water (or any big sheet) in a captured frame.
   python flatdraws.py <capture.ffxc>
Lists the static scene draws that are flat (height under 2 % of their width), blended, or normal mapped, with pixel shader
hash, blend, textures, world bounds and the shader's bindings. Look the hash up with shader_find.py.
"""
import sys
import numpy as np
import ffxc

def main():
    cap = ffxc.Capture(sys.argv[1])
    for d in cap.draws:
        if not cap.is_main3d(d): continue
        v = cap.vs(d); p = cap.ps(d)
        if v.get("bones", -1) >= 0: continue
        a_pos, _ = ffxc.draw_attr(cap, d, "POSITION"); idx = ffxc.draw_indices(cap, d)
        W4 = cap.mat(d, v.get("world", -1))
        if a_pos is None or idx is None or W4 is None: continue
        buf, stride, off, fmt, nv = a_pos
        if idx.max() >= nv: continue
        lo, hi = int(idx.min()), int(idx.max())
        pos = ffxc.decode_attr(buf, stride, off, fmt, hi - lo + 1, lo)[:, :3]
        w = (np.c_[pos, np.ones(len(pos))] @ W4.T)[:, :3]
        lo3, hi3 = w.min(0), w.max(0); ext = hi3 - lo3
        flat = ext[1] / max(ext[0], ext[2], 1e-6); binds = p.get("binds", "")
        if flat < 0.02 or "Normal" in binds or d["blendEnable"]:
            print(f"seq {d['seq']:3d} n={d['count']:6d} ps={d['psHash']:016x} blend={d['blendEnable']}({d['srcBlend']},{d['destBlend']}) "
                  f"srv={[d[f'srv{i}'] for i in range(4)]} y {lo3[1]:.1f}..{hi3[1]:.1f} x {lo3[0]:.0f}..{hi3[0]:.0f} z {lo3[2]:.0f}..{hi3[2]:.0f} "
                  f"flat={flat:.3f}\n      {binds}")

if __name__ == "__main__":
    main()
