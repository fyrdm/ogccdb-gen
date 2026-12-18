// ogccdb-gen: builds an OGC CDB 1.3 data store from GeoTIFF/DEM and RGB
// GeoTIFF inputs and GIS vector files, and lists and checks its tiles. Built on the ogccdb-core library.

#include <stdexcept>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iostream>
#include <map>
#include <locale>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "ogccdb/cdb13/elevation_import.hpp"
#include "ogccdb/cdb13/lod.hpp"
#include "ogccdb/cdb13/model_archive.hpp"
#include "ogccdb/cdb13/model_store.hpp"
#include "ogccdb/cdb13/store.hpp"
#include "ogccdb/cdb13/tile.hpp"
#include "ogccdb/cdb13/tile_path.hpp"
#include "ogccdb/cdb13/vector.hpp"

#include "cli.hpp"
#include "vectors.hpp"

namespace fs = std::filesystem;
using namespace ogccdb::cdb13;
using namespace ogccdb_gen;

namespace {

constexpr std::string_view kUsage =
    "usage:\n"
    "  ogccdb-gen build <cdb> [[--elevation-vertical-crs CRS|none] --elevation <dem.tif|folder>]...\n"
    "                   [--imagery <image.tif|folder>]...\n"
    "                   [--min-lod N] [--max-lod N] [--resampling nearest|bilinear|cubic|average]\n"
    "                   [--elevation-min-lod N] [--elevation-max-lod N] [--elevation-resampling R]\n"
    "                   [--imagery-min-lod N] [--imagery-max-lod N] [--imagery-resampling R]\n"
    "                   [--quality 1..100] [--extent W,S,E,N] [--no-fill] [--comment TEXT]\n"
    "  ogccdb-gen list <cdb> [--dataset N] [--lod N]\n"
    "  ogccdb-gen info <cdb> [--dataset N] [--lod N]\n"
    "  ogccdb-gen check <cdb> [--dataset N] [--lod N]\n"
    "\n"
    "build creates the CDB Version <cdb> (Metadata/Version.xml) if it does not exist yet,\n"
    "then imports the Elevation and Imagery sources into it. Repeat --elevation or\n"
    "--imagery, or name a folder (its .tif files, by name), to mosaic several inputs of\n"
    "any size, resolution and CRS; where they overlap, the finer one wins (the later one\n"
    "at equal resolution).\n"
    "LODs: by default from LOD -10 to as fine as each input's resolution allows, set per\n"
    "dataset. --min-lod, --max-lod and --resampling apply to both datasets; the\n"
    "--elevation-* and --imagery-* forms set one dataset and win over them.\n"
    "Elevation heights are taken as WGS-84 ellipsoid heights (CDB 1.3 Vol 1 §10.6.1.3.1).\n"
    "--elevation-vertical-crs names the vertical CRS of the --elevation inputs that\n"
    "follow it, e.g. EPSG:3855 (EGM2008 height) or EPSG:5773 (EGM96 height), and their\n"
    "heights are converted to ellipsoid heights (PROJ needs the geoid grid); none goes\n"
    "back to ellipsoid heights.\n"
    "--extent (degrees) imports only the tiles that overlap it, e.g. one geocell:\n"
    "--extent 8,47,9,48.\n"
    "Tiles are written whole (CDB 1.3 Vol 1 §8.6.1.1): where no input covers part of a\n"
    "tile, that part gets the dataset default value from Metadata/Defaults.xml, else\n"
    "the spec's (0 m for Elevation, gray 0.5 for Imagery). --no-fill leaves such tiles\n"
    "out instead, with the finer tiles under them (§7.1.2.2 Requirement 15).\n"
    "list prints the tile files of <cdb>, one path per line.\n"
    "info prints, per dataset component, LOD and geocell, how many of the geocell's tiles\n"
    "<cdb> holds.\n"
    "check reads every file under <cdb>/Tiles and prints one line per problem: a path\n"
    "that is not a CDB tile path, a tile that cannot be read (format, size, channels,\n"
    "data type, vector shapes and attributes), or a raster tile whose parent at the LOD\n"
    "above is missing (CDB 1.3 Vol 1 §7.1.2.2 Requirement 15; a missing vector tile is\n"
    "an empty one), or a point whose model (MODL) is missing. It exits with 1 if it\n"
    "finds a problem.\n";

Resampling to_resampling(const std::string& v) {
    if (v == "nearest") return Resampling::nearest;
    if (v == "bilinear") return Resampling::bilinear;
    if (v == "cubic") return Resampling::cubic;
    if (v == "average") return Resampling::average;
    throw UsageError("unknown resampling '" + v + "'");
}

// The .tif/.tiff files of folder `p`, sorted by name, or `p` itself.
std::vector<fs::path> expand(const fs::path& p) {
    if (!fs::is_directory(p)) return {p};
    std::vector<fs::path> out;
    for (const auto& e : fs::directory_iterator(p)) {
        std::string ext = e.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return char(std::tolower(c)); });
        if (e.is_regular_file() && (ext == ".tif" || ext == ".tiff")) out.push_back(e.path());
    }
    if (out.empty()) throw UsageError("no .tif files in " + p.string());
    std::sort(out.begin(), out.end());
    return out;
}

