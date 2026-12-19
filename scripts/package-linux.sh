#!/usr/bin/env bash
# Makes a ready-to-run ogccdb-gen for other Linux PCs of the same distribution and
# architecture (e.g. Ubuntu 24.04 x86_64) that have nothing installed: a folder and a
# .tar.gz with the program, every shared library it loads except the C library, and
# the PROJ and GDAL data (with the geoid grids found here).
#
#   scripts/package-linux.sh --core-prefix <ogccdb-core install prefix> [--out <folder>]
#
# Builds ogccdb-gen in Release into build-release/ first (the tests run too). The
# other PC needs a glibc at least as new as this one's: build on the oldest
# distribution to support. Default output: dist/ogccdb-gen-<version>-<os>-<arch>.
set -euo pipefail

here=$(cd "$(dirname "$0")/.." && pwd)
core="" out=""
while [ $# -gt 0 ]; do
    case $1 in
        --core-prefix) core=$2; shift ;;
        --out) out=$2; shift ;;
        -h|--help) sed -n '2,11p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done
[ -n "$core" ] || { sed -n '6p' "$0" >&2; exit 2; }

# --- Build and test -----------------------------------------------------------------
build=$here/build-release
cmake -B "$build" -S "$here" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_PREFIX_PATH="$(cd "$core" && pwd)" >/dev/null
cmake --build "$build"
ctest --test-dir "$build" --output-on-failure >/dev/null || {
    echo "tests failed: ctest --test-dir $build --output-on-failure" >&2; exit 1; }

version=$(sed -n 's/^project(ogccdb-gen VERSION \([0-9.]*\).*/\1/p' "$here/CMakeLists.txt")
. /etc/os-release
name=ogccdb-gen-$version-$ID$VERSION_ID-$(uname -m)
out=${out:-$here/dist/$name}
rm -rf "$out" "$out.tar.gz"
mkdir -p "$out/bin" "$out/lib" "$out/share"
out=$(cd "$out" && pwd)
cp "$build/ogccdb-gen" "$out/bin/"
strip "$out/bin/ogccdb-gen"

# --- Shared libraries ----------------------------------------------------------------
# Every library ldd finds but the C library and its loader, which come with the system.
skip='^(linux-vdso|ld-linux.*|libc|libm|libdl|libpthread|librt|libresolv|libutil|libanl|libmvec)\.so'
ldd "$out/bin/ogccdb-gen" | awk '/=> \// { print $1, $3 }' | while read -r lib path; do
    [[ $lib =~ $skip ]] || cp -L "$path" "$out/lib/$lib"
done
# GDAL format drivers built as plugins, if any, with the libraries they load.
plugins=$(gdal-config --prefix 2>/dev/null)/lib/$(gcc -print-multiarch)/gdalplugins
if compgen -G "$plugins/*.so" >/dev/null; then
    mkdir -p "$out/lib/gdalplugins"
    for f in "$plugins"/*.so; do
        cp "$f" "$out/lib/gdalplugins/"
        ldd "$f" | awk '/=> \// { print $1, $3 }' | while read -r lib path; do
            [[ $lib =~ $skip ]] || [ -e "$out/lib/$lib" ] || cp -L "$path" "$out/lib/$lib"
        done
    done
fi

# --- PROJ and GDAL data -----------------------------------------------------------------
proj=$(dirname "$(find "${PROJ_DATA:-/usr/share/proj}" /usr/local/share/proj /usr/share/proj \
                   -maxdepth 1 -name proj.db 2>/dev/null | head -1)")
cp -r "$proj" "$out/share/proj"
# Geoid grids fetched with projsync live in the user's PROJ folder.
for g in "${XDG_DATA_HOME:-$HOME/.local/share}"/proj/*egm*; do
    [ -e "$g" ] && cp "$g" "$out/share/proj/"
done
cp -r "$(gdal-config --datadir)" "$out/share/gdal"

# --- Launcher and notes -----------------------------------------------------------------
cat > "$out/ogccdb-gen" <<'EOF'
#!/bin/sh
# Runs bin/ogccdb-gen with the libraries and data of this folder. Arguments go to it.
# Can be linked from a folder in PATH: ln -s "$PWD/ogccdb-gen" ~/.local/bin/
HERE=$(dirname "$(readlink -f "$0")")
export LD_LIBRARY_PATH="$HERE/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export PROJ_DATA="$HERE/share/proj" PROJ_LIB="$HERE/share/proj"
export GDAL_DATA="$HERE/share/gdal" GDAL_DRIVER_PATH="$HERE/lib/gdalplugins"
exec "$HERE/bin/ogccdb-gen" "$@"
EOF
chmod +x "$out/ogccdb-gen"
core_version=$(sed -n 's/^set(PACKAGE_VERSION "\(.*\)")/\1/p' \
               "$core"/lib*/cmake/ogccdb-core/ogccdb-core-config-version.cmake 2>/dev/null || true)
cat > "$out/README.txt" <<EOF
ogccdb-gen $version, ready to run on $PRETTY_NAME ($(uname -m))
Built from ogccdb-gen $(git -C "$here" rev-parse --short HEAD) with ogccdb-core ${core_version:-?}.

Nothing needs to be installed. Unpack anywhere and run ./ogccdb-gen (--help lists
the commands). To call it by name from any folder:

  mkdir -p ~/.local/bin && ln -s "\$PWD/ogccdb-gen" ~/.local/bin/ogccdb-gen

Example:

  ./ogccdb-gen build out/CDB --elevation dem.tif --imagery image.tif
  ./ogccdb-gen check out/CDB
  ./ogccdb-gen info out/CDB

Geoid grids included: $(cd "$out/share/proj" && ls | grep -i egm | tr '\n' ' ')
(egm96_15/us_nga_egm96_15: EPSG:5773 EGM96; us_nga_egm08_25: EPSG:3855 EGM2008).
For a geoid not listed, put its grid file from the PROJ data into share/proj/, or let
PROJ fetch it over the network: PROJ_NETWORK=ON ./ogccdb-gen build ...

ogccdb-gen     launcher (sets up the folders below)
bin/           the program
lib/           the libraries it uses
share/         coordinate system data (PROJ, GDAL) and geoid grids
EOF

echo "folder: $out ($(du -sh "$out" | cut -f1), $(ls "$out/lib" | grep -c '\.so') libraries)"
tar -C "$(dirname "$out")" -czf "$out.tar.gz" "$(basename "$out")"
echo "archive: $out.tar.gz ($(du -sh "$out.tar.gz" | cut -f1))"
