#include "vectors.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <locale>
#include <map>
#include <optional>
#include <sstream>
#include <tuple>
#include <utility>
#include <variant>

#include "ogccdb/cdb13/lod.hpp"
#include "ogccdb/cdb13/model_gen.hpp"
#include "ogccdb/cdb13/model_path.hpp"
#include "ogccdb/cdb13/model_store.hpp"
#include "ogccdb/cdb13/store.hpp"
#include "ogccdb/cdb13/tile_path.hpp"
#include "ogccdb/cdb13/vector.hpp"
#include "ogccdb/cdb13/vector_attributes.hpp"
#include "ogccdb/cdb13/vector_import.hpp"
#include "ogccdb/cdb13/vector_source.hpp"
#include "ogccdb/cdb13/vector_tiling.hpp"

#include "cli.hpp"
#include "models.hpp"

namespace fs = std::filesystem;
using namespace ogccdb::cdb13;

namespace ogccdb_gen {

const std::string_view kVectorsUsage =
    "  ogccdb-gen vectors <cdb> (--source <file> [--layer NAME] [--where SQL]\n"
    "                    --dataset N --selector1 N --facc CODE [--fsc N]\n"
    "                    [--size M] [--size-from COLUMN] [--height-from COLUMN]\n"
    "                    [--name-from COLUMN] [--model building|tree]\n"
    "                    [--levels-from COLUMN] [--default-height M])...\n"
    "                   [--max-lod N] [--extent W,S,E,N]\n"
    "\n"
    "vectors imports the features of GIS vector files (any format GDAL reads, in any CRS)\n"
    "into vector datasets: 100 GSFeature, 101 GTFeature, 102 GeoPolitical, 201 roads,\n"
    "202 railways, 203 power lines, 204 rivers. Each --source starts a group; the options\n"
    "after it apply to its features: --layer and --where pick them, --dataset and\n"
    "--selector1 (CDB 1.3 Vol 1 Tables 5-24 to 5-30) name the dataset component, --facc\n"
    "and --fsc give their feature code. Points, lines and polygons go to their own files.\n"
    "--size is the Significant Size in metres (a point's model size, a line's width);\n"
    "--size-from reads it from a column, with --size for features where it is empty.\n"
    "Points and lines need one. A polygon's size comes from its shape. The size sets the\n"
    "coarsest LOD that shows the feature (CDB 1.3 Vol 1 §10.7.1.9.1); --max-lod (default\n"
    "12) is the finest LOD written. --height-from and --name-from fill HGT (metres) and\n"
    "LNAM. Z values are dropped: features sit on the terrain. Groups that share a\n"
    "dataset component are written together; their tiles replace the ones in the store.\n"
    "\n"
    "--model building raises each polygon to a 3D building (walls and a flat roof) and\n"
    "writes a point that places it into dataset 100 instead of the polygon; the models go\n"
    "to per-tile archives (datasets 300 and 303). --model tree places one of a few tree\n"
    "models (4 to 40 m high, in the GTModel library) at each point of dataset 101. The\n"
    "height is read from --height-from, else from --levels-from (3 m a level), else\n"
    "--default-height (6 m for buildings, 8 m for trees). The points get MODL, MODT,\n"
    "MLOD, AO1, BSR and HGT (CDB 1.3 Vol 1 §10.7.1.1.1); their size is the model's.\n";

namespace {

struct Group {
    fs::path file;
    VectorSourceOptions read;
    std::optional<int> dataset, selector1;
    std::string facc;
    int fsc = 0;
    std::optional<double> size;
    std::string size_from, height_from, name_from;
    std::string model, levels_from;  // --model building|tree
    std::optional<double> default_height;
};

// Height of a building level when only the number of levels is known: our
// choice, CDB 1.3 does not give one.
constexpr double kLevelHeight = 3.0;

// The leading number of a value: "12", "12.5 m" and 12.5 give a number; "", "high" none.
std::optional<double> number(const std::optional<FieldValue>& v) {
    if (!v) return std::nullopt;
    if (const auto* i = std::get_if<std::int64_t>(&*v)) return double(*i);
    if (const auto* d = std::get_if<double>(&*v)) return *d;
    if (const auto* s = std::get_if<std::string>(&*v)) {
        std::istringstream in(*s);
        in.imbue(std::locale::classic());
        double d = 0;
        if (in >> d && std::isfinite(d)) return d;
    }
    return std::nullopt;
}

std::optional<std::string> text(const std::optional<FieldValue>& v) {
    if (!v) return std::nullopt;
    if (const auto* s = std::get_if<std::string>(&*v)) return *s;
    if (const auto* i = std::get_if<std::int64_t>(&*v)) return std::to_string(*i);
    return std::nullopt;
}

// At most `n` bytes of UTF-8 text `s`, not cutting a character.
std::string truncate_utf8(std::string s, std::size_t n) {
    if (s.size() <= n) return s;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    s.resize(n);
    return s;
}

// The column `name` of a value. An empty name means the option is not used.
std::optional<FieldValue> column(const GisFeature& f, const std::string& name) {
    if (name.empty()) return std::nullopt;
    return source_attribute(f, name);
}

// The model a point places (CDB 1.3 Vol 1 §10.7.1.1.1).
struct ModelRef {
    std::string modl;
    std::string modt;  // "S" geospecific, "T" geotypical
    int mlod = 0;
    double bsr = 0;
    std::size_t packed = 0;  // index in GsModelPacker, for "S"
};

// Features of one dataset component, before they get their columns.
struct Pending {
    VectorFeature geometry;
    double size = 0;
    std::string cnam;
    std::optional<double> height;
    std::optional<std::string> name;
    std::optional<ModelRef> model;
};
struct Bucket {
    std::vector<Pending> features;
    std::map<std::string, std::pair<std::string, int>> classes;  // CNAM -> FACC, FSC
    bool height = false, name = false, models = false;
};
using ComponentKey = std::tuple<int, int, int>;  // dataset, selector1, kind

const char* kind_name(FeatureKind k) {
    switch (k) {
        case FeatureKind::point: return "points";
        case FeatureKind::lineal: return "lines";
        case FeatureKind::polygon: return "polygons";
    }
    return "?";
}

FieldDef attribute(std::string_view name) { return find_cdb_attribute(name)->field(); }

// A tree model of the GTModel library, written once for all points using it.
struct TreeModel {
    ModelId id;
    FeatureFolders folders;
    GeneratedModel model;
};

bool contains(const std::optional<GeoExtent>& e, const Position& p) {
    return !e || (p.lat >= e->south && p.lat <= e->north && p.lon >= e->west && p.lon <= e->east);
}

// One building per polygon of `f` (holes are not modelled); each gets a point
// at its model origin. `p` holds the attributes shared by all of them.
std::size_t add_buildings(const GisFeature& f, const Pending& p, const Group& g, Bucket& b, GsModelPacker& gs,
                          const std::optional<GeoExtent>& extent, std::size_t& bad) {
    std::size_t n = 0;
    for (const Polygon& poly : f.geometry.polygons) {
        if (poly.outer.empty()) {
            ++bad;
            continue;
        }
        const LocalFrame frame(poly.outer[0].lat, poly.outer[0].lon);
        std::vector<std::array<double, 2>> footprint;
        footprint.reserve(poly.outer.size());
        for (const Position& q : poly.outer) footprint.push_back(frame.to_metres(q));
        char modl[32];
        std::snprintf(modl, sizeof modl, "Building%06zu", gs.size() + 1);
        GeneratedModel m;
        try {
            m = extruded_building(modl, footprint, *p.height);
        } catch (const std::invalid_argument&) {
            ++bad;
            continue;
        }
        const Position at = frame.to_position(m.origin_east, m.origin_north);
        if (!contains(extent, at)) continue;  // its point would not be written
        Pending q = p;
        q.geometry.points = {at};
        q.size = m.significant_size;
        ModelRef r;
        r.modl = modl;
        r.modt = "S";
        r.bsr = bounding_sphere_radius(m.model);
        r.packed = gs.add(at.lat, at.lon, GSModel{ModelId{g.facc, g.fsc, modl}, std::move(m.model)}, m.significant_size);
        q.model = std::move(r);
        b.features.push_back(std::move(q));
        ++n;
    }
    return n;
}

// A tree model by height class at each point of `f`.
std::size_t add_trees(const GisFeature& f, const Pending& p, const Group& g, Bucket& b,
                      std::map<std::string, TreeModel>& trees) {
    const int height = tree_height_class(*p.height);
    char modl[16];
    std::snprintf(modl, sizeof modl, "Tree%02d", height);
    const ModelId id{g.facc, g.fsc, modl};
    const std::string key = gtmodel_entry_file_name(id);
    auto it = trees.find(key);
    if (it == trees.end())
        it = trees.emplace(key, TreeModel{id, *known_feature_folders(g.facc), simple_tree(modl, height, 0.5 * height)})
                 .first;
    for (const Position& at : f.geometry.points) {
        Pending q = p;
        q.geometry.points = {at};
        q.size = it->second.model.significant_size;
        q.height = height;  // HGT is the model's height when MODL is set
        ModelRef r;
        r.modl = modl;
        r.modt = "T";
        r.bsr = bounding_sphere_radius(it->second.model.model);
        q.model = std::move(r);
        b.features.push_back(std::move(q));
    }
    return f.geometry.points.size();
}

}  // namespace

int vectors(const fs::path& cdb, const std::vector<std::string>& args) {
    std::vector<Group> groups;
    int max_lod = 12;
    std::optional<GeoExtent> extent;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& flag = args[i];
        if (i + 1 >= args.size()) throw UsageError(flag + " needs a value");
        const std::string& v = args[++i];
        if (flag == "--source") {
            groups.push_back({});
            groups.back().file = v;
            continue;
        }
        if (flag == "--max-lod") {
            max_lod = to_int(flag, v);
            continue;
        }
        if (flag == "--extent") {
            extent = to_extent(v);
            continue;
        }
        if (groups.empty()) throw UsageError(flag + " needs a --source before it");
        Group& g = groups.back();
        if (flag == "--layer") g.read.layer = v;
        else if (flag == "--where") g.read.where = v;
        else if (flag == "--dataset") g.dataset = to_int(flag, v);
        else if (flag == "--selector1") g.selector1 = to_int(flag, v);
        else if (flag == "--facc") g.facc = v;
        else if (flag == "--fsc") g.fsc = to_int(flag, v);
        else if (flag == "--size") g.size = to_double(flag, v);
        else if (flag == "--size-from") g.size_from = v;
        else if (flag == "--height-from") g.height_from = v;
        else if (flag == "--name-from") g.name_from = v;
        else if (flag == "--model") g.model = v;
        else if (flag == "--levels-from") g.levels_from = v;
        else if (flag == "--default-height") g.default_height = to_double(flag, v);
        else throw UsageError("unknown option " + flag);
    }
    if (groups.empty()) throw UsageError("vectors needs at least one --source");
    if (max_lod < kMinLod || max_lod > kMaxLod) throw UsageError("--max-lod must be in -10..23");
    for (const Group& g : groups) {
        const std::string what = "--source " + g.file.string();
        if (!g.dataset || !g.selector1) throw UsageError(what + " needs --dataset and --selector1");
        const auto allowed = [&](FeatureKind k) { return is_valid(VectorComponent{*g.dataset, *g.selector1, k}); };
        if (!allowed(FeatureKind::point) && !allowed(FeatureKind::lineal) && !allowed(FeatureKind::polygon))
            throw UsageError(what + ": dataset " + std::to_string(*g.dataset) + " selector1 " +
                             std::to_string(*g.selector1) + " is not a vector dataset component");
        if (g.facc.empty()) throw UsageError(what + " needs --facc");
        if (g.size && !(*g.size > 0)) throw UsageError(what + ": --size must be > 0");
        if (g.default_height && !(*g.default_height > 0)) throw UsageError(what + ": --default-height must be > 0");
        if (g.model.empty()) {
            if (!g.levels_from.empty() || g.default_height)
                throw UsageError(what + ": --levels-from and --default-height need --model");
            continue;
        }
        if (g.model != "building" && g.model != "tree")
            throw UsageError(what + ": --model must be building or tree, got '" + g.model + "'");
        if (g.size || !g.size_from.empty())
            throw UsageError(what + ": --model sets the size; leave out --size and --size-from");
        // Geospecific models are placed from GSFeature, geotypical ones from
        // GTFeature (CDB 1.3 Vol 1 §10.7.3, §10.7.4).
        const int want = g.model == "building" ? kGSFeature : kGTFeature;
        if (*g.dataset != want || !allowed(FeatureKind::point))
            throw UsageError(what + ": --model " + g.model + " needs --dataset " + std::to_string(want) +
                             " with a --selector1 that has points");
        if (g.model == "tree" && !known_feature_folders(g.facc))
            throw UsageError(what + ": no GTModel library folders known for feature code " + g.facc);
    }

