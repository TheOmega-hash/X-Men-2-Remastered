"""hdtex.py - tools for the hd_textures pack (docs/HD_TEXTURES.md).

    uv run --with pillow --with numpy tools/hdtex.py seed   [--hdtex DIR] [--scale 4] [--only KEY,..]
    uv run --with pillow --with numpy tools/hdtex.py layers SNAPDIR
    uv run --with pillow --with numpy tools/hdtex.py slice  SNAPDIR EDITED.png [--layer NAME --base BASE.png]
                                                            [--crop X,Y] [--hdtex DIR] [--variant]
    uv run --with pillow --with numpy tools/hdtex.py check  [--hdtex DIR]

HDTEX is the hdtex folder beside XMen2.exe (default: ./hdtex, or $XMEN2_HD_DIR). Playing with
hd_dump=1 fills HDTEX/_dump (every tile the game drew, as it looks in the game) and F8 saves the
frame on the screen to HDTEX/_snap/NNNN:

    frame.png        the frame at the snapshot's scale: paint over this one (Photoshop, Aseprite...)
    frame_orig.png   the same, untouched (what `slice` compares your painting to)
    tags.bin         per pixel, which tile it came from (genesis_vdp.h GVDP_TAG_*)
    tiles.tsv        tile number -> the tile's key (its name in the pack: p<key>.png)
    cram.txt         the 64 palette colors of the frame

`slice` finds the pixels you changed and writes them into the pack's PNG of the tile each one belongs
to, undoing the flips the game drew it with, so a tile painted once serves everywhere it is used.
A texel you didn't paint stays transparent in the pack: the game shows the original's pixel there.
`layers` writes SNAPDIR/layers/{sprites,planeA,planeB}.png (transparent outside the layer) so each
can be painted on its own: slice it with --layer sprites --base SNAPDIR/layers/sprites.png.
"""
import argparse
import os
import struct
import sys
from pathlib import Path

import numpy as np
from PIL import Image

M = 0xFFFFFFFF


def hdtex_dir(a):
    return Path(a.hdtex or os.environ.get("XMEN2_HD_DIR") or "hdtex")


def pal_hash(colors):
    """hd.cpp pal_hash: FNV-1a 32 over the palette line's colors 1-15 (24-bit RGB)."""
    h = 2166136261
    for c in colors[1:16]:
        h ^= c & 0xFFFFFF
        h = (h * 16777619) & M
    return h


def read_index(path):
    """index.tsv: key -> 16 colors (RGB ints)"""
    d = {}
    if path.exists():
        for line in path.read_text().splitlines():
            f = line.replace("\t", " ").split()
            if len(f) == 17:
                d[f[0]] = [int(x, 16) for x in f[1:]]
    return d


def write_index(path, d):
    path.write_text("".join(f"{k}\t" + " ".join(f"{c:06x}" for c in v) + "\n" for k, v in sorted(d.items())))


def load_snap(snap):
    snap = Path(snap)
    meta = dict(l.split() for l in (snap / "meta.txt").read_text().splitlines())
    w, h, S = int(meta["width"]), int(meta["height"]), int(meta["scale"])
    raw = (snap / "tags.bin").read_bytes()
    magic, w2, h2, s2 = struct.unpack_from("<4I", raw)
    assert magic == 0x31544858 and (w2, h2, s2) == (w, h, S), "tags.bin does not match meta.txt"
    tags = np.frombuffer(raw, dtype="<u4", offset=16, count=w * h).reshape(h, w)
    keys = {}
    for line in (snap / "tiles.tsv").read_text().splitlines():
        t, k = line.split()
        keys[int(t)] = k
    cram = []
    for line in (snap / "cram.txt").read_text().splitlines():
        cram.append([int(x, 16) for x in line.split()])
    return w, h, S, tags, keys, cram


def tag_fields(tags):
    return dict(tile=tags & 0x7FF, pal=(tags >> 11) & 3, hf=(tags >> 13) & 1, vf=(tags >> 14) & 1,
                px=(tags >> 15) & 7, py=(tags >> 18) & 7, layer=(tags >> 21) & 3)


def rgba(path):
    return np.array(Image.open(path).convert("RGBA"))


def cmd_layers(a):
    snap = Path(a.snap)
    w, h, S, tags, _, _ = load_snap(snap)
    frame = rgba(snap / "frame_orig.png")
    f = tag_fields(tags)
    out = snap / "layers"
    out.mkdir(exist_ok=True)
    for name, code in (("planeB", 1), ("planeA", 2), ("sprites", 3)):
        mask = np.repeat(np.repeat(f["layer"] == code, S, 0), S, 1)
        img = frame.copy()
        img[~mask] = 0
        Image.fromarray(img, "RGBA").save(out / f"{name}.png")
        print(f"{out / (name + '.png')}: {int(mask.sum() // (S * S))} pixels")


