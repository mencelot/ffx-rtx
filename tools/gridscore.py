"""Score a tune/cropgrid sheet against its game column.
   python gridscore.py ../shots/tune-18.png [--cols N] [--rows R] [--grid 8x5]
The sheet is R rows (frames) x N columns (game first, then variants), all panels the same size. For every panel the
picture is cut into a grid of cells (the label strip at the top is skipped); per cell the mean colour is compared with
the game panel's cell. Printed per variant and frame: mean |luma error|, signed luma bias, mean chroma error (0..255),
and the luma contrast ratio (std of cell lumas, variant / game). Lower error is better; bias < 0 = too dark."""
import argparse
import numpy as np
from PIL import Image

LW = np.array([0.299, 0.587, 0.114])


def cells(p, gx, gy):
    h, w = p.shape[:2]; out = []
    for j in range(gy):
        for i in range(gx):
            c = p[int(h * j / gy):int(h * (j + 1) / gy), int(w * i / gx):int(w * (i + 1) / gx)]
            out.append(c.reshape(-1, 3).mean(0))
    return np.array(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("sheet"); ap.add_argument("--cols", type=int); ap.add_argument("--rows", type=int)
    ap.add_argument("--grid", default="8x5"); ap.add_argument("--aspect", type=float, default=16 / 9)
    a = ap.parse_args()
    img = np.asarray(Image.open(a.sheet).convert("RGB")).astype(float)
    H, W = img.shape[:2]
    rows = a.rows; cols = a.cols
    if not rows and not cols: raise SystemExit("give --cols or --rows")
    if cols and not rows: rows = max(1, round(H / (W / cols / a.aspect)))
    if rows and not cols: cols = max(1, round(W / (H / rows * a.aspect)))
    gx, gy = map(int, a.grid.split("x"))
    ph, pw = H // rows, W // cols; skip = max(1, ph // 20)
    print("%d rows x %d cols, panel %dx%d, grid %dx%d" % (rows, cols, pw, ph, gx, gy))
    tot = np.zeros((cols, 3))
    for r in range(rows):
        panels = [img[r * ph + skip:(r + 1) * ph, c * pw:(c + 1) * pw] for c in range(cols)]
        g = cells(panels[0], gx, gy); gl = g @ LW
        line = []
        for c in range(1, cols):
            v = cells(panels[c], gx, gy); vl = v @ LW
            err = np.abs(vl - gl).mean(); bias = (vl - gl).mean()
            chroma = np.abs((v - vl[:, None]) - (g - gl[:, None])).mean()
            contrast = vl.std() / max(gl.std(), 1e-6)
            tot[c] += (err, chroma, contrast)
            line.append("%5.1f %+6.1f c%4.1f x%.2f" % (err, bias, chroma, contrast))
        print("row %d: " % r + " | ".join(line))
    print("mean : " + " | ".join("%5.1f        c%4.1f x%.2f" % tuple(tot[c] / rows) for c in range(1, cols)))


if __name__ == "__main__":
    main()