    const bool exists = fs::exists(cdb / fs::path(std::string(kVersionFile)));
    Store store = exists ? Store::open(cdb) : Store::create(cdb);
    std::cout << (exists ? "opened " : "created ") << store.root().string() << "\n";

    std::map<ComponentKey, Bucket> buckets;
    GsModelPacker gs;
    std::map<std::string, TreeModel> trees;
    for (const Group& g : groups) {
        VectorSourceOptions read = g.read;
        read.extent = extent;
        const VectorSource src = read_vector_source(g.file, read);
        char code[16];
        std::snprintf(code, sizeof code, "%03d", g.fsc);
        const std::string cnam = g.facc + "_" + code;
        std::size_t taken = 0, no_size = 0, wrong_kind = 0, bad_shape = 0;
        // --model building: polygons in, points out.
        const FeatureKind wanted = g.model == "building" ? FeatureKind::polygon : FeatureKind::point;
        for (const GisFeature& f : src.features) {
            // CDB 1.3 Vol 1 Tables 5-24 to 5-30: e.g. a road network has lines only.
            if (g.model.empty() ? !is_valid(VectorComponent{*g.dataset, *g.selector1, f.kind}) : f.kind != wanted) {
                ++wrong_kind;
                continue;
            }
            Pending p;
            p.cnam = cnam;
            p.height = number(column(f, g.height_from));
            if (auto n = text(column(f, g.name_from)); n && !n->empty())
                p.name = truncate_utf8(*n, std::size_t(find_cdb_attribute("LNAM")->width));
            Bucket& b = buckets[{*g.dataset, *g.selector1, int(g.model.empty() ? f.kind : FeatureKind::point)}];
            b.classes[cnam] = {g.facc, g.fsc};
            b.name = b.name || !g.name_from.empty();
            if (!g.model.empty()) {
                if (!p.height)
                    if (auto levels = number(column(f, g.levels_from)); levels && *levels > 0)
                        p.height = *levels * kLevelHeight;
                if (!p.height || !(*p.height > 0))
                    p.height = g.default_height.value_or(g.model == "building" ? 6.0 : 8.0);
                b.height = b.models = true;
                if (g.model == "building")
                    taken += add_buildings(f, p, g, b, gs, extent, bad_shape);
                else
                    taken += add_trees(f, p, g, b, trees);
                continue;
            }
            p.geometry = f.geometry;
            p.size = number(column(f, g.size_from)).value_or(g.size.value_or(0.0));
            if (f.kind != FeatureKind::polygon && !(p.size > 0)) {
                ++no_size;
                continue;
            }
            if (f.kind == FeatureKind::polygon && !g.size_from.empty() && !number(column(f, g.size_from)))
                p.size = 0;  // polygons without a size of their own take their shape's
            b.height = b.height || !g.height_from.empty();
            b.features.push_back(std::move(p));
            ++taken;
        }
        std::cout << g.file.string();
        if (!g.read.layer.empty()) std::cout << " (" << g.read.layer << ")";
        std::cout << ": " << taken << " features";
        if (wrong_kind)
            std::cout << ", " << wrong_kind << " left out ("
                      << (g.model.empty() ? "kind not used by this dataset component"
                          : g.model == "building" ? "not a polygon" : "not a point")
                      << ")";
        if (no_size) std::cout << ", " << no_size << " left out (no size; give --size)";
        if (bad_shape) std::cout << ", " << bad_shape << " left out (footprint not usable)";
        if (src.skipped) std::cout << ", " << src.skipped << " left out (no geometry, or mixed kinds)";
        std::cout << "\n";
    }