// " (<coarsest LOD> to <finest LOD>)" of the tiles, or nothing if there are none.
std::string lod_range(const std::vector<TileAddress>& tiles) {
    if (tiles.empty()) return "";
    const auto [lo, hi] = std::minmax_element(
        tiles.begin(), tiles.end(), [](const TileAddress& a, const TileAddress& b) { return a.lod < b.lod; });
    return " (" + lod_name(lo->lod) + " to " + lod_name(hi->lod) + ")";
}

// CDB 1.3 Vol 1 §7.1.2.2 Requirement 15: each tile needs its parent down to
// LOD -10, so an import that starts finer relies on the store holding them.
void warn_min_lod(std::string_view what, int min_lod) {
    if (min_lod > kMinLod)
        std::cout << "warning: " << what << " starts at " << lod_name(min_lod) << "; its tiles need their parents"
                  << " down to " << lod_name(kMinLod) << " (Requirement 15), see `ogccdb-gen check`\n";
}

void report(std::string_view what, const RasterImportResult& r, PartialTiles partial) {
    std::cout << what << ": " << r.written.size() << " tiles written" << lod_range(r.written);
    if (partial == PartialTiles::skip)
        std::cout << ", " << r.skipped.size() << " left out (partly covered, or under a tile left out)";
    else if (!r.filled.empty())
        std::cout << ", " << r.filled.size() << " of them partly covered and filled with the default value"
                  << lod_range(r.filled);
    std::cout << "\n";
}

// LOD and resampling options given for both datasets and for one of them.
struct DatasetOptions {
    std::optional<int> min_lod, max_lod;
    std::optional<Resampling> resampling;
};

void apply(const DatasetOptions& o, RasterImportOptions& to) {
    if (o.min_lod) to.min_lod = *o.min_lod;
    if (o.max_lod) to.max_lod = *o.max_lod;
    if (o.resampling) to.resampling = *o.resampling;
}

// Parses --<prefix>min-lod, --<prefix>max-lod and --<prefix>resampling.
bool parse_dataset_option(const std::string& prefix, const std::string& flag, const std::string& v,
                          DatasetOptions& o) {
    if (flag == "--" + prefix + "min-lod") o.min_lod = to_int(flag, v);
    else if (flag == "--" + prefix + "max-lod") o.max_lod = to_int(flag, v);
    else if (flag == "--" + prefix + "resampling") o.resampling = to_resampling(v);
    else return false;
    return true;
}

