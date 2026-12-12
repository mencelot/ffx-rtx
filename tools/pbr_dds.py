"""Convert PBR map PNGs into the DDS files the Remix runtime reads, named for the host's --pbr-dir.

    python pbr_dds.py <maps dir> <dds dir>

  <hash>_normal_dx.png  -> <hash>_n.dds   DirectX tangent-space normals re-encoded as unsigned octahedral in red/green
                                          (the only normal encoding the 1.6.1 runtime decodes), blue 0
  <hash>_roughness.png  -> <hash>_r.dds   red channel, linear
  <hash>_metallic.png   -> <hash>_m.dds   red channel, linear (made by the material tuning, not by PBRify)
Uncompressed B8G8R8A8 with a full mip chain. Normal mips are made from averaged, renormalised vectors, not from the
encoded values. A DDS newer than its PNG is left alone.
"""
import os, struct, sys
import numpy as np
from PIL import Image


def write_dds(path, levels):
    h, w = levels[0].shape[:2]
    hdr = [0] * 31
    hdr[0] = 124
    hdr[1] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x8
    hdr[2], hdr[3], hdr[4], hdr[6] = h, w, w * 4, len(levels)
    hdr[18], hdr[19], hdr[21] = 32, 0x41, 32
    hdr[22], hdr[23], hdr[24], hdr[25] = 0xff0000, 0xff00, 0xff, 0xff000000
    hdr[26] = 0x1000 | (0x400008 if len(levels) > 1 else 0)
    with open(path + '.tmp', 'wb') as f:
        f.write(b'DDS ' + struct.pack('<31I', *hdr))
        for a in levels:
            f.write(np.ascontiguousarray(a[:, :, [2, 1, 0, 3]]).tobytes())   # RGBA -> BGRA
    os.replace(path + '.tmp', path)


def halve(a):
    h, w = a.shape[:2]
    h2, w2 = max(1, h // 2), max(1, w // 2)
    a = a[:h2 * 2 if h > 1 else 1, :w2 * 2 if w > 1 else 1]
    if h > 1:
        a = (a[0::2] + a[1::2]) * 0.5
    if w > 1:
        a = (a[:, 0::2] + a[:, 1::2]) * 0.5
    return a


def encode_normal(n):
    """Unit vectors (z towards the viewer) -> the runtime's unsigned octahedral encoding, as RGBA bytes."""
    n = n / np.maximum(np.linalg.norm(n, axis=2, keepdims=True), 1e-6)
    z = np.abs(n[:, :, 2])                                      # inward normals mirrored, as the toolkit does
    p = n[:, :, :2] / np.maximum(np.abs(n[:, :, 0]) + np.abs(n[:, :, 1]) + z, 1e-6)[:, :, None]
    o = np.stack([p[:, :, 0] + p[:, :, 1], p[:, :, 0] - p[:, :, 1]], 2) * 0.5 + 0.5
    out = np.zeros(n.shape[:2] + (4,), np.uint8)
    out[:, :, :2] = np.clip(o * 255.0 + 0.5, 0, 255).astype(np.uint8)
    out[:, :, 3] = 255
    return out


def grey_levels(img):
    a = np.asarray(img.convert('L'), np.float32)
    levels = []
    while True:
        g = np.clip(a + 0.5, 0, 255).astype(np.uint8)
        levels.append(np.stack([g, g, g, np.full_like(g, 255)], 2))
        if a.shape[0] == 1 and a.shape[1] == 1:
            return levels
        a = halve(a)


def normal_levels(img):
    n = np.asarray(img.convert('RGB'), np.float32) / 255.0 * 2.0 - 1.0
    levels = []
    while True:
        levels.append(encode_normal(n))
        if n.shape[0] == 1 and n.shape[1] == 1:
            return levels
        n = halve(n)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    os.makedirs(dst, exist_ok=True)
    made = kept = 0
    for f in sorted(os.listdir(src)):
        for suffix, letter, fn in (('_normal_dx.png', 'n', normal_levels), ('_roughness.png', 'r', grey_levels), ('_metallic.png', 'm', grey_levels)):
            if not f.endswith(suffix):
                continue
            s = os.path.join(src, f)
            d = os.path.join(dst, f[:-len(suffix)] + '_' + letter + '.dds')
            if os.path.exists(d) and os.path.getmtime(d) >= os.path.getmtime(s):
                kept += 1
                continue
            write_dds(d, fn(Image.open(s)))
            made += 1
    print('%d DDS written, %d up to date' % (made, kept))


if __name__ == '__main__':
    main()
