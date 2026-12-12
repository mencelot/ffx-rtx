"""Tuned, compressed PBR maps for the host's --pbr-dir, from PBRify's raw maps and the material classification.
   python pbr_tune.py <pbr/all dir> <dds dir> [--only-classified] [--limit N] [--force]

For every texture in <pbr/all>/todo.tsv whose raw maps exist in <pbr/all>/maps:
  <hash>_n.dds  BC5, unsigned octahedral normals (the encoding the Remix runtime reads); bump strength set per material
  <hash>_r.dds  BC4 roughness: PBRify's detail (x 1.25) around the material's own level
  <hash>_m.dds  BC4 metal, only where there is metal
PBRify alone gives nearly the same roughness for everything and no metal (found on the OpenKeeper textures, and again
here), so the level comes from the material: <pbr/all>/classes.tsv (tools/tex_classes.py). A texture not classified yet
gets neutral values by its folder and is redone when its class arrives: <dds dir>/state.tsv records what each texture
was made from. Materials that are not a physical surface (backdrop, effect) and water surfaces get no maps.
The values are a starting point taken from the OpenKeeper round (C:\\ok\\pbr\\materials-work\\README.txt) and meant to be
tuned by eye under real light."""
import sys, os, struct, pathlib, time
from multiprocessing import Pool
import numpy as np

# material: (roughness level, bump strength, metal). Metal below 1 (version 4): the game's iron is painted, worn plate. As pure metal
# it shows only what it reflects, and under a night sky that is nothing: the salvage ship's deck came out as black tiles.
MATERIALS = {
    "dirt": (0.92, 0.80, 0), "sand": (0.90, 0.55, 0), "rock": (0.86, 1.00, 0), "stone_masonry": (0.78, 0.85, 0),
    "stone_polished": (0.40, 0.45, 0), "wood": (0.74, 0.70, 0), "metal_iron": (0.46, 0.55, 0.5), "metal_gold": (0.30, 0.50, 0.85),
    "gem_glass": (0.12, 0.25, 0), "ice": (0.18, 0.40, 0), "snow": (0.82, 0.45, 0), "cloth": (0.92, 0.30, 0),
    "leather": (0.62, 0.45, 0), "skin": (0.55, 0.20, 0), "hide_scales": (0.55, 0.60, 0), "fur_hair": (0.72, 0.30, 0),
    "flesh_wet": (0.36, 0.50, 0), "bone": (0.66, 0.55, 0), "plant": (0.82, 0.55, 0),
}
NO_MAPS = ("backdrop", "effect", "liquid")
SHINE = {"matte": 0.04, "satin": 0.0, "glossy": -0.18, "wet": -0.30, "": 0.0}
RELIEF = {"flat": 0.35, "low": 0.65, "medium": 1.0, "high": 1.25, "": 1.0}
DEFAULT_SCENERY = (0.80, 0.60, 0)      # not classified yet: a matt, moderately bumpy surface
DEFAULT_CHARACTER = (0.66, 0.25, 0)    # not classified yet: skin, cloth and hair in one picture
VERSION = "4"   # 2: whole-texture metal only when the class is sure and the picture holds nothing but metal
                # 3: no gold-by-colour mask on people and creatures (it caught skin, blond hair, fur and yellow cloth: Kimahri's mane
                #    black, Lulu's skin silver under the real light, 12 Dec 2026)