    // CDB 1.3 Vol 1 §10.7.1.3 (MLOD): the LOD where the model is found; never
    // finer than the Tile-LOD of the point (CDB 3.2 Vol 1 §5.7.1.3.38). Points
    // go to the Tile-LOD of their size, so a model moved to a finer tile (its
    // archive was full) takes its point along.
    gs.pack(max_lod);
    for (auto& [key, b] : buckets)
        for (Pending& p : b.features) {
            if (!p.model) continue;
            const int lod = std::min(lod_for_significant_size(p.size), max_lod);
            p.model->mlod = p.model->modt == "S" ? gs.lod(p.model->packed) : lod;
            if (p.model->mlod > lod) p.size = significant_size_for_lod(p.model->mlod);
        }
    if (gs.size()) {
        gs.write(store.root());
        const auto t = gs.tiles();
        std::cout << dataset_name(kGSModelGeometry).value_or("Dataset") << ": " << gs.size() << " models in "
                  << t.size() << " tiles (" << lod_name(t.front().lod) << " to " << lod_name(t.back().lod) << ")\n";
    }
    for (const auto& [file, t] : trees) {
        // The model file goes to the LOD of its size, at most --max-lod, as the
        // points' MLOD says.
        const double ss = t.model.significant_size;
        const int lod = std::min(lod_for_significant_size(ss), max_lod);
        const fs::path entry = write_gtmodel(store.root(), t.id, t.folders, t.model.model,
                                             lod == lod_for_significant_size(ss) ? ss : significant_size_for_lod(lod));
        std::cout << "GTModel library: " << entry.lexically_relative(store.root()).generic_string() << "\n";
    }

