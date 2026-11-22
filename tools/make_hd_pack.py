"""Build the downloadable HD pack: ZIPs (stored) per part + manifest.json, for GitHub Releases.

Parts: core (everything but _position), pos-<SubStage> (the world-position art of one sub-stage).
The position reference is always stored at 1x (the engine reads it at the map's size, ref1x).
Big maps (art over 40 Mpx at 4x) get a second, mobile part at 2x (-m), like android/make_assets.py.
Usage: python make_hd_pack.py SRC OUT   (SRC = the art folder, the hdtex layout; OUT = a new folder: release/ gets the files to upload)"""
import hashlib, json, os, re, sys, zipfile, datetime
from pathlib import Path
from concurrent.futures import ProcessPoolExecutor
from PIL import Image

Image.MAX_IMAGE_PIXELS = None
RX = re.compile(r"(\d+)_(\d+)_(\d+)(_ref)?\.png$")


def convert(job):
    """(src, out_pc, out_mobile or None) -> writes the converted file(s)."""
    src, out_pc, out_m = job
    m = RX.match(src.name)
    s = int(m.group(3))
    art = src.with_name(f"{m.group(1)}_{m.group(2)}_{s}.png")
    with Image.open(art) as a:
        aw, ah = a.size
    big = aw * ah > 40_000_000 and s == 4
    im = Image.open(src)
    for out, ns in ((out_pc, s), (out_m, 2 if big else s)):
        if out is None:
            continue
        name = f"{m.group(1)}_{m.group(2)}_{ns}" + ("_ref.png" if m.group(4) else ".png")
        dst = out / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        if m.group(4):
            r = im.resize((im.width // s, im.height // s), Image.Resampling.NEAREST) if im.width == aw else im
            r.save(dst)
        elif ns != s:
            im.convert("RGB").resize((im.width * ns // s, im.height * ns // s), Image.Resampling.LANCZOS).save(dst, compress_level=6)
        else:
            os.link(src, dst) if not dst.exists() else None
    return big


def is_big_dir(d):
    for f in d.glob("*.png"):
        m = RX.match(f.name)
        if m and not m.group(4) and int(m.group(3)) == 4:
            with Image.open(f) as a:
                if a.width * a.height > 40_000_000:
                    return True
    return False


def zip_dir(root, rel_dirs_or_files, zpath):
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_STORED) as z:
        for p in rel_dirs_or_files:
            files = [p] if p.is_file() else sorted(x for x in p.rglob("*") if x.is_file())
            for f in files:
                z.write(f, f.relative_to(root).as_posix())
    h = hashlib.sha256()
    with open(zpath, "rb") as fh:
        for b in iter(lambda: fh.read(1 << 20), b""):
            h.update(b)
    return zpath.stat().st_size, h.hexdigest()


def main():
    src, out = Path(sys.argv[1]), Path(sys.argv[2])
    stage = out / "staging"
    pc, mob = stage / "pc", stage / "mobile"
    rel_dl = out / "release"
    rel_dl.mkdir(parents=True, exist_ok=True)

    # core: everything outside _position (no snapshots, no level cache)
    core = [p for p in src.iterdir() if p.name not in ("_position", "_snap", "_level")]
    jobs, bigdirs = [], set()
    for d in sorted((src / "_position").iterdir()):
        if not d.is_dir():
            continue
        big = is_big_dir(d)
        if big:
            bigdirs.add(d.name)
        for f in d.iterdir():
            if f.is_file() and RX.match(f.name):
                jobs.append((f, pc / "_position" / d.name, (mob / "_position" / d.name) if big else None))
            elif f.is_file():
                for o in ((pc,) + ((mob,) if big else ())):
                    t = o / "_position" / d.name / f.name
                    t.parent.mkdir(parents=True, exist_ok=True)
                    if not t.exists():
                        os.link(f, t)
    with ProcessPoolExecutor(16) as ex:
        list(ex.map(convert, jobs, chunksize=4))

    parts = []
    size, sha = zip_dir(src, core, rel_dl / "core.zip")
    parts.append({"name": "core", "file": "core.zip", "bytes": size, "sha256": sha, "platform": "all"})
    groups = {}
    for d in sorted((pc / "_position").iterdir()):
        groups.setdefault(d.name.split("_")[0], []).append(d.name)
    for g, dirs in sorted(groups.items()):
        big = any(x in bigdirs for x in dirs)
        size, sha = zip_dir(pc, [pc / "_position" / x for x in dirs], rel_dl / f"pos-{g}.zip")
        parts.append({"name": f"pos-{g}", "file": f"pos-{g}.zip", "bytes": size, "sha256": sha,
                      "platform": "pc" if big else "all"})
        if big:   # the mobile part: the big maps at 2x, the others as the PC's
            files = [(mob if x in bigdirs else pc) / "_position" / x for x in dirs]
            tmp = stage / "mzip"
            tmp.mkdir(exist_ok=True)
            with zipfile.ZipFile(rel_dl / f"pos-{g}-m.zip", "w", zipfile.ZIP_STORED) as z:
                for dd in files:
                    base = mob if dd.is_relative_to(mob) else pc
                    for f in sorted(x for x in dd.rglob("*") if x.is_file()):
                        z.write(f, f.relative_to(base).as_posix())
            p = rel_dl / f"pos-{g}-m.zip"
            h = hashlib.sha256(p.read_bytes()).hexdigest()
            parts.append({"name": f"pos-{g}", "file": p.name, "bytes": p.stat().st_size, "sha256": h,
                          "platform": "mobile"})
    man = {"pack": 1, "built": datetime.date.today().isoformat(), "parts": parts}
    (rel_dl / "manifest.json").write_text(json.dumps(man, indent=1))
    tot = lambda plat: sum(p["bytes"] for p in parts if p["platform"] in ("all", plat))
    print(f"parts {len(parts)}  pc {tot('pc') >> 20} MB  mobile {tot('mobile') >> 20} MB  big {sorted(bigdirs)}")


if __name__ == "__main__":
    main()