def halve(a):
    h, w = a.shape[:2]
    if h > 1: a = (a[0:h // 2 * 2:2] + a[1:h // 2 * 2:2]) * 0.5
    if w > 1: a = (a[:, 0:w // 2 * 2:2] + a[:, 1:w // 2 * 2:2]) * 0.5
    return a

def bc4_blocks(g):
    """g: HxW uint8 (any size) -> BC4 bytes. Endpoints are the block's max and min, eight levels between them."""
    h, w = g.shape; H, W = (h + 3) // 4 * 4, (w + 3) // 4 * 4
    if (H, W) != (h, w): g = np.pad(g, ((0, H - h), (0, W - w)), mode="edge")
    b = g.reshape(H // 4, 4, W // 4, 4).transpose(0, 2, 1, 3).reshape(-1, 16).astype(np.int32)
    hi = b.max(1); lo = b.min(1); span = np.maximum(hi - lo, 1)
    k = ((hi[:, None] - b) * 7 + span[:, None] // 2) // span[:, None]            # 0 = max ... 7 = min
    idx = np.where(k == 0, 0, np.where(k == 7, 1, k + 1)).astype(np.uint64)
    idx[hi == lo] = 0
    bits = np.zeros(len(b), np.uint64)
    for i in range(16): bits |= idx[:, i] << np.uint64(3 * i)
    out = np.zeros((len(b), 8), np.uint8); out[:, 0] = hi; out[:, 1] = lo
    for i in range(6): out[:, 2 + i] = (bits >> np.uint64(8 * i)) & np.uint64(255)
    return out

def write_dds(path, levels, fmt):
    """levels: list of arrays (HxW for BC4 = DXGI 80, HxWx2 for BC5 = DXGI 83), largest first."""
    h, w = levels[0].shape[:2]; top = max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * (8 if fmt == 80 else 16)
    hdr = [0] * 31; hdr[0] = 124; hdr[1] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000
    hdr[2], hdr[3], hdr[4], hdr[6] = h, w, top, len(levels); hdr[18] = 32; hdr[19] = 0x4; hdr[20] = struct.unpack("<I", b"DX10")[0]
    hdr[26] = 0x1000 | (0x400008 if len(levels) > 1 else 0)
    with open(path + ".tmp", "wb") as f:
        f.write(b"DDS " + struct.pack("<31I", *hdr) + struct.pack("<5I", fmt, 3, 0, 1, 0))
        for a in levels:
            if fmt == 80: f.write(bc4_blocks(a).tobytes())
            else: f.write(np.concatenate([bc4_blocks(a[:, :, 0]), bc4_blocks(a[:, :, 1])], 1).tobytes())
    os.replace(path + ".tmp", path)

def octa(n):
    n = n / np.maximum(np.linalg.norm(n, axis=2, keepdims=True), 1e-6); z = np.abs(n[:, :, 2])
    p = n[:, :, :2] / np.maximum(np.abs(n[:, :, 0]) + np.abs(n[:, :, 1]) + z, 1e-6)[:, :, None]
    o = np.stack([p[:, :, 0] + p[:, :, 1], p[:, :, 0] - p[:, :, 1]], 2) * 0.5 + 0.5
    return np.clip(o * 255.0 + 0.5, 0, 255).astype(np.uint8)

def recipe(cls, path):
    """(roughness level, bump strength, metal 0/1, gold parts, signature) or None for no maps."""
    if cls is None:
        r, s, m = DEFAULT_CHARACTER if path.startswith(("chr/", "event/")) else DEFAULT_SCENERY
        return r, s, m, False, "v%s default" % VERSION
    mat, present, parts, layout, shine, relief, conf = cls
    if mat in NO_MAPS or mat not in MATERIALS: return None
    r, s, m = MATERIALS[mat]
    others = [x for x in present.split(",") if x in MATERIALS and x != mat]
    if layout == "character_atlas" and others:   # several materials in one picture: lean towards the mix
        r = 0.6 * r + 0.4 * sum(MATERIALS[x][0] for x in others) / len(others); s = min(s, 0.35); m = 0
    # Metal for the whole picture is the costliest mistake under path tracing (leather or paint turned into a mirror), so it needs a
    # sure class and no other kind of material in the picture; otherwise the metal's roughness stays and the metal flag goes.
    # Version 4: scenery whose main material is metal keeps the (partial) metal when other materials are in the picture too. Two
    # near-identical deck plate textures, one labelled iron and one iron with rock, alternated as black and grey tiles.
    scenery_mix = layout != "character_atlas" and not path.startswith(("chr/", "event/")) and conf == "high"
    if m and (conf == "low" or (any(not x.startswith("metal") for x in others) and not scenery_mix)): m = 0
    r = min(1.0, max(0.05, r + SHINE.get(shine, 0.0))); s *= RELIEF.get(relief, 1.0)
    living = layout == "character_atlas" or path.startswith(("chr/pc/", "chr/npc/", "chr/mon/", "chr/sum/", "event/"))
    gold = "gold" in parts.split(",") and not m and not living
    return r, s, m, gold, "v%s %s|%s|%s|%s|%s|%s|%s" % (VERSION, mat, present, parts, layout, shine, relief, conf)

def make(job):
    from PIL import Image, ImageFilter
    hh, path, cls, root, dst = job
    rec = recipe(cls, path)
    if rec is None:   # not a surface: maps made before its class arrived are set aside, not loaded
        for letter in "nrm":
            old = os.path.join(dst, hh + "_" + letter + ".dds")
            if os.path.exists(old): os.replace(old, old + ".unused")
        return hh, "none"
    level, strength, metal, gold, sig = rec
    try:
        n = np.asarray(Image.open(os.path.join(root, "maps", hh + "_normal_dx.png")).convert("RGB"), np.float32) / 255.0 * 2.0 - 1.0
        n[:, :, :2] *= strength; n[:, :, 2] = np.maximum(n[:, :, 2], 0.05)
        levels = []
        while True:
            levels.append(octa(n))
            if n.shape[0] == 1 and n.shape[1] == 1: break
            n = halve(n)
        write_dds(os.path.join(dst, hh + "_n.dds"), levels, 83)
        g = np.asarray(Image.open(os.path.join(root, "maps", hh + "_roughness.png")).convert("L"), np.float32) / 255.0
        r = np.clip(level + (g - g.mean()) * 1.25, 0.03, 1.0)
        mm = None
        if metal: mm = np.full_like(r, float(metal))
        elif gold:   # gold-coloured parts of a mixed texture: yellow to orange, saturated, not dark
            src = Image.open(os.path.join(root, "src", hh + ".png")).convert("RGB").resize((r.shape[1], r.shape[0]), Image.LANCZOS)
            hsv = np.asarray(src.convert("HSV"), np.float32) / 255.0
            k = ((hsv[:, :, 0] > 0.07) & (hsv[:, :, 0] < 0.17) & (hsv[:, :, 1] > 0.50) & (hsv[:, :, 2] > 0.38)).astype(np.float32)
            mm = np.asarray(Image.fromarray((k * 255).astype(np.uint8)).filter(ImageFilter.GaussianBlur(1.5)), np.float32) / 255.0
            if mm.mean() < 0.01: mm = None
            else: r = r * (1 - mm) + np.clip(0.32 + (g - g.mean()) * 1.25, 0.03, 1.0) * mm
        for arr, letter in ((r, "r"), (mm, "m")):
            if arr is None:
                old = os.path.join(dst, hh + "_m.dds")
                if letter == "m" and os.path.exists(old): os.replace(old, old + ".unused")
                continue
            a = arr * 255.0; levels = []
            while True:
                levels.append(np.clip(a + 0.5, 0, 255).astype(np.uint8))
                if a.shape[0] == 1 and a.shape[1] == 1: break
                a = halve(a)
            write_dds(os.path.join(dst, hh + "_" + letter + ".dds"), levels, 80)
        return hh, sig
    except Exception as e:
        return hh, "FAILED %r" % (e,)

def main():
    root = pathlib.Path(sys.argv[1]); dst = pathlib.Path(sys.argv[2]); dst.mkdir(parents=True, exist_ok=True)
    only = "--only-classified" in sys.argv; force = "--force" in sys.argv
    limit = int(sys.argv[sys.argv.index("--limit") + 1]) if "--limit" in sys.argv else 0
    classes = {}
    if (root / "classes.tsv").exists():
        for l in open(root / "classes.tsv", encoding="utf-8").read().splitlines()[1:]:
            p = l.split("\t"); classes[p[1]] = (p[2], p[3], p[4], p[5], p[6], p[7], p[8])
    state = {}
    if (dst / "state.tsv").exists():
        for l in open(dst / "state.tsv", encoding="utf-8").read().splitlines():
            p = l.split("\t")
            if len(p) == 2: state[p[0]] = p[1]
    jobs = []
    for l in open(root / "todo.tsv", encoding="utf-8").read().splitlines()[1:]:
        p = l.split("\t"); hh, path = p[0], p[7]; cls = classes.get(hh)
        if only and cls is None: continue
        if not (root / "maps" / (hh + "_roughness.png")).exists(): continue
        rec = recipe(cls, path); sig = rec[4] if rec else "none"
        if not force and state.get(hh) == sig: continue
        jobs.append((hh, path, cls, str(root), str(dst)))
        if limit and len(jobs) >= limit: break
    t0 = time.time(); made = none = bad = 0
    with Pool(10) as pool:
        for hh, sig in pool.imap_unordered(make, jobs, chunksize=4):
            if sig.startswith("FAILED"): bad += 1; print(hh, sig, flush=True); continue
            state[hh] = sig; made += sig != "none"; none += sig == "none"
    with open(dst / "state.tsv", "w", encoding="utf-8", newline="\n") as f:
        for hh in sorted(state): f.write("%s\t%s\n" % (hh, state[hh]))
    print("%d textures: %d given maps, %d left without (not a surface), %d failed, %.0f s; %d in state.tsv" % (len(jobs), made, none, bad, time.time() - t0, len(state)))

if __name__ == "__main__":
    main()
