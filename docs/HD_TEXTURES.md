# HD textures

`hd_textures=2|3|4` draws the picture at 2-4 times the Genesis's resolution (a 320x224 view is
1280x896 at 4) and lets you replace the game's 8x8 tiles with PNGs you drew or painted by hand.
Where the pack has no PNG for a tile, the original's pixels are shown enlarged, so you can work
on a few tiles at a time.

The game, its 1x picture (screenshots, captures, hashes), the 16:9 view, `high_fps` and online play
are untouched: this is presentation only. Players 3 and 4's extra sprites are not replaced.

## How a tile is named

The renderer tells, for every pixel, which of the game's 8x8 patterns drew it. The pattern's name is
a hash of its 32 bytes (`p<16 hex digits>.png`), so one picture serves every place the tile is used and
every way it is flipped; a sprite is simply the tiles it is built from.

```
hdtex/                          beside XMen2.exe (or the folder in $XMEN2_HD_DIR)
  p3fa81c2d9b7e4a10.png         art for a tile: any square size that is a multiple of 8 (32x32 at 4x)
  p3fa81c2d9b7e4a10_c1b2c3d4e.png   (optional) art for this tile only while it is drawn with that palette line
  index.tsv                     which palette each base PNG was painted with (written by tools/hdtex.py)
  _dump/  _snap/                what hd_dump=1 writes (below)
```

* **Alpha.** A texel with alpha 0 shows the original's pixel there; partial alpha blends with it.
  The shape of a sprite or a tile is still the original's: art cannot go outside its 8x8 cell, nor
  over a pixel the game draws transparent.
* **Palettes.** The game changes palettes all the time (fades, damage flashes, each character's
  colors). A base PNG is recolored when the game draws the tile with a palette other than the one it
  was painted with (`index.tsv`): each painted texel moves by how much the palette entry used by
  its original pixel changed (so a fade darkens it, a flash lightens it, another character's colors
  recolor it, and a tile you haven't touched comes out exactly as the game draws it). Use the
  `_c<hash>` variant when a tile needs hand-painted art for a particular palette.
* **Size.** A PNG of another size than the option's scale is resampled (nearest), so a pack painted at
  4x also works at 2x and 3x.

## Making the art

1. Play with the picture options you like and `hd_dump=1`, in `XMen2.exe xmen2.bin --options hd_textures=4,hd_dump=1`
   (or the launcher's Picture page). Every tile the game draws is saved to `hdtex/_dump/tiles/`, in
   the colors it has in the game (`_dump/index.tsv` lists the palettes it was seen with).
2. **Paint over a frame (recommended: you see the tile in context).** Press **F8** when the screen shows
   what you want to work on: the frame goes to `hdtex/_snap/NNNN/`. Open `frame.png` (1280x896 at 4x)
   in Photoshop, Aseprite, Krita... and redraw what you like, on top of it, at full resolution.
   Optionally `layers` splits the frame into `sprites.png`, `planeA.png`, `planeB.png`, transparent
   where the layer isn't, to paint each on its own.
3. Turn the painting into tiles:
   ```
   uv run --with pillow --with numpy tools/hdtex.py slice hdtex/_snap/0001 my_painting.png
   ```
   It finds the pixels you changed, undoes the flips the game drew each tile with, and writes only
   those texels into the pack (`hdtex/p<key>.png`). The same tile painted in several places, or
   in several frames, merges into one PNG (the last painting wins on a conflict).
   `slice ... --layer sprites --base hdtex/_snap/0001/layers/sprites.png` for a layer you painted
   on its own; `--variant` writes a palette-specific `_c<hash>` file instead of the base one.
4. Start the game with `hd_textures=4`: the new art is there. No rebuild; the pack is read at start.
5. **Tile by tile.** `tools/hdtex.py seed` copies every dumped tile into the pack, already enlarged,
   if you prefer to open and redraw the PNGs themselves.
   `tools/hdtex.py check` lists files with a bad name or size.

Tips: paint a frame of a stage at its normal colors (not in a fade). A sprite's animation frames
are different tiles: snapshot each frame you want redrawn (a pose in motion is easiest to catch with
the game paused on a Start press). What you paint on a tile that the 1x picture draws behind a
sprite or the HUD can't be seen in that frame, so take another frame where it shows.

## Experimental plane art by map position

The position pack replaces a particular part of a plane map rather than every reuse of an
8x8 pattern. This lets one image cover structures made from repeated tiles without forcing each
occurrence to have the same drawing. It is an experimental presentation feature: the map must be
exported with F7 at normal palette colors. Scene name, plane and map hash identify it.

For a crop painted at the export's exact scale (X,Y in unscaled map pixels):

```
uv run --with pillow tools/hdposition.py hdtex/_level/SCENE_HASH_planeA painted.png X Y --pack hdtex
```

The tool makes `_position/SCENE_HASH_planeA/X_Y_SCALE.png` and a matching `_ref.png` from
`frame_orig.png`. Keep both. PNG alpha controls coverage; reference transparency retains the original
plane silhouette. Restart the game and enable `hd_textures` to load patches. They take priority
over tile images for matching plane pixels. If patches overlap, the topmost then leftmost
patch wins; place neighboring patches without overlap for now. Replacing a file requires `--replace`.

Foreground and background planes are supported. The original pixel shows if a live tile no longer matches
the exported map, or outside painted patches. Sprites, HUD, transparent portions, moving objects,
and host-generated sprites still use the existing rendering. Per-line background parallax uses the live VDP scroll; verify it per scene. Palette changes
are approximated using the change from the reference color; unusual flashes may need manual review.
A partial patch has a visible edge against original pixel art. Matching positions and preserving
structure in AI-generated neighbors requires overlap-aware generation and visual cleanup; this
feature does not automatically remove seams between independently generated pictures. Wrapped or
special maps, fades, widescreen edges and movement need validation per stage.

## Limits of this version

* The picture is a replacement of 8x8 cells: no art bigger than the cell, no per-sprite (whole
  character) images yet, no smoothing of the unreplaced pixels (they are enlarged as they are).
* The scalar renderer (the default build) only; the engine's batched renderer writes no tags.
* A frame with shadow/highlight mode on, or in interlaced mode, is shown without replacement (the
  game uses neither).
* The HD picture is scaled to the window with linear filtering (the 1x picture, as before, with nearest).

## For development

* `XMEN2_HD_TEST=1` allows `hd_textures` in a run without a window, `XMEN2_HD_SHOTS=n,m` with
  `XMEN2_DUMP_DIR` saves those frames' HD pictures as PNGs, and `XMEN2_HD_SNAPS=n` presses F8 after
  frame n. The 1x picture's hash (`--hash-frames`) must be the same with the option on or off.
* The renderer's side: `gvdp_set_tag_out` (genesis_vdp.h) in the engine fork; the rest is
  `platform/native/hd.cpp`.
