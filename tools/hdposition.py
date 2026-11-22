"""Install a painted map crop for position-based HD art.

    uv run --with pillow tools/hdposition.py LEVEL_DIR PAINTED.png X Y --pack HDTEX

X,Y are pixels in the unscaled map; --art-scale chooses the painted scale.  The
reference crop preserves the plane's transparency and colors for fades.  Packs
are presentation-only; matching is restricted to this scene and map hash.
"""
import argparse
from pathlib import Path
from PIL import Image


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('level', type=Path)
    ap.add_argument('painted', type=Path)
    ap.add_argument('x', type=int)
    ap.add_argument('y', type=int)
    ap.add_argument('--pack', type=Path, required=True)
    ap.add_argument('--replace', action='store_true')
    ap.add_argument('--art-scale', type=int, help='scale of painted image (default: export scale)')
    a = ap.parse_args()
    if not a.level.name.endswith(('_planeA', '_planeB')):
        ap.error('choose an original plane export ending in _planeA or _planeB')
    meta = dict(line.split() for line in (a.level / 'meta.txt').read_text().splitlines() if line.strip())
    w, h, scale = (int(meta[k]) for k in ('width', 'height', 'scale'))
    export_scale = scale
    scale = a.art_scale if a.art_scale is not None else export_scale
    if not 1 <= scale <= 8 or not 1 <= export_scale <= 8:
        ap.error('unsupported scale')
    Image.MAX_IMAGE_PIXELS = None
    with Image.open(a.painted) as painted:
        painted = painted.convert('RGBA')
    if a.x < 0 or a.y < 0 or painted.width % scale or painted.height % scale or a.x + painted.width // scale > w or a.y + painted.height // scale > h:
        ap.error('crop must align to map pixels and fit the exported map')
    directory = a.pack / '_position' / a.level.name
    directory.mkdir(parents=True, exist_ok=True)
    stem = f'{a.x}_{a.y}_{scale}'
    art, ref = directory / (stem + '.png'), directory / (stem + '_ref.png')
    if not a.replace and (art.exists() or ref.exists()):
        ap.error('patch exists; use --replace to overwrite it')
    with Image.open(a.level / 'frame_orig.png') as image:
        if image.size != (w*export_scale, h*export_scale):
            ap.error('reference size does not match meta.txt')
        box = (a.x*export_scale, a.y*export_scale, (a.x+painted.width//scale)*export_scale, (a.y+painted.height//scale)*export_scale)
        image.crop(box).convert('RGBA').resize(painted.size, Image.Resampling.NEAREST).save(ref)
    painted.save(art)
    print(f'{art}\n{ref}')


if __name__ == '__main__':
    main()
