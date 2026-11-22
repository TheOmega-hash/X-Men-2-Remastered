"""hdsweep.py - fills the hd_textures pack's _dump and _snap by itself: plays stages headless (no window,
several times faster than real time) with the walker input of ws_warp.py, with hd_dump on, and saves
frames to paint over every --snap-every frames. Nobody has to play the game to get the tiles.

    uv run tools/hdsweep.py HDTEX [--scenes siberia,sentinels,...|all] [--chars all|wolverine,beast,...]
                                  [--frames 9000] [--snap-every 1500] [--options K=V,...]

HDTEX is the pack folder (the `hdtex` beside XMen2.exe; created if missing). Scenes are `attract` (no input: the
title screen's demos play several stages by themselves; give it a long --frames), Siberia (the game's
first stage, where --chars picks the character; the walker stops at its crates) and ws_warp.py's names: a world's Cerebro
briefing (sentinels, avalon, banimaza, savage, space, clone) or, with `all`, every later stage's
player select too. Runs go one after another into the same folder; a tile already dumped is not
written again, so the sweep can be repeated with other scenes, characters or longer plays.

What it can't do: reach what the walker doesn't (a boss only shows if the walk gets there); play
those parts with `XMen2.exe ... --options hd_dump=1` and F8.
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402
import ws_warp  # noqa: E402

CHARS = ["wolverine", "cyclops", "beast", "nightcrawler", "psylocke", "gambit", "magneto"]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("hdtex")
    ap.add_argument("--scenes", default="siberia")
    ap.add_argument("--chars", default="wolverine", help="Siberia only: all, or a list")
    ap.add_argument("--frames", type=int, default=9000)
    ap.add_argument("--snap-every", type=int, default=1500)
    ap.add_argument("--levels", action="store_true", help="also save each level's whole maps (_level/)")
    ap.add_argument("--options", default="", help="more options for every run (K=V,...)")
    a = ap.parse_args()

    scenes = {"siberia": None, "attract": None, **ws_warp.WORLDS, **ws_warp.LATER}
    want = list(scenes) if a.scenes == "all" else [s.strip() for s in a.scenes.split(",") if s.strip()]
    for w in want:
        if w not in scenes:
            sys.exit(f"unknown scene {w}; known: {', '.join(scenes)}")
    chars = CHARS if a.chars == "all" else [c.strip() for c in a.chars.split(",") if c.strip()]
    for c in chars:
        if c not in CHARS:
            sys.exit(f"unknown character {c}; known: {', '.join(CHARS)}")

    common.ensure_rom()
    exe = common.BUILD / "Release" / ("XMen2Native.exe" if sys.platform == "win32" else "XMen2Native")
    if not exe.is_file():
        exe = common.BUILD / "XMen2Native"
    pack = Path(a.hdtex).resolve()
    pack.mkdir(parents=True, exist_ok=True)

    lines, n = ["# walker (tools/ws_warp.py)"], 0
    while n < a.frames + 400:
        for pad, k in ws_warp.CYCLE:
            lines += [f"PADS {pad} 0", f"WAIT {k}"]
            n += k
    script = Path(os.environ.get("TEMP", "/tmp")) / "hdsweep_walker.txt"
    script.write_text("\n".join(lines) + "\n")

    runs = []
    for w in want:
        for c in (chars if w == "siberia" else [None]):
            runs.append((w, c))
    snaps = ",".join(str(f) for f in range(a.snap_every - 1, a.frames, a.snap_every)) if a.snap_every else ""
    t_all = time.time()
    for w, c in runs:
        tag = w + (f"_{c}" if c else "")
        env = {**os.environ, "XMEN2_HD_TEST": "1", "XMEN2_HD_DIR": str(pack), "SDL_AUDIODRIVER": "dummy",
               "XMEN2_HD_SNAP_TAG": tag}
        if snaps:
            env["XMEN2_HD_SNAPS"] = snaps
        if a.levels:   # the level's whole maps (hd.cpp "the whole level"), at the same frames; one per distinct map
            env["XMEN2_HD_LEVELS"] = ",".join(str(f) for f in range(a.snap_every, a.frames, a.snap_every))
        if scenes[w] is not None:
            env["XMEN2_DEBUG_SCENE"] = str(scenes[w])
        opts = "widescreen=0,high_fps=0,hd_textures=0,hd_dump=1" + (f",start_char={c}" if c else "")
        if a.options:
            opts += "," + a.options
        before = len(list((pack / "_dump" / "tiles").glob("p*.png"))) if (pack / "_dump" / "tiles").is_dir() else 0
        t0 = time.time()
        # attract: no input at all, the title screen's demos play the stages by themselves
        pads = [] if w == "attract" else ["--input-script", str(script)]
        r = subprocess.run([str(exe), str(common.ROM), "--benchmark", str(a.frames), *pads,
                            "--options", opts], capture_output=True, text=True, env=env)
        after = len(list((pack / "_dump" / "tiles").glob("p*.png")))
        status = "ok" if r.returncode == 0 else f"FAILED rc={r.returncode}: {r.stderr[-200:]}"
        print(f"{tag}: {after - before} new tiles ({after} in the dump), {time.time() - t0:.0f} s, {status}", flush=True)
    nsnap = len(list((pack / "_snap").glob("*"))) if (pack / "_snap").is_dir() else 0
    print(f"done in {time.time() - t_all:.0f} s: {after} tiles in {pack / '_dump' / 'tiles'}, {nsnap} snapshots in {pack / '_snap'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