int build(const fs::path& cdb, const std::vector<std::string>& args) {
    std::vector<ElevationSource> elevation;
    std::vector<fs::path> imagery;
    std::string vertical_crs;  // of the --elevation inputs that follow; empty = ellipsoid
    bool vertical_crs_unused = false;
    std::optional<std::string> comment;
    DatasetOptions both, elevation_only, imagery_only;
    ImageryImportOptions imagery_opt;
    std::optional<GeoExtent> extent;
    PartialTiles partial = PartialTiles::fill_default;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& flag = args[i];
        if (flag == "--no-fill") {
            partial = PartialTiles::skip;
            continue;
        }
        if (i + 1 >= args.size()) throw UsageError(flag + " needs a value");
        const std::string& v = args[++i];
        if (flag == "--elevation") {
            for (const fs::path& f : expand(v)) elevation.push_back({f, vertical_crs});
            vertical_crs_unused = false;
        } else if (flag == "--elevation-vertical-crs") {
            vertical_crs = v == "none" ? "" : v;
            vertical_crs_unused = true;
        } else if (flag == "--imagery") {
            const auto files = expand(v);
            imagery.insert(imagery.end(), files.begin(), files.end());
        }
        else if (parse_dataset_option("", flag, v, both)) {}
        else if (parse_dataset_option("elevation-", flag, v, elevation_only)) {}
        else if (parse_dataset_option("imagery-", flag, v, imagery_only)) {}
        else if (flag == "--quality") imagery_opt.encoding.quality = to_int(flag, v);
        else if (flag == "--extent") extent = to_extent(v);
        else if (flag == "--comment") comment = v;
        else throw UsageError("unknown option " + flag);
    }
    if (vertical_crs_unused)
        throw UsageError("--elevation-vertical-crs applies to the --elevation inputs after it");

    const bool exists = fs::exists(cdb / fs::path(std::string(kVersionFile)));
    if (exists && comment) throw UsageError("--comment only applies to a new CDB");
    VersionMetadata version;
    version.comment = comment;
    Store store = exists ? Store::open(cdb) : Store::create(cdb, version);
    std::cout << (exists ? "opened " : "created ") << store.root().string() << "\n";

    RasterImportOptions elevation_opt;
    elevation_opt.extent = imagery_opt.extent = extent;
    elevation_opt.partial = imagery_opt.partial = partial;
    apply(both, elevation_opt);
    apply(elevation_only, elevation_opt);
    apply(both, imagery_opt);
    apply(imagery_only, imagery_opt);
    if (!elevation.empty()) {
        report("Elevation", store.import_elevation(elevation, elevation_opt), partial);
        warn_min_lod("Elevation", elevation_opt.min_lod);
    }
    if (!imagery.empty()) {
        report("Imagery", store.import_imagery(imagery, imagery_opt), partial);
        warn_min_lod("Imagery", imagery_opt.min_lod);
    }
    return 0;
}

TileQuery parse_query(const std::vector<std::string>& args) {
    TileQuery q;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& flag = args[i];
        if (i + 1 >= args.size()) throw UsageError(flag + " needs a value");
        const std::string& v = args[++i];
        if (flag == "--dataset") q.dataset = to_int(flag, v);
        else if (flag == "--lod") q.lod = to_int(flag, v);
        else throw UsageError("unknown option " + flag);
    }
    return q;
}

int list(const fs::path& cdb, const std::vector<std::string>& args) {
    const TileQuery q = parse_query(args);
    const Store store = Store::open(cdb);
    for (const TileFile& f : store.list_tiles(q)) std::cout << relative_path(f) << "\n";
    return 0;
}

std::string geocell_name(Geocell g) { return latitude_name(g.lat) + longitude_name(g.lon); }

int info(const fs::path& cdb, const std::vector<std::string>& args) {
    const TileQuery q = parse_query(args);
    const Store store = Store::open(cdb);
    const std::vector<TileFile> files = store.list_tiles(q);
    const auto& spec = store.version().specification;
    std::cout << store.root().string() << ": CDB " << (spec ? spec->version : "?") << ", "
              << files.size() << " tiles\n";

    // list_tiles() sorts by dataset, selectors, LOD and geocell, so equal keys are adjacent.
    using Key = std::tuple<int, int, int, int, int, int>;  // dataset, S, T, LOD, lat, lon
    const auto key = [](const TileFile& f) {
        return Key{f.dataset, f.selector1, f.selector2, f.tile.lod, f.tile.geocell.lat,
                   f.tile.geocell.lon};
    };
    std::optional<std::tuple<int, int, int>> component;
    bool partial = false;
    for (std::size_t i = 0; i < files.size();) {
        std::size_t j = i;
        while (j < files.size() && key(files[j]) == key(files[i])) ++j;
        const TileFile& f = files[i];
        if (component != std::tuple{f.dataset, f.selector1, f.selector2}) {
            component = {f.dataset, f.selector1, f.selector2};
            char code[32];
            std::snprintf(code, sizeof code, "D%03d S%03d T%03d", f.dataset, f.selector1,
                          f.selector2);
            std::cout << dataset_name(f.dataset).value_or("Dataset") << " (" << code << ")\n";
        }
        // CDB 1.3 Vol 1 §7.1.2.1 Req 14, §7.1.2.3 Req 16: one tile per geocell up to LOD 0,
        // then 2^LOD x 2^LOD.
        const std::int64_t total = tiles_per_geocell(f.tile.lod);
        const std::size_t n = j - i;
        partial = partial || std::int64_t(n) < total;
        std::cout << "  " << lod_name(f.tile.lod) << "  " << geocell_name(f.tile.geocell) << "  "
                  << n << " of " << total << " tiles" << (std::int64_t(n) < total ? "  partial" : "")
                  << "\n";
        i = j;
    }
    if (partial) std::cout << "partial: the store holds only some of the geocell's tiles at that LOD\n";
    return 0;
}

