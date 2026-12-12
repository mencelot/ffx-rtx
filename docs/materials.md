# Materials: PBR maps for every surface texture

The game ships colour textures only. The real look needs normal, roughness and metal maps, made ahead of time for
every texture that can be on scenery or characters, so they are there the first time an area is visited.

None of the outputs are in the repository: they are derived from game assets. Everything below is regenerated
locally from an installed copy of the game. The working folder is `pbr\` beside `tools\` (ignored by git).

## How the host finds a texture's maps

The host names a texture by a content hash (FNV-1a 64 over the pixel data of all mips, started at
`DXGI format x 31 + width`). With `--pbr-dir <folder>` it looks for `<hash>_n.dds`, `<hash>_r.dds` and
`<hash>_m.dds` and puts them in the material's normal, roughness and metal slots. Sky, effects, water and the 2D
layer are left alone. A missing file simply means no map.

Because the hash depends only on the texture's bytes, it can be computed from the archive
([ffx-engine.md](ffx-engine.md), "Texture files").

## Pipeline

| Step | Tool | Result |
|---|---|---|
| 1. Index | `tools/tex_index.py` | `recon/tex_index.tsv`: every texture file with its hash. 44,394 files, 25,017 distinct, under a minute. Needs `tools/build_fnv.ps1` once (the hash in C) |
| 2. Export | `tools/tex_export.py pbr\all` | `pbr\all\src\<hash>.png` and `todo.tsv` in working order: textures already seen first, then areas in story order |
| 3. Cards | `tools/tex_cards.py pbr\all` | One 512 px picture per texture with file name, folder and size as a caption |
| 4. Classify | one small-model helper per card | A material class, confidence and layout per texture; `tools/tex_classes.py` merges the answers into `classes.tsv` |
| 5. Raw maps | `tools/pbrify_ffx.py` | Normal and roughness PNGs from the PBRify Remix models |
| 6. Tune and compress | `tools/pbr_tune.py pbr\all pbr\dds-all` | BC5 normals (unsigned octahedral), BC4 roughness and metal, tuned per material class |

`tools/pbr_export.py` and `tools/pbr_dds.py` are the small-scale versions of steps 2 and 6: textures of a few
captures, uncompressed output, for trying things.

### Which textures

Folders `map/`, `btlmap/`, `chr/`, `event/`, without 2D backdrops (`/2d/`), fonts and textures under 64 pixels:
15,822 distinct textures. After classification 12,825 are surfaces; effects, backdrops and liquids get no maps.

### Classification

Each helper sees one card and returns a class (stone masonry, rock, iron, gold, cloth, skin, wood, ...), a
confidence, and whether the picture is a character atlas. The file name on the card is a real hint
(`znkd06_stone_03`).

- A spot check of random labels found about 26 of 28 sound. Low-confidence labels were about 20 of 28: the wrong
  ones are pictures that carry no clue on their own (noise, a caustic, a lattice). Fixing those needs the mesh or
  scene the texture is used in.
- Cost observed: about 36,000 tokens per helper, 105 textures a minute with one batch running, 155 with two or
  three.

### Raw maps

`pbrify_ffx.py` needs a Python with CUDA PyTorch and `spandrel`, and the PBRify Remix model files (NormalV3,
RoughnessV2; by Kim2091, CC0), which are downloaded separately.

- Textures of 512 pixels and more get maps at their own size; only smaller ones are upscaled 4x first
  (`--upscale-below 512`). Upscaling everything below 1024 was 40 times slower with no visible gain on textures
  the remaster already ships large.
- Tiles of 1024 with 32 pixels of wrap padding.
- Half precision does not work: the outputs are NaN.
- Whole set: 13,473 textures. After that change the bulk of them took a little over two hours on an RTX 5080,
  sharing the GPU with test renders. Running a 4K replay at the same time fills 16 GB of graphics memory and
  stalls the generation.

### Tuning

Untuned maps are too strong and too uniform: cloth turns pebbled, ground grainy, and roughness does not tell
materials apart. `pbr_tune.py` sets, per class: normal strength (weak on cloth and skin, strong on rock), the
roughness centre and range, and metal.

Rules that came from mistakes:

- **No metal by colour on people or creatures.** A mask made from yellow-orange pixels caught skin, blond hair,
  fur and yellow cloth: silver skin, black hair patches. Elsewhere a colour mask needs high saturation.
- **Whole-texture metal** only with medium or high confidence and no non-metal material in the picture. Painted
  panels and creature armour labelled "iron" are not metal.
- **Partial metal values** (iron 0.5, gold 0.85). Full metal under a dark sky is black, and two near-identical
  plate textures with different labels showed as differently coloured blocks.
- Character textures are atlases (skin, cloth, hair, metal in one picture). They get conservative settings; real
  per-part masks are not done.

Result: 12,825 normal, 12,825 roughness and 1,228 metal maps, 11.6 GB. Loading the folder costs nothing
noticeable at start.

## Using the maps

```
python tools\show.py --fullscreen "--host-args=--look real"
```

or `--pbr-dir <folder>` with any look that has real lights. With specular switched off (the `rtx.conf` default)
roughness and metal show almost nothing; `--look real` turns reflections on.

## Open

- The 4,002 low-confidence labels.
- Per-part masks for character atlases.
- Six of 74 textures exported from captures were not found in the archive index (odd sizes; built at run time or
  among the few files the index cannot read).
