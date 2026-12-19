# ogccdb-gen

Command-line generator of [OGC CDB](https://www.ogc.org/standard/cdb/) 1.3 data
stores. It cuts GeoTIFF/DEM and imagery inputs into CDB geocells, tiles and LODs
(Elevation and Imagery datasets), imports GIS vector files into the vector
datasets, and writes the CDB metadata. Built on the
ogccdb-core C++17 library. License: MIT.

> Status: early development.

## Quickstart

From GeoTIFF/DEM inputs to a CDB store you can check and look at in QGIS, on
Ubuntu 24.04. ogccdb-core and its QGIS script come from
[fyrdm/ogccdb-core](https://github.com/fyrdm/ogccdb-core).

No compiler at hand? `scripts/package-linux.sh --core-prefix <ogccdb-core prefix>`
makes a ready-to-run `.tar.gz` (program, libraries, PROJ/GDAL data, geoid grids)
for PCs with the same distribution and nothing installed; see its README.txt.

1. Build ogccdb-core and install it to a prefix, then build ogccdb-gen against it:

   ```bash
   git clone https://github.com/fyrdm/ogccdb-core.git
   ogccdb-core/scripts/setup-ubuntu.sh        # GDAL, pugixml, GTest (sudo apt)
   cmake -B ogccdb-core/build -S ogccdb-core -G Ninja -DCMAKE_BUILD_TYPE=Release
   cmake --build ogccdb-core/build
   cmake --install ogccdb-core/build --prefix $HOME/ogccdb-prefix

   git clone https://github.com/fyrdm/ogccdb-gen.git
   cmake -B ogccdb-gen/build -S ogccdb-gen -G Ninja -DCMAKE_PREFIX_PATH=$HOME/ogccdb-prefix
   cmake --build ogccdb-gen/build
   ```

2. Build a store. Elevation must be heights above the WGS-84 ellipsoid (CDB 1.3
   Vol 1 §10.6.1); imagery 8-bit RGB. Any CRS GDAL can transform to WGS-84 works.

   ```bash
   ogccdb-gen/build/ogccdb-gen build out/CDB --elevation dem.tif --imagery image.tif
   ```

   No data at hand? `sample_data/` builds the whole geocell N47 E008 from open global
   data (110 tiles, about 3 minutes); see its README.

3. Check it and see what it holds:

   ```bash
   ogccdb-gen/build/ogccdb-gen check out/CDB   # "110 tiles read, 0 problems", exit code 0
   ogccdb-gen/build/ogccdb-gen info out/CDB    # tiles per dataset, LOD and geocell
   ```

4. Open it in QGIS (3.34 or later): Processing Toolbox › Scripts (Python icon) ›
   **Add Script to Toolbox…**, pick `ogccdb-core/apps/ogccdb-qgis/cdb_raster_layers.py`,
   then run **OGC CDB › Add CDB raster layers** on the `out/CDB` folder. Elevation shows
   first; switch on `004_Imagery` in the Layers panel to see the imagery.

## Use

```bash
ogccdb-gen build out/CDB --elevation dem_tiles/ --imagery scene1.tif --imagery drone.tif
ogccdb-gen list out/CDB --dataset 4 --lod 3
ogccdb-gen info out/CDB          # tiles per dataset, LOD and geocell, e.g. "L03  N47E008  64 of 64 tiles"
ogccdb-gen check out/CDB         # reads every tile; one line per bad path, unreadable tile or missing raster parent
ogccdb-gen --help
```

- Inputs can be of any size, resolution and CRS that GDAL can transform to WGS-84.
  Repeat `--elevation`/`--imagery`, or name a folder to take its `.tif` files.
- Each input is written down to the finest LOD its resolution allows. Where inputs
  overlap, the finer one wins (the later one at equal resolution), and coarser ones
  fill the rest of a tile.
- LODs are picked per dataset: from LOD −10 down to the finest LOD the inputs'
  resolution allows. `--min-lod`, `--max-lod` and `--resampling` set both datasets;
  `--elevation-min-lod`, `--imagery-max-lod`, `--imagery-resampling` and so on set one.
- `--extent W,S,E,N` (degrees) limits the import, e.g. to one geocell.
- Elevation heights are taken as WGS-84 ellipsoid heights, as the CDB stores them
  (CDB 1.3 Vol 1 §10.6.1.3.1). `--elevation-vertical-crs EPSG:3855` (EGM2008) or
  `EPSG:5773` (EGM96) before `--elevation` converts that input's geoid heights; PROJ
  needs the geoid grid. `none` goes back to ellipsoid heights for later inputs.
- Tiles are written whole (CDB 1.3 Vol 1 §8.6.1.1). Where no input covers part of a
  tile, that part gets the dataset default value from `Metadata/Defaults.xml`, else
  the spec's value (Annex S): 0 m for Elevation, gray 0.5 for Imagery. `--no-fill`
  leaves such tiles out instead, together with the finer tiles under them
  (§7.1.2.2 Requirement 15).
- Without `--extent`, an input builds only the geocells it reaches by more than one
  pixel, so a 1° DEM whose edge posts lie on the geocell lines builds its own
  geocell, not its neighbours. With `--extent`, every tile in the extent is built.

### Vector data

```bash
ogccdb-gen vectors out/CDB \
  --source roads.gpkg --dataset 201 --selector1 2 --facc AP030 --size 6 --size-from width --name-from name \
  --source buildings.gpkg --dataset 100 --selector1 1 --facc AL015 --height-from height \
  --source buildings.gpkg --dataset 100 --selector1 1 --facc AL015 --height-from height --model building \
  --source trees.gpkg --dataset 101 --selector1 2 --facc EC030 --height-from height --model tree
```

- `vectors` reads GIS vector files (any format and CRS GDAL reads) into the vector
  datasets 100 GSFeature, 101 GTFeature, 102 GeoPolitical and the networks 201 roads,
  202 railways, 203 power lines, 204 rivers. Each `--source` starts a group; the
  options after it apply to it. `--layer` and `--where` pick features.
- `--dataset` and `--selector1` name the dataset component (CDB 1.3 Vol 1 Tables
  5-24 to 5-30), `--facc`/`--fsc` the feature code. Points, lines and polygons go
  to their own files; a component takes only the kinds the spec allows (a road
  network has lines only).
- `--size` (metres) is the Significant Size: a line's width, a point's model size;
  `--size-from` reads it per feature. It sets the coarsest LOD showing the feature
  (CDB 1.3 Vol 1 §10.7.1.9.1); `--max-lod` (default 12) is the finest. Polygons
  take their size from their shape.
- FACC and FSC go to the class-level file (CNAM `<FACC>_<FSC>`); width (WGP),
  `--height-from` (HGT) and `--name-from` (LNAM) go with each feature.
- Groups that share a dataset component are written together, and their tiles
  replace those in the store. Coarse tiles without features have no files: a
  missing vector tile is an empty one.
- `--model building` raises each polygon to a 3D building (walls and a flat roof,
  OpenFlight) and writes a point at its origin to dataset 100 instead of the
  polygon. The models go to the tile archives of datasets 300 (geometry) and 303
  (descriptors) at the LOD of their size, finer where an archive would pass 32 MB
  (CDB 1.3 Vol 1 §10.8.1.1). `--model tree` places one of a few tree models (4 to
  40 m in 4 m steps, crown half the height) from the GTModel library at each point
  of dataset 101. The height comes from `--height-from`, else `--levels-from` (3 m a
  level), else `--default-height` (6 m buildings, 8 m trees).
- Points with a model get MODL, MODT (`S` geospecific, `T` geotypical), MLOD (the
  LOD of the model, never finer than the point's tile), AO1 0 (model Y axis north),
  BSR and HGT (CDB 1.3 Vol 1 §10.7.1.1.1, §10.7.1.3). Models sit on the terrain at
  their origin; building walls start at that height. `check` also reports points
  whose model is missing.

`sample_data/` builds a small sample store from open global data; see its README.

## Build

Needs CMake ≥ 3.20, a C++17 compiler and ogccdb-core 0.6.

With ogccdb-core installed to a prefix (it needs GDAL, pugixml and, for the tests,
GTest from system packages):

```bash
cmake -B build -S . -G Ninja -DCMAKE_PREFIX_PATH=/path/to/ogccdb-core-prefix
cmake --build build
ctest --test-dir build --output-on-failure
```

With vcpkg, `vcpkg.json` lists the dependencies and `vcpkg-configuration.json` takes
ogccdb-core from the project's vcpkg registry (fyrdm/ogccdb-registry). While that
registry and ogccdb-core are private, git must be able to read them
(`git ls-remote https://github.com/fyrdm/ogccdb-core.git` works without asking):

```bash
cmake -B build -S . -G Ninja -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
cmake --build build
ctest --test-dir build --output-on-failure
```

To use a newer ogccdb-core, move the registry `baseline` to a later commit of the
registry.

### Windows

vcpkg builds GDAL from source, which takes about an hour the first time. Prebuilt
packages from conda-forge are faster. In PowerShell, with the 64-bit C++ compiler's
developer environment loaded (so `cl` is on `PATH`):

```powershell
conda create -y -n ogccdb -c conda-forge --override-channels `
    libgdal libgdal-jp2openjpeg gdal proj pugixml gtest cmake ninja python
conda activate ogccdb
$deps = "$env:CONDA_PREFIX\Library"
cmake -B ogccdb-core\build -S ogccdb-core -G Ninja -DCMAKE_BUILD_TYPE=Release `
    -DCMAKE_PREFIX_PATH="$deps" -DCMAKE_INSTALL_PREFIX="$HOME\ogccdb-prefix"
cmake --build ogccdb-core\build
cmake --install ogccdb-core\build
cmake -B ogccdb-gen\build -S ogccdb-gen -G Ninja -DCMAKE_BUILD_TYPE=Release `
    -DCMAKE_PREFIX_PATH="$HOME\ogccdb-prefix;$deps"
cmake --build ogccdb-gen\build
ctest --test-dir ogccdb-gen\build --output-on-failure
ogccdb-gen\build\ogccdb-gen.exe build out\CDB --elevation dem.tif --imagery image.tif
```

`libgdal-jp2openjpeg` is the JPEG 2000 driver that Imagery tiles need; `libgdal`
alone does not include it. Run `ogccdb-gen.exe` with the env active, so it finds the
GDAL and PROJ libraries and data. For `--elevation-vertical-crs`, set
`$env:PROJ_NETWORK = "ON"` or install the geoid grid with `projsync`.