bool is_vector_dataset(int dataset) {
    for (int d : {kGSFeature, kGTFeature, kGeoPolitical, kRoadNetwork, kRailRoadNetwork, kPowerLineNetwork,
                  kHydrographyNetwork})
        if (d == dataset) return true;
    return false;
}

// The vector component whose feature Shapefile (.shp) `f` is; nullopt otherwise.
std::optional<VectorComponent> vector_component(const TileFile& f) {
    for (FeatureKind k : {FeatureKind::point, FeatureKind::lineal, FeatureKind::polygon}) {
        const VectorComponent c{f.dataset, f.selector1, k};
        if (is_valid(c) && f == vector_feature_file(f.tile, c)) return c;
    }
    return std::nullopt;
}

bool is_model_dataset(int dataset) {
    return dataset == kGSModelGeometry || dataset == kGSModelTexture || dataset == kGSModelDescriptor;
}

// Problems with the models that the points of `t` name (CDB 1.3 Vol 1
// §10.7.1.1.1): a geotypical model must be in the GTModel library, a
// geospecific one in the geometry archive of its MLOD tile, and MLOD not finer
// than the point's tile (CDB 3.2 Vol 1 §5.7.1.3.38). `archives` caches the
// model ids of the archives read so far.
std::vector<std::string> model_problems(const Store& store, const VectorTile& t,
                                        std::map<std::string, std::set<std::string>>& archives) {
    std::vector<std::string> out;
    if (t.component.kind != FeatureKind::point) return out;
    const auto str = [](const std::optional<FieldValue>& v) {
        const auto* s = v ? std::get_if<std::string>(&*v) : nullptr;
        return s ? *s : std::string();
    };
    const auto num = [](const std::optional<FieldValue>& v) -> std::optional<std::int64_t> {
        if (const auto* i = v ? std::get_if<std::int64_t>(&*v) : nullptr) return *i;
        return std::nullopt;
    };
    for (std::size_t i = 0; i < t.features.size(); ++i) {
        const std::string modl = str(attribute(t, i, "MODL"));
        if (modl.empty() || t.features[i].points.empty()) continue;
        const ModelId id{str(attribute(t, i, "FACC")), int(num(attribute(t, i, "FSC")).value_or(0)), modl};
        const std::string what = "feature " + std::to_string(i) + ": model " + modl;
        try {
            if (str(attribute(t, i, "MODT")) == "T") {
                if (!find_gtmodel(store.root(), id)) out.push_back(what + " is not in the GTModel library");
                continue;
            }
            const auto mlod = num(attribute(t, i, "MLOD"));
            if (!mlod) {
                out.push_back(what + " has no MLOD");
                continue;
            }
            if (*mlod > t.tile.lod) {
                out.push_back(what + ": MLOD " + std::to_string(*mlod) + " is finer than the tile");
                continue;
            }
            const Position& at = t.features[i].points.front();
            const auto tile = tile_from_latlon(at.lat, at.lon, int(*mlod));
            if (!tile) {
                out.push_back(what + ": MLOD " + std::to_string(*mlod) + " is not a LOD");
                continue;
            }
            TileFile f;
            f.tile = *tile;
            f.dataset = kGSModelGeometry;
            f.selector1 = f.selector2 = 1;
            f.extension = "flt";
            const std::string key = relative_path(f);
            auto it = archives.find(key);
            if (it == archives.end()) {
                std::set<std::string> names;
                for (const GSModel& m : read_gsmodel_tile(store.root(), *tile))
                    names.insert(gsmodel_file_name(f, m.id));
                it = archives.emplace(key, std::move(names)).first;
            }
            if (!it->second.count(gsmodel_file_name(f, id)))
                out.push_back(what + " is not in the " + lod_name(int(*mlod)) + " model archive");
        } catch (const std::exception& e) {
            out.push_back(what + ": " + e.what());
        }
    }
    return out;
}

