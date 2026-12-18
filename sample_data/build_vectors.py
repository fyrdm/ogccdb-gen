#!/usr/bin/env python3
"""Add vector data from an open street-map extract to a CDB store.

Downloads a regional extract (or uses a local one), cuts the area out of it once,
picks the feature groups of the config with SQL (roads, railways, power lines,
rivers, buildings, masts, trees, ...) and runs `ogccdb-gen vectors` on them. Area,
source, attribution and the groups come from a JSON config; see
vectors.template.json and README.md next to this script.

Needs the GDAL command line tools (ogr2ogr, ogrinfo) with the street-map driver.
Python standard library only.
"""

import argparse
import json
import shutil
import subprocess
import sys
import urllib.request
from pathlib import Path

# The columns `ogccdb-gen vectors` reads from each group's layer.
COLUMNS = ("size", "height", "name")


def run(cmd):
    print("+ " + " ".join(str(c) if len(str(c)) < 100 else "'...'" for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True)


def fail(msg):
    sys.exit("build_vectors: " + msg)


def load_config(path):
    cfg = json.loads(Path(path).read_text(encoding="utf-8"))
    a = cfg["area"]
    if not (-180 <= a["west"] < a["east"] <= 180 and -90 <= a["south"] < a["north"] <= 90):
        fail("area must have west < east and south < north, in degrees")
    if not cfg["source"].get("url") and not cfg["source"].get("file"):
        fail(f"{path}: fill in 'source.url' (or 'source.file' for a local extract), see README.md")
    ids = [g["id"] for g in cfg["groups"]]
    if len(set(ids)) != len(ids):
        fail("group ids must be unique")
    return cfg


def fetch(src, work):
    """The extract on disk: `file` as given, or `url` downloaded once into `work`."""
    if src.get("file"):
        path = Path(src["file"])
        if not path.exists():
            fail(f"{path} does not exist")
        return path
    url = src["url"]
    path = work / ("extract" + "".join(Path(url.split("?")[0]).suffixes[-2:]))
    if not path.exists():
        print(f"downloading {url}", flush=True)
        tmp = path.with_suffix(path.suffix + ".part")
        with urllib.request.urlopen(url) as r, open(tmp, "wb") as f:
            shutil.copyfileobj(r, f, 1 << 20)
        tmp.rename(path)
    return path


def cut_area(extract, area, work, force):
    """The area's points, lines and polygons, in one GeoPackage (one pass over the extract)."""
    out = work / "area.gpkg"
    if force or not out.exists():
        out.unlink(missing_ok=True)
        run(["ogr2ogr", "-f", "GPKG", out, extract, "-spat", area["west"], area["south"], area["east"],
             area["north"], "points", "lines", "multipolygons"])
    return out


def select_groups(groups, area_gpkg, work):
    """One layer per group, with the columns size, height and name."""
    out = work / "vectors.gpkg"
    out.unlink(missing_ok=True)
    for g in groups:
        cols = ", ".join(f"{g[c]} AS {c}" for c in COLUMNS if g.get(c))
        sql = f"SELECT geom{', ' + cols if cols else ''} FROM {g['layer']} WHERE {g['where']}"
        run(["ogr2ogr", "-f", "GPKG", out, area_gpkg] + (["-update"] if out.exists() else []) +
            ["-dialect", "SQLite", "-sql", sql, "-nln", g["id"]])
    return out


def gen_args(groups, vectors_gpkg, max_lod, area):
    """The options of `ogccdb-gen vectors <cdb>`."""
    args = []
    for g in groups:
        args += ["--source", vectors_gpkg, "--layer", g["id"], "--dataset", g["dataset"],
                 "--selector1", g["selector1"], "--facc", g["facc"], "--fsc", g.get("fsc", 0)]
        if g.get("size"):
            args += ["--size-from", "size"]  # points and lines without a number are left out
        if g.get("height"):
            args += ["--height-from", "height"]
        if g.get("name"):
            args += ["--name-from", "name"]
        if g.get("model"):
            args += ["--model", g["model"]]  # 3D models placed by points
    return args + ["--max-lod", max_lod,
                   "--extent", f"{area['west']},{area['south']},{area['east']},{area['north']}"]


def main():
    exe = "ogccdb-gen.exe" if sys.platform == "win32" else "ogccdb-gen"
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--config", required=True, help="JSON config (copy of vectors.template.json)")
    ap.add_argument("--cdb", required=True, help="CDB store to add to (created if missing)")
    ap.add_argument("--gen", default=str(Path("build") / exe), help="path to ogccdb-gen")
    ap.add_argument("--work", default=str(Path("out") / "vectors"), help="folder for downloads and layers")
    ap.add_argument("--only", nargs="*", help="only these groups, by id")
    ap.add_argument("--force", action="store_true", help="cut the area out of the extract again")
    a = ap.parse_args()

    cfg = load_config(a.config)
    groups = [g for g in cfg["groups"] if not a.only or g["id"] in a.only]
    if not groups:
        fail("no group selected")
    work = Path(a.work)
    work.mkdir(parents=True, exist_ok=True)

    area_gpkg = cut_area(fetch(cfg["source"], work), cfg["area"], work, a.force)
    vectors_gpkg = select_groups(groups, area_gpkg, work)
    run([a.gen, "vectors", a.cdb] + gen_args(groups, vectors_gpkg, cfg.get("max_lod", 12), cfg["area"]))
    run([a.gen, "check", a.cdb])

    credit = cfg["source"].get("attribution", "")
    if credit:
        (work / "ATTRIBUTION.txt").write_text(credit + "\n", encoding="utf-8")
        print(f"\nThe vector data needs this credit wherever it is shown or shared:\n  {credit}")


if __name__ == "__main__":
    main()