    for (const auto& [key, b] : buckets) {
        const auto [dataset, selector1, kind_index] = key;
        const auto kind = FeatureKind(kind_index);
        VectorImportOptions o;
        o.component = VectorComponent{dataset, selector1, kind};
        o.max_lod = max_lod;
        o.extent = extent;
        // CDB 1.3 Vol 1 §10.7.1.2.3: the first instance-level column is CNAM;
        // the class-level file holds the attributes shared by a class.
        o.fields = {attribute("CNAM")};
        if (kind == FeatureKind::lineal) o.fields.push_back(attribute("WGP"));
        if (b.height) o.fields.push_back(attribute("HGT"));
        if (b.name) o.fields.push_back(attribute("LNAM"));
        // CDB 1.3 Vol 1 §10.7.1.1.1: FACC, FSC (class level), MODL, MODT and MLOD
        // link a point to its model; AO1 0 keeps the model's Y axis north
        // (Requirement 108). BSR and HGT come with MODL (CDB 3.2 Vol 2 Annex A
        // Table A-2).
        if (b.models)
            for (const char* a : {"MODL", "MODT", "MLOD", "AO1", "BSR"}) o.fields.push_back(attribute(a));
        o.class_fields = {attribute("CNAM"), attribute("FACC"), attribute("FSC")};
        for (const auto& [cnam, c] : b.classes)
            o.classes.push_back({cnam, c.first, std::int64_t{c.second}});

        std::vector<SourceFeature> in;
        in.reserve(b.features.size());
        for (const Pending& p : b.features) {
            SourceFeature s;
            s.feature = p.geometry;
            s.significant_size = p.size;
            s.feature.values = {p.cnam};
            if (kind == FeatureKind::lineal) s.feature.values.push_back(p.size);
            if (b.height) s.feature.values.push_back(p.height ? FieldValue{*p.height} : FieldValue{});
            if (b.name) s.feature.values.push_back(p.name ? FieldValue{*p.name} : FieldValue{});
            if (b.models && p.model)
                s.feature.values.insert(s.feature.values.end(),
                                        {p.model->modl, p.model->modt, std::int64_t{p.model->mlod}, 0.0, p.model->bsr});
            else if (b.models)
                s.feature.values.insert(s.feature.values.end(), 5, FieldValue{});
            in.push_back(std::move(s));
        }
        const VectorImportResult r = store.import_vectors(in, o);
        char code[48];
        std::snprintf(code, sizeof code, "D%03d S%03d T%03d", dataset, selector1, feature_selector2(kind));
        std::cout << dataset_name(dataset).value_or("Dataset") << " (" << code << ", " << kind_name(kind)
                  << "): " << r.features << " features in " << r.tiles.size() << " tiles";
        if (!r.tiles.empty())
            std::cout << " (" << lod_name(r.tiles.front().lod) << " to "
                      << lod_name(std::max_element(r.tiles.begin(), r.tiles.end(),
                                                   [](const TileAddress& a, const TileAddress& c) {
                                                       return a.lod < c.lod;
                                                   })->lod)
                      << ")";
        if (r.skipped) std::cout << ", " << r.skipped << " outside the extent";
        if (r.deferred) std::cout << ", " << r.deferred << " moved to finer tiles (tile full)";
        std::cout << "\n";
    }
    return 0;
}

}  // namespace ogccdb_gen