// Problems in the files under <cdb>/Tiles: paths that are not tile paths, and
// tiles the ogccdb-core readers reject. The readers apply the CDB rules on
// format, raster size, channels and data type.
int check(const fs::path& cdb, const std::vector<std::string>& args) {
    const TileQuery q = parse_query(args);
    const Store store = Store::open(cdb);
    const fs::path tiles = store.root() / "Tiles";
    std::vector<fs::path> paths;
    if (fs::exists(tiles))
        for (const auto& e : fs::recursive_directory_iterator(tiles))
            if (!e.is_directory()) paths.push_back(e.path());
    std::sort(paths.begin(), paths.end());

    // Every tile file in the store, by dataset component, to look up parents.
    using Key = std::tuple<int, int, int, int, int, int, int, int>;
    const auto key = [](const TileFile& f) {
        return Key{f.dataset, f.selector1, f.selector2, f.tile.geocell.lat, f.tile.geocell.lon,
                   f.tile.lod, f.tile.u, f.tile.r};
    };
    std::set<Key> present;
    std::vector<std::pair<std::string, TileFile>> checked;

    std::size_t read = 0, skipped = 0, problems = 0;
    std::map<std::string, std::set<std::string>> archives;
    for (const fs::path& path : paths) {
        const std::string rel = path.lexically_relative(store.root()).generic_string();
        const auto parsed = parse_path(rel);
        if (!parsed || !parsed->root.empty()) {
            std::cout << rel << ": not a CDB tile path\n";
            ++problems;
            continue;
        }
        const TileFile& f = parsed->file;
        present.insert(key(f));
        if ((q.dataset && f.dataset != *q.dataset) || (q.lod && f.tile.lod != *q.lod)) continue;
        checked.emplace_back(rel, f);
        try {
            const ImageryComponent c{f.selector1, f.selector2};
            const std::optional<VectorComponent> v = vector_component(f);
            if (f == elevation_file(f.tile)) store.read_elevation(f.tile);
            else if (f.dataset == kImagery && is_valid(c) && f == imagery_file(f.tile, c))
                store.read_imagery(f.tile, c);
            else if (v) {
                if (const auto t = store.read_vector(f.tile, *v))
                    for (const std::string& p : model_problems(store, *t, archives)) {
                        std::cout << rel << ": " << p << "\n";
                        ++problems;
                    }
            } else if (is_vector_dataset(f.dataset)) continue;  // .shx, .dbf: read with their .shp
            else if (f.dataset == kGSModelGeometry) read_gsmodel_tile(store.root(), f.tile);
            else if (is_model_dataset(f.dataset)) list_model_archive(path);
            else {
                ++skipped;
                continue;
            }
            ++read;
        } catch (const std::exception& e) {
            // The readers prefix the message with the file's path. Compare it as a
            // path: on Windows its separators may mix '/' and '\'.
            std::string why = e.what();
            const std::size_t n = path.string().size();
            if (why.size() >= n + 2 && why.compare(n, 2, ": ") == 0 &&
                fs::path(why.substr(0, n)) == path) why.erase(0, n + 2);
            std::cout << rel << ": " << why << "\n";
            ++problems;
        }
    }
    // CDB 1.3 Vol 1 §7.1.2.2 Requirement 15: the LOD hierarchy of a geocell is
    // complete, so every tile finer than LOD -10 has its parent (§7.1.2.3).
    for (const auto& [rel, f] : checked) {
        // A missing vector tile is an empty one (CDB 1.3 Vol 1 §10.7.3.1, §10.7.3.2
        // and the Default Read/Write Value of each vector dataset): coarser tiles
        // without features have no files.
        // The same holds for model archives: a tile without models has none.
        if (is_vector_dataset(f.dataset) || is_model_dataset(f.dataset)) continue;
        const auto parent = parent_tile(f.tile);
        if (!parent) continue;
        TileFile p = f;
        p.tile = *parent;
        if (!present.count(key(p))) {
            std::cout << rel << ": parent tile " << relative_path(p) << " is missing (Requirement 15)\n";
            ++problems;
        }
    }
    std::cout << read << " tiles read, " << problems << " problems";
    if (skipped) std::cout << ", " << skipped << " tiles of components not read";
    std::cout << "\n";
    return problems ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    try {
        if (args.size() == 1 && (args[0] == "-h" || args[0] == "--help")) {
            std::cout << kUsage << "\n" << kVectorsUsage;
            return 0;
        }
        if (args.size() < 2) throw UsageError("missing command or CDB folder");
        const std::vector<std::string> rest(args.begin() + 2, args.end());
        if (args[0] == "build") return build(args[1], rest);
        if (args[0] == "list") return list(args[1], rest);
        if (args[0] == "info") return info(args[1], rest);
        if (args[0] == "check") return check(args[1], rest);
        if (args[0] == "vectors") return vectors(args[1], rest);
        throw UsageError("unknown command " + args[0]);
    } catch (const UsageError& e) {
        std::cerr << "ogccdb-gen: " << e.what() << "\n" << kUsage << "\n" << kVectorsUsage;
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "ogccdb-gen: " << e.what() << "\n";
        return 1;
    }
}
