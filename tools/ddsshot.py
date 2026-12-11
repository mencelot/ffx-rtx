"""Convert a Remix screenshot DDS (Screenshots/*.dds; RGBA16F as FourCC 113, or RGBA8) to PNG.
   python ddsshot.py <in.dds> <out.png> [--gamma 2.2]   (post-tonemapping images are linear: gamma applied by default)"""
import struct, sys, numpy as np
from PIL import Image
def load(path, gamma=2.2):
    b = open(path, 'rb').read()
    h = struct.unpack_from('<31I', b, 4); w, hh = h[3], h[2]; fourcc = struct.unpack_from('<I', b, 84)[0]; off = 128
    if fourcc == 0x30315844: fmt = struct.unpack_from('<I', b, 128)[0]; off = 148
    else: fmt = {113: 10, 116: 2}.get(fourcc, 28 if h[21] == 32 else None)
    if fmt == 10: a = np.frombuffer(b, np.float16, w * hh * 4, off).reshape(hh, w, 4)[:, :, :3].astype(np.float32)
    elif fmt == 2: a = np.frombuffer(b, np.float32, w * hh * 4, off).reshape(hh, w, 4)[:, :, :3]
    elif fmt in (28, 29): return np.frombuffer(b, np.uint8, w * hh * 4, off).reshape(hh, w, 4)[:, :, :3].copy()
    else: raise ValueError(f'format {fourcc}/{fmt}')
    a = np.clip(np.nan_to_num(a), 0, 1)
    if gamma: a = a ** (1 / gamma)
    return (a * 255 + 0.5).astype(np.uint8)
if __name__ == '__main__':
    g = float(sys.argv[sys.argv.index('--gamma') + 1]) if '--gamma' in sys.argv else 2.2
    a = load(sys.argv[1], g); Image.fromarray(a).save(sys.argv[2]); print(sys.argv[2], a.shape, 'mean', a.mean(axis=(0, 1)))