def cmd_slice(a):
    snap = Path(a.snap)
    w, h, S, tags, keys, cram = load_snap(snap)
    pack = hdtex_dir(a)
    pack.mkdir(parents=True, exist_ok=True)
    edited = rgba(a.edited)
    base = rgba(a.base) if a.base else rgba(snap / "frame_orig.png")
    if a.crop:   # EDITED is only the part of the picture at x,y (1x pixels, w x h = its size / scale): a level is
        x0, y0 = (int(v) for v in a.crop.split(","))   # too big to paint at once
        cw, ch = edited.shape[1] // S, edited.shape[0] // S
        if edited.shape[1] != cw * S or edited.shape[0] != ch * S or x0 < 0 or y0 < 0 or x0 + cw > w or y0 + ch > h:
            sys.exit(f"--crop {a.crop}: {edited.shape[1]}x{edited.shape[0]} does not fit in {w * S}x{h * S} at that place")
        tags = tags[y0:y0 + ch, x0:x0 + cw]
        base = base[y0 * S:(y0 + ch) * S, x0 * S:(x0 + cw) * S]
        w, h = cw, ch
    if edited.shape != base.shape or edited.shape[:2] != (h * S, w * S):
        sys.exit(f"{a.edited}: {edited.shape[1]}x{edited.shape[0]}, expected {w * S}x{h * S}")
    f = tag_fields(tags)
    want = {"sprites": 3, "planeA": 2, "planeB": 1}.get(a.layer) if a.layer else None
    if a.layer and want is None:
        sys.exit("--layer: sprites, planeA or planeB")
    layer_ok = (f["layer"] == want) if want else (f["layer"] > 0)
    # painted texels: the RGB differs from the original frame's (and the base has pixels there)
    diff = (edited[..., :3].astype(int) != base[..., :3].astype(int)).any(-1) & (edited[..., 3] > 0)
    diff &= np.repeat(np.repeat(layer_ok, S, 0), S, 1)
    ys, xs = np.nonzero(diff)
    print(f"{len(ys)} painted texels")
    if not len(ys):
        return
    py_, px_ = ys // S, xs // S                # the 1x pixel of each
    by, bx = ys % S, xs % S                    # the texel inside its block
    tg = {k: v[py_, px_] for k, v in f.items()}
    tx = tg["px"] * S + np.where(tg["hf"] == 1, S - 1 - bx, bx)
    ty = tg["py"] * S + np.where(tg["vf"] == 1, S - 1 - by, by)
    idx_path = pack / "index.tsv"
    index = read_index(idx_path)
    touched = {}
    for tile in np.unique(tg["tile"]):
        sel = tg["tile"] == tile
        key = keys.get(int(tile))
        if key is None:
            continue
        pals = np.unique(tg["pal"][sel])
        pal = int(pals[0])
        name = f"p{key}" + (f"_c{pal_hash(cram[pal]):08x}" if a.variant else "")
        path = pack / f"{name}.png"
        if path.exists():
            canvas = np.array(Image.open(path).convert("RGBA"))
            if canvas.shape[:2] != (8 * S, 8 * S):   # painted at another scale: resample (nearest)
                n = canvas.shape[0]
                ii = (np.arange(8 * S) * n // (8 * S))
                canvas = canvas[ii][:, ii]
        else:
            canvas = np.zeros((8 * S, 8 * S, 4), np.uint8)
        canvas[ty[sel], tx[sel]] = np.concatenate([edited[ys[sel], xs[sel], :3], np.full((int(sel.sum()), 1), 255, np.uint8)], 1)
        Image.fromarray(canvas, "RGBA").save(path)
        touched[key] = int(sel.sum())
        if not a.variant and key not in index:
            index[key] = cram[pal]      # the palette this art was painted with: the game recolors from it
    write_index(idx_path, index)
    print(f"{len(touched)} tiles written to {pack}")


def cmd_seed(a):
    """every dumped tile as an S-times enlarged PNG in the pack (a starting point to paint over)"""
    pack = hdtex_dir(a)
    S = a.scale
    only = set(a.only.split(",")) if a.only else None
    dump = pack / "_dump"
    index = read_index(pack / "index.tsv")
    # the palette each dumped tile's picture was taken with: the brightest one in the dump's index
    best = {}
    for line in (dump / "index.tsv").read_text().splitlines():
        f = line.split("\t")
        key, cols = f[0], [int(x, 16) for x in f[2].split()]
        lum = sum(((c >> 16) & 255) + ((c >> 8) & 255) + (c & 255) for c in cols[1:])
        if key not in best or lum > best[key][0]:
            best[key] = (lum, cols)
    n = 0
    for p in sorted((dump / "tiles").glob("p*.png")):
        key = p.stem[1:]
        if only and key not in only:
            continue
        out = pack / p.name
        if out.exists():
            continue
        im = rgba(p)
        Image.fromarray(np.repeat(np.repeat(im, S, 0), S, 1), "RGBA").save(out)
        if key in best:
            index[key] = best[key][1]
        n += 1
    write_index(pack / "index.tsv", index)
    print(f"{n} tiles seeded in {pack}")


def cmd_check(a):
    pack = hdtex_dir(a)
    files = [p for p in pack.glob("p*.png")]
    bad = 0
    for p in files:
        stem = p.stem
        ok = len(stem) in (17, 27) and all(c in "0123456789abcdef" for c in stem[1:17]) and (len(stem) == 17 or stem[17:19] == "_c")
        im = Image.open(p)
        if not ok or im.width != im.height or im.width % 8:
            print(f"{p.name}: {'bad name' if not ok else f'{im.width}x{im.height}: not a square multiple of 8'}")
            bad += 1
    print(f"{len(files)} tile images, {bad} problems; {len(read_index(pack / 'index.tsv'))} palettes in index.tsv")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("seed"); p.add_argument("--hdtex"); p.add_argument("--scale", type=int, default=4); p.add_argument("--only")
    p = sub.add_parser("layers"); p.add_argument("snap")
    p = sub.add_parser("slice"); p.add_argument("snap"); p.add_argument("edited"); p.add_argument("--hdtex")
    p.add_argument("--layer"); p.add_argument("--base"); p.add_argument("--variant", action="store_true")
    p.add_argument("--crop", help="X,Y: EDITED is the part of the picture starting at that 1x pixel")
    p = sub.add_parser("check"); p.add_argument("--hdtex")
    a = ap.parse_args()
    {"seed": cmd_seed, "layers": cmd_layers, "slice": cmd_slice, "check": cmd_check}[a.cmd](a)


if __name__ == "__main__":
    main()
