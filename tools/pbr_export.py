"""Export the colour textures of scene and character draws from captures, named by the host's content hash.

    python pbr_export.py <out dir> <capture.ffxc> [more captures]

Writes <hash>.png (top mip, RGBA) for every texture bound to slot 0 of a main-scene draw that the host sends as an
opaque or character material, and index.tsv (hash, size, format, kind, draws, captures). The hash is the one the host
uses for its texture cache (ffxhost.cpp, DdsFor): FNV-1a over all mips, seeded with format * 31 + width. It names the
PBR maps made from the picture (pbrify_ffx.py, pbr_dds.py), which the host finds again by the same hash.
A texture already exported is not written again; index.tsv is merged.
"""
import io, os, struct, sys
import numpy as np
from PIL import Image
import ffxc

FOURCC = {71: b'DXT1', 72: b'DXT1', 74: b'DXT3', 75: b'DXT3', 77: b'DXT5', 78: b'DXT5'}
MASK = (1 << 64) - 1


def fnv(data, seed):
    h = seed & MASK
    for b in data:
        h = ((h ^ b) * 1099511628211) & MASK
    return h


def decode(t):
    w, h, fmt = t['w'], t['h'], t['fmt']
    top = t['data'][0]
    if fmt in FOURCC:
        bs = 8 if FOURCC[fmt] == b'DXT1' else 16
        size = max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * bs
        hdr = (b'DDS ' + struct.pack('<7I', 124, 0x1007 | 0x80000, h, w, size, 0, 1) + b'\0' * 44 +
               struct.pack('<2I', 32, 4) + FOURCC[fmt] + b'\0' * 20 + struct.pack('<I', 0x1000) + b'\0' * 16)
        return Image.open(io.BytesIO(hdr + top[:size])).convert('RGBA')
    if fmt in (28, 29, 87, 91):
        a = np.frombuffer(top, np.uint8, w * h * 4).reshape(h, w, 4)
        if fmt in (87, 91):
            a = a[:, :, [2, 1, 0, 3]]
        return Image.fromarray(a.copy(), 'RGBA')
    return None


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    index = {}
    ipath = os.path.join(out, 'index.tsv')
    if os.path.exists(ipath):
        for line in open(ipath, encoding='utf-8').read().splitlines()[1:]:
            f = line.split('\t')
            index[f[0]] = dict(w=int(f[1]), h=int(f[2]), fmt=int(f[3]), kind=set(f[4].split('+')), draws=int(f[5]), caps=set(f[6].split(',')))
    for path in sys.argv[2:]:
        cap = ffxc.Capture(path)
        name = os.path.basename(path)[:-5]
        seen = {}
        for d in cap.draws:
            if not cap.is_main3d(d):
                continue
            skinned = cap.vs(d).get('bones', -1) >= 0
            if d['blendEnable'] and not skinned:      # blended scenery: effects, glow sheets, water
                continue
            t = cap.textures.get(d['srv0'])
            if not t:
                continue
            e = seen.setdefault(d['srv0'], dict(t=t, kinds=set(), n=0))
            e['kinds'].add('chr' if skinned else 'env')
            e['n'] += 1
        new = 0
        for tid, e in seen.items():
            t = e['t']
            hh = '%016x' % fnv(b''.join(t['data']), t['fmt'] * 31 + t['w'])
            rec = index.setdefault(hh, dict(w=t['w'], h=t['h'], fmt=t['fmt'], kind=set(), draws=0, caps=set()))
            rec['kind'] |= e['kinds']
            rec['draws'] += e['n']
            rec['caps'].add(name)
            png = os.path.join(out, hh + '.png')
            if not os.path.exists(png):
                im = decode(t)
                if im is None:
                    print('  format %d not decoded: texture %d' % (t['fmt'], tid))
                    continue
                im.save(png + '.tmp', 'PNG')
                os.replace(png + '.tmp', png)
                new += 1
        print('%s: %d textures, %d new' % (name, len(seen), new), flush=True)
    with open(ipath + '.tmp', 'w', encoding='utf-8') as f:
        f.write('hash\tw\th\tfmt\tkind\tdraws\tcaptures\n')
        for hh, r in sorted(index.items()):
            f.write('%s\t%d\t%d\t%d\t%s\t%d\t%s\n' % (hh, r['w'], r['h'], r['fmt'], '+'.join(sorted(r['kind'])), r['draws'], ','.join(sorted(r['caps']))))
    os.replace(ipath + '.tmp', ipath)
    print('index: %d textures' % len(index))


if __name__ == '__main__':
    main()
