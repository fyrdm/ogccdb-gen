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
#include "ogccdb/cdb13/store.hpp"
#include "ogccdb/cdb13/tile_path.hpp"
#include "ogccdb/cdb13/vector.hpp"
#include "ogccdb/cdb13/vector_attributes.hpp"
#include "ogccdb/cdb13/vector_import.hpp"
#include "ogccdb/cdb13/vector_source.hpp"

#include "cli.hpp"

namespace fs = std::filesystem;
using namespace ogccdb::cdb13;

namespace ogccdb_gen {

const std::string_view kVectorsUsage =
    "  ogccdb-gen vectors <cdb> (--source <file> [--layer NAME] [--where SQL]\n"
    "                    --dataset N --selector1 N --facc CODE [--fsc N]\n"
    "                    [--size M] [--size-from COLUMN] [--height-from COLUMN]\n"
    "                    [--name-from COLUMN])...\n"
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
    "dataset component are written together; their tiles replace the ones in the store.\n";

namespace {

struct Group {
    fs::path file;
    VectorSourceOptions read;
    std::optional<int> dataset, selector1;
    std::string facc;
    int fsc = 0;
    std::optional<double> size;
    std::string size_from, height_from, name_from;
};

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

// Features of one dataset component, before they get their columns.
struct Pending {
    VectorFeature geometry;
    double size = 0;
    std::string cnam;
    std::optional<double> height;
    std::optional<std::string> name;
};
struct Bucket {
    std::vector<Pending> features;
    std::map<std::string, std::pair<std::string, int>> classes;  // CNAM -> FACC, FSC
    bool height = false, name = false;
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
    }

    const bool exists = fs::exists(cdb / fs::path(std::string(kVersionFile)));
    Store store = exists ? Store::open(cdb) : Store::create(cdb);
    std::cout << (exists ? "opened " : "created ") << store.root().string() << "\n";

    std::map<ComponentKey, Bucket> buckets;
    for (const Group& g : groups) {
        VectorSourceOptions read = g.read;
        read.extent = extent;
        const VectorSource src = read_vector_source(g.file, read);
        char code[16];
        std::snprintf(code, sizeof code, "%03d", g.fsc);
        const std::string cnam = g.facc + "_" + code;
        std::size_t taken = 0, no_size = 0, wrong_kind = 0;
        for (const GisFeature& f : src.features) {
            // CDB 1.3 Vol 1 Tables 5-24 to 5-30: e.g. a road network has lines only.
            if (!is_valid(VectorComponent{*g.dataset, *g.selector1, f.kind})) {
                ++wrong_kind;
                continue;
            }
            Pending p;
            p.geometry = f.geometry;
            p.size = number(column(f, g.size_from)).value_or(g.size.value_or(0.0));
            if (f.kind != FeatureKind::polygon && !(p.size > 0)) {
                ++no_size;
                continue;
            }
            if (f.kind == FeatureKind::polygon && !g.size_from.empty() && !number(column(f, g.size_from)))
                p.size = 0;  // polygons without a size of their own take their shape's
            p.cnam = cnam;
            p.height = number(column(f, g.height_from));
            if (auto n = text(column(f, g.name_from)); n && !n->empty())
                p.name = truncate_utf8(*n, std::size_t(find_cdb_attribute("LNAM")->width));
            Bucket& b = buckets[{*g.dataset, *g.selector1, int(f.kind)}];
            b.classes[cnam] = {g.facc, g.fsc};
            b.height = b.height || !g.height_from.empty();
            b.name = b.name || !g.name_from.empty();
            b.features.push_back(std::move(p));
            ++taken;
        }
        std::cout << g.file.string();
        if (!g.read.layer.empty()) std::cout << " (" << g.read.layer << ")";
        std::cout << ": " << taken << " features";
        if (wrong_kind) std::cout << ", " << wrong_kind << " left out (kind not used by this dataset component)";
        if (no_size) std::cout << ", " << no_size << " left out (no size; give --size)";
        if (src.skipped) std::cout << ", " << src.skipped << " left out (no geometry, or mixed kinds)";
        std::cout << "\n";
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
