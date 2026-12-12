"""Normal and roughness maps for exported textures with Kim2091's PBRify Remix models (CC0).

    <python with CUDA torch and spandrel> pbrify_ffx.py <PBRify Models dir> <src dir with <hash>.png> <out dir> [--upscale-below N] [hashes ... | @list.tsv]

--upscale-below N (default 1024): textures whose longer side is under N are upscaled 4x first. 1024 costs about 20 s for a
512 texture (maps made at 2048, reduced to 1024) and would take days for all 15,822; 512 makes the maps of 512 textures at
their own size and is what the full run uses (12 Dec 2026).

Writes <hash>_normal_dx.png (DirectX tangent space) and <hash>_roughness.png into <out dir>, as PBRify's chain names
them. Differences from the chain, for this game's textures:
  - A texture whose longer side is at least 1024 is NOT upscaled first: the HD Remaster's textures are already large,
    and 4x of 2048 would be 8192. Smaller ones are upscaled 4x for the map models and the maps reduced to 1024.
  - Every model input is padded by wrapping (most scenery textures tile), so the maps have no seam at the edges.
  - Large inputs go through the models in overlapping tiles to bound video memory.
A hash whose roughness map exists is skipped; files are written under a temporary name and renamed, so a stopped run
leaves no half-written map.
"""
import os, sys
import numpy as np, torch
from PIL import Image, ImageFilter
from spandrel import ModelLoader

PAD, TILE, OVERLAP = 32, 1024, 64


def main():
    models, src_dir, out_dir, names = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
    below = 1024
    if names and names[0] == '--upscale-below': below, names = int(names[1]), names[2:]
    os.makedirs(out_dir, exist_ok=True)
    if names and names[0].startswith('@'):   # @file: hashes in the first column, in the order to work through (a header line 'hash' is skipped)
        names = [l.split('\t')[0].strip() for l in open(names[0][1:], encoding='utf-8') if l.strip() and not l.startswith('hash')]
    if not names:
        names = sorted(f[:-4] for f in os.listdir(src_dir) if f.lower().endswith('.png'))
    dev = torch.device('cuda' if torch.cuda.is_available() else 'cpu')
    print('device', dev, torch.__version__, '-', len(names), 'textures', flush=True)
    if dev.type != 'cuda':
        sys.exit('no CUDA device seen by torch: stopping (the CPU would take hours)')

    def load(f):
        m = ModelLoader().load_from_file(os.path.join(models, f))
        m.to(dev).eval()
        print(f, m.architecture.name, 'scale', m.scale, flush=True)
        return m

    def run_tile(m, a):
        t = torch.from_numpy(a).permute(2, 0, 1)[None].to(dev)
        with torch.no_grad():
            o = m(t)
        return o[0].clamp(0, 1).permute(1, 2, 0).float().cpu().numpy()

    def run(m, img):
        """img: float32 HxWx3 in 0..1. Wrap padded, tiled, returns the model's output for the unpadded picture."""
        s = m.scale
        a = np.pad(img, ((PAD, PAD), (PAD, PAD), (0, 0)), mode='wrap')
        H, W = a.shape[:2]
        if max(H, W) <= TILE + 2 * PAD:
            o = run_tile(m, a)
        else:
            o = np.zeros((H * s, W * s, 3), np.float32)
            wsum = np.zeros((H * s, W * s, 1), np.float32)
            step = TILE - OVERLAP
            for y in range(0, H, step):
                for x in range(0, W, step):
                    y1, x1 = min(H, y + TILE), min(W, x + TILE)
                    y0, x0 = max(0, y1 - TILE), max(0, x1 - TILE)
                    r = run_tile(m, np.ascontiguousarray(a[y0:y1, x0:x1]))
                    th, tw = r.shape[:2]
                    wy = np.minimum(np.arange(th) + 1, th - np.arange(th)).clip(max=OVERLAP * s // 2).astype(np.float32)
                    wx = np.minimum(np.arange(tw) + 1, tw - np.arange(tw)).clip(max=OVERLAP * s // 2).astype(np.float32)
                    wgt = (wy[:, None] * wx[None, :])[:, :, None]
                    o[y0 * s:y0 * s + th, x0 * s:x0 * s + tw] += r * wgt
                    wsum[y0 * s:y0 * s + th, x0 * s:x0 * s + tw] += wgt
            o /= np.maximum(wsum, 1e-6)
        return o[PAD * s:(H - PAD) * s, PAD * s:(W - PAD) * s]

    def save(im, path):
        im.save(path + '.tmp', 'PNG')
        os.replace(path + '.tmp', path)

    up = load('4x-PBRify-UpscalerV4.safetensors')
    nm = load('1x-PBRify_NormalV3.pth')
    rm = load('1x-PBRify_RoughnessV2.pth')
    done = failed = skipped = 0
    for i, name in enumerate(names, 1):
        rough = os.path.join(out_dir, name + '_roughness.png')
        if os.path.exists(rough):
            skipped += 1
            continue
        try:
            src = Image.open(os.path.join(src_dir, name + '.png')).convert('RGB')
            a = np.asarray(src, dtype=np.float32) / 255.0
            upscaled = max(src.size) < below
            if upscaled:
                a = run(up, a)
            n = run(nm, a) * 2 - 1
            n /= np.maximum(np.linalg.norm(n, axis=2, keepdims=True), 1e-6)          # chain: normalize_normal_map
            nimg = Image.fromarray(((n * 0.5 + 0.5) * 255 + 0.5).astype(np.uint8)).filter(ImageFilter.GaussianBlur(0.8))   # chain: blur 0.8
            rimg = Image.fromarray((run(rm, a) * 255 + 0.5).astype(np.uint8)).convert('L')
            if upscaled and max(nimg.size) > 1024:
                k = 1024 / max(nimg.size)
                size = (max(1, round(nimg.size[0] * k)), max(1, round(nimg.size[1] * k)))
                nimg, rimg = nimg.resize(size, Image.LANCZOS), rimg.resize(size, Image.LANCZOS)
            save(nimg, os.path.join(out_dir, name + '_normal_dx.png'))
            save(rimg, rough)
            done += 1
            print('[%d/%d] %s %s -> maps %s%s' % (i, len(names), name, src.size, nimg.size, ' (4x upscaled first)' if upscaled else ''), flush=True)
        except Exception as e:  # one bad texture must not stop the batch
            failed += 1
            print('[%d/%d] FAILED %s: %s' % (i, len(names), name, e), flush=True)
        torch.cuda.empty_cache()
    print('finished: %d made, %d already there, %d failed' % (done, skipped, failed), flush=True)


if __name__ == '__main__':
    main()
