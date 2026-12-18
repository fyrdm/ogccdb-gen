#include <gdal_priv.h>
#include <gtest/gtest.h>
#include <ogr_spatialref.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <set>
#include <variant>
#include <vector>

#include "ogccdb/cdb13/lod.hpp"
#include "ogccdb/cdb13/model_store.hpp"
#include "ogccdb/cdb13/store.hpp"
#include "ogccdb/cdb13/vector.hpp"

using namespace ogccdb::cdb13;
namespace fs = std::filesystem;

namespace {

// Synthetic inputs over N10E010: a tilted plane for Elevation and gentle
// ramps for Imagery, which bilinear resampling reproduces (see the import tests).
double plane(double lat, double lon) { return 1000.0 + 200.0 * lat - 100.0 * lon; }
std::array<double, 3> rgb(double lat, double lon) {
    return {40.0 + 100.0 * (lon - 9.75), 30.0 + 120.0 * (lat - 9.75), 200.0 - 50.0 * (lon - 9.75)};
}

// 0.0025 degree pixels over [9.75, 11.25]: covers N10E010 with a margin, and
// the default finest LOD is -2 (256 posts per degree, not finer than 400).
constexpr int kSize = 600;
constexpr double kPx = 1.5 / kSize;
constexpr int kFinestLod = -2;
const Geocell kCell{10, 10};

// Text mode, so the generator's output reads with '\n' line ends on Windows too.
std::string read_text(const fs::path& p) {
    std::ifstream in(p);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

class GenTest : public ::testing::Test {
protected:
    void SetUp() override {
        GDALAllRegister();
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        dir_ = fs::temp_directory_path() / (std::string("ogccdb_gen_") + info->name());
        fs::remove_all(dir_);
        fs::create_directories(dir_ / "src");
        root_ = dir_ / "cdb";
    }
    void TearDown() override { fs::remove_all(dir_); }

    // Writes a kSize x kSize GeoTIFF in EPSG:4326 over [9.75, 11.25]^2 with
    // value(lon, lat) of each band at the pixel centres.
    fs::path make_source(const std::string& name, GDALDataType type, const std::vector<GDALColorInterp>& interp,
                         const std::function<std::vector<double>(double, double)>& value) {
        const fs::path path = dir_ / "src" / name;
        const int nb = int(interp.size());
        auto* drv = GetGDALDriverManager()->GetDriverByName("GTiff");
        GDALDataset* ds = drv->Create(path.string().c_str(), kSize, kSize, nb, type, nullptr);
        EXPECT_NE(ds, nullptr);
        OGRSpatialReference srs;
        srs.importFromEPSG(4326);
        ds->SetSpatialRef(&srs);
        std::array<double, 6> gt = {9.75, kPx, 0, 11.25, 0, -kPx};
        ds->SetGeoTransform(gt.data());
        std::vector<std::vector<float>> bands(nb, std::vector<float>(std::size_t(kSize) * kSize));
        for (int j = 0; j < kSize; ++j)
            for (int i = 0; i < kSize; ++i) {
                const auto v = value(gt[0] + (i + 0.5) * gt[1], gt[3] + (j + 0.5) * gt[5]);
                for (int b = 0; b < nb; ++b)
                    bands[b][std::size_t(j) * kSize + i] = float(type == GDT_Byte ? std::round(v[b]) : v[b]);
            }
        for (int b = 0; b < nb; ++b) {
            GDALRasterBand* band = ds->GetRasterBand(b + 1);
            band->SetColorInterpretation(interp[b]);
            EXPECT_EQ(band->RasterIO(GF_Write, 0, 0, kSize, kSize, bands[b].data(), kSize, kSize, GDT_Float32,
                                     0, 0, nullptr),
                      CE_None);
        }
        GDALClose(ds);
        return path;
    }
    fs::path make_dem() {
        return make_source("dem.tif", GDT_Float32, {GCI_GrayIndex},
                           [](double lon, double lat) { return std::vector<double>{plane(lat, lon)}; });
    }
    fs::path make_rgb() {
        return make_source("rgb.tif", GDT_Byte, {GCI_RedBand, GCI_GreenBand, GCI_BlueBand},
                           [](double lon, double lat) {
                               const auto c = rgb(lat, lon);
                               return std::vector<double>(c.begin(), c.end());
                           });
    }

    // Checks a store built from make_dem() and make_rgb() with default options:
    // one tile of N10E010 per dataset and LOD -10..-2, holding the inputs.
    void expect_built(const Store& store) {
        const std::size_t lods = kFinestLod - kMinLod + 1;
        // The source reaches 0.25 degrees into the 8 geocells around N10E010, so
        // their tiles are written filled with the default value: at fine LODs
        // because they are partly covered, at coarse ones as parents of those
        // (CDB 1.3 Vol 1 §7.1.2.2 Requirement 15).
        EXPECT_EQ(store.list_tiles().size(), 2 * 9 * lods);
        EXPECT_EQ(store.list_tiles({kElevation, kMinLod, std::nullopt}).size(), 9u);
        const auto all = store.list_tiles({std::nullopt, std::nullopt, extent(kCell)});
        ASSERT_EQ(all.size(), 2 * lods);
        for (std::size_t k = 0; k < all.size(); ++k) {
            const bool elevation = k < lods;
            const int lod = kMinLod + int(k % lods);
            EXPECT_EQ(all[k], elevation ? elevation_file({kCell, lod, 0, 0}) : imagery_file({kCell, lod, 0, 0}))
                << relative_path(all[k]);
        }

        const TileAddress finest{kCell, kFinestLod, 0, 0};
        const int n = raster_size(kFinestLod);
        const auto dem = store.read_elevation(finest);
        ASSERT_TRUE(dem);
        const auto img = store.read_imagery(finest);
        ASSERT_TRUE(img);
        ASSERT_EQ(img->channels, 3);
        for (int j : {0, n / 2, n - 1})
            for (int i : {0, n / 2, n - 1}) {
                const LatLon p = grid_element_position(finest, kElevationAlignment, i, j);
                EXPECT_NEAR(dem->elevation[std::size_t(j) * n + i], plane(p.lat, p.lon), 0.05);
                const LatLon q = grid_element_position(finest, kImageryAlignment, i, j);
                const auto want = rgb(q.lat, q.lon);
                for (int c = 0; c < 3; ++c)
                    EXPECT_NEAR(img->pixels[(std::size_t(j) * n + i) * 3 + c], want[c], 1.5);
            }
    }

    // Runs ogccdb-gen with `args`; its standard output goes to out().
    int run(const std::string& args) const {
        std::string cmd = "\"" + std::string(OGCCDB_GEN_EXE) + "\" " + args + " > \"" + out().string() + "\"";
#ifdef _WIN32
        cmd = "\"" + cmd + "\"";  // cmd.exe strips the outer quotes
#endif
        return std::system(cmd.c_str());
    }
    fs::path out() const { return dir_ / "out.txt"; }

    fs::path dir_, root_;
};

}  // namespace

// ogccdb-gen builds a store from the inputs and lists its tiles.
TEST_F(GenTest, BuildAndList) {
    const std::string cdb = "\"" + root_.string() + "\"";
    // Imagery from a folder of scenes, here a single one.
    const fs::path scenes = dir_ / "scenes";
    fs::create_directories(scenes);
    fs::rename(make_rgb(), scenes / "rgb.tif");
    ASSERT_EQ(run("build " + cdb + " --elevation \"" + make_dem().string() + "\" --imagery \"" +
                  scenes.string() + "\" --comment example"),
              0)
        << read_text(out());
    const Store store = Store::open(root_);
    EXPECT_EQ(store.version().comment, "example");
    expect_built(store);

    ASSERT_EQ(run("list " + cdb + " --dataset 4 --lod -2"), 0);
    const std::string listed = read_text(out());
    EXPECT_EQ(std::count(listed.begin(), listed.end(), '\n'), 9);
    EXPECT_NE(listed.find(relative_path(imagery_file({kCell, -2, 0, 0})) + "\n"), std::string::npos) << listed;
    EXPECT_NE(run("list \"" + (dir_ / "missing").string() + "\""), 0);
    EXPECT_NE(run("build " + cdb + " --max-lod x"), 0);
    fs::create_directories(dir_ / "empty");
    EXPECT_NE(run("build " + cdb + " --imagery \"" + (dir_ / "empty").string() + "\""), 0);
}

// Each dataset takes its own LOD range: shared options apply to both, the
// --elevation-* and --imagery-* forms override them for one dataset.
TEST_F(GenTest, OptionsPerDataset) {
    const std::string cdb = "\"" + root_.string() + "\"";
    ASSERT_EQ(run("build " + cdb + " --elevation \"" + make_dem().string() + "\" --imagery \"" +
                  make_rgb().string() + "\" --min-lod -4 --elevation-max-lod -3" +
                  " --imagery-min-lod -2 --imagery-resampling average --extent 10,10,11,11"),
              0)
        << read_text(out());
    EXPECT_NE(read_text(out()).find("Elevation: 2 tiles written (LC04 to LC03)"), std::string::npos)
        << read_text(out());
    EXPECT_NE(read_text(out()).find("Imagery: 1 tiles written (LC02 to LC02)"), std::string::npos)
        << read_text(out());
    EXPECT_NE(read_text(out()).find("warning: Imagery starts at LC02; its tiles need their parents down to LC10"
                                    " (Requirement 15), see `ogccdb-gen check`\n"),
              std::string::npos)
        << read_text(out());
    const Store store = Store::open(root_);
    EXPECT_EQ(store.list_tiles({kElevation, std::nullopt, std::nullopt}).size(), 2u);
    EXPECT_EQ(store.list_tiles({kImagery, std::nullopt, std::nullopt}).size(), 1u);
    EXPECT_NE(run("build " + cdb + " --imagery-resampling sharp"), 0);
}

// Partly covered tiles are written filled with the default value, or left
// out with --no-fill together with the finer tiles under them.
TEST_F(GenTest, FillAndNoFill) {
    const std::string dem = " --elevation \"" + make_dem().string() + "\"";
    const std::size_t lods = kFinestLod - kMinLod + 1;
    ASSERT_EQ(run("build \"" + root_.string() + "\"" + dem), 0) << read_text(out());
    // All tiles of the 8 geocells around N10E010 are filled, except the LOD -10
    // tiles of N09E010, N09E011 and N10E011: their single post, on the
    // north-west corner, lies in the source.
    EXPECT_NE(read_text(out()).find("Elevation: " + std::to_string(9 * lods) + " tiles written (LC10 to LC02), " +
                                    std::to_string(8 * lods - 3) +
                                    " of them partly covered and filled with the default value (LC10 to LC02)\n"),
              std::string::npos)
        << read_text(out());
    // N10E011 at LOD -2: the source reaches 0.25 degrees into it from the
    // west; east of that, the elements hold the default value 0 m.
    const Store filled = Store::open(root_);
    const auto east = filled.read_elevation({Geocell{10, 11}, kFinestLod, 0, 0});
    ASSERT_TRUE(east);
    const int n = raster_size(kFinestLod);
    EXPECT_NEAR(east->elevation[std::size_t(n / 2) * n], plane(10.5, 11.0), 0.05);
    EXPECT_EQ(east->elevation[std::size_t(n / 2) * n + n - 1], 0.0f);

    const fs::path skip = dir_ / "skip";
    ASSERT_EQ(run("build \"" + skip.string() + "\"" + dem + " --no-fill"), 0) << read_text(out());
    const std::string text = read_text(out());
    EXPECT_NE(text.find("Elevation: " + std::to_string(lods + 3) + " tiles written (LC10 to LC02), "), std::string::npos)
        << text;
    EXPECT_NE(text.find(" left out (partly covered, or under a tile left out)\n"), std::string::npos) << text;
    EXPECT_EQ(Store::open(skip).list_tiles().size(), lods + 3);
}

// --elevation-vertical-crs converts the heights of the --elevation inputs after
// it to ellipsoid heights; none, or no option, takes them as they are.
TEST_F(GenTest, ElevationVerticalCrs) {
    const std::string dem = " --elevation \"" + make_dem().string() + "\"";
    const std::string opts = " --min-lod -2 --extent 10,10,11,11";
    EXPECT_NE(run("build \"" + root_.string() + "\"" + dem + " --elevation-vertical-crs EPSG:5773"), 0);
    EXPECT_NE(run("build \"" + root_.string() + "\" --elevation-vertical-crs EPSG:4326" + dem + opts), 0);

    // Geoid undulation from PROJ at the centre of N10E010, or none without its grid.
    OGRSpatialReference geoid, ellipsoid;
    geoid.SetFromUserInput("EPSG:4326+5773");  // EGM96 height
    ellipsoid.importFromEPSG(4979);
    geoid.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    ellipsoid.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    OGRCoordinateTransformationOptions o;
    o.SetOnlyBest(true);
    std::unique_ptr<OGRCoordinateTransformation> ct(OGRCreateCoordinateTransformation(&geoid, &ellipsoid, o));
    double x = 10.5, y = 10.5, z = 0;
    if (!ct || !ct->Transform(1, &x, &y, &z)) GTEST_SKIP() << "PROJ has no EGM96 grid";

    const fs::path shifted = dir_ / "shifted", plain = dir_ / "plain";
    ASSERT_EQ(run("build \"" + shifted.string() + "\" --elevation-vertical-crs EPSG:5773" + dem + opts), 0)
        << read_text(out());
    ASSERT_EQ(run("build \"" + plain.string() + "\" --elevation-vertical-crs EPSG:5773 --elevation-vertical-crs none" +
                  dem + opts),
              0)
        << read_text(out());
    const TileAddress t{kCell, -2, 0, 0};
    const auto a = Store::open(shifted).read_elevation(t);
    const auto b = Store::open(plain).read_elevation(t);
    ASSERT_TRUE(a && b);
    const int n = raster_size(t.lod);
    const std::size_t mid = std::size_t(n / 2) * n + n / 2;
    const LatLon p = grid_element_position(t, kElevationAlignment, n / 2, n / 2);
    EXPECT_NEAR(b->elevation[mid], plane(p.lat, p.lon), 0.05);
    EXPECT_NEAR(a->elevation[mid] - b->elevation[mid], z, 0.5);
    EXPECT_GT(std::abs(z), 1.0);
}

// info counts the tiles per dataset component, LOD and geocell.
TEST_F(GenTest, Info) {
    const std::string cdb = "\"" + root_.string() + "\"";
    ASSERT_EQ(run("build " + cdb + " --elevation \"" + make_dem().string() + "\" --min-lod 0" +
                  " --max-lod 1 --extent 10,10,11,10.5"),
              0)
        << read_text(out());
    ASSERT_EQ(run("info " + cdb), 0);
    const std::string text = read_text(out());
    EXPECT_NE(text.find("CDB 1.3, 3 tiles"), std::string::npos) << text;
    EXPECT_NE(text.find("Elevation (D001 S001 T001)\n"), std::string::npos) << text;
    EXPECT_NE(text.find("  L00  N10E010  1 of 1 tiles\n"), std::string::npos) << text;
    EXPECT_NE(text.find("  L01  N10E010  2 of 4 tiles  partial\n"), std::string::npos) << text;
    ASSERT_EQ(run("info " + cdb + " --lod 1 --dataset 4"), 0);
    EXPECT_NE(read_text(out()).find(", 0 tiles"), std::string::npos) << read_text(out());
}

// check reads every tile and reports bad paths and unreadable tiles.
TEST_F(GenTest, Check) {
    const std::string cdb = "\"" + root_.string() + "\"";
    // LOD -10 to 0 have one tile of N10E010, LOD 1 two in the south half.
    ASSERT_EQ(run("build " + cdb + " --elevation \"" + make_dem().string() + "\" --max-lod 1" +
                  " --extent 10,10,11,10.5"),
              0)
        << read_text(out());
    ASSERT_EQ(run("check " + cdb), 0) << read_text(out());
    EXPECT_EQ(read_text(out()), "13 tiles read, 0 problems\n");

    // A stray file, a file that is not a GeoTIFF, and a GeoTIFF of the wrong size.
    const std::string l0 = relative_path(elevation_file({kCell, 0, 0, 0}));
    const std::string l1 = relative_path(elevation_file({kCell, 1, 0, 0}));
    std::ofstream(root_ / "Tiles" / "notes.txt") << "notes";
    std::ofstream(root_ / l0, std::ios::trunc) << "not a GeoTIFF";
    auto* drv = GetGDALDriverManager()->GetDriverByName("GTiff");
    GDALClose(drv->Create((root_ / l1).string().c_str(), 10, 10, 1, GDT_Float32, nullptr));

    EXPECT_NE(run("check " + cdb), 0);
    const std::string text = read_text(out());
    EXPECT_NE(text.find("Tiles/notes.txt: not a CDB tile path\n"), std::string::npos) << text;
    EXPECT_NE(text.find(l0 + ": "), std::string::npos) << text;
    EXPECT_NE(text.find(l1 + ": "), std::string::npos) << text;
    EXPECT_NE(text.find("11 tiles read, 3 problems\n"), std::string::npos) << text;
    // --lod filters the tiles read; paths that are not tile paths are always reported.
    EXPECT_NE(run("check " + cdb + " --lod 1"), 0);
    EXPECT_EQ(read_text(out()), l1 + ": expected 1024x1024 grid\nTiles/notes.txt: not a CDB tile path\n" +
                                    "1 tiles read, 2 problems\n");

    // Without the LOD 0 tile, both LOD 1 tiles lack their parent (Requirement 15).
    fs::remove(root_ / l0);
    const std::string r1 = relative_path(elevation_file({kCell, 1, 0, 1}));
    EXPECT_NE(run("check " + cdb + " --lod 1"), 0);
    EXPECT_EQ(read_text(out()), l1 + ": expected 1024x1024 grid\nTiles/notes.txt: not a CDB tile path\n" + l1 +
                                    ": parent tile " + l0 + " is missing (Requirement 15)\n" + r1 +
                                    ": parent tile " + l0 + " is missing (Requirement 15)\n" +
                                    "1 tiles read, 4 problems\n");
}

// vectors imports GIS features into vector tiles, with class-level FACC/FSC and
// instance-level WGP, HGT and LNAM; check reads them back.
TEST_F(GenTest, Vectors) {
    const std::string cdb = "\"" + root_.string() + "\"";
    const fs::path src = dir_ / "src" / "features.geojson";
    std::ofstream(src) << R"({"type":"FeatureCollection","features":[
{"type":"Feature","properties":{"kind":"road","width":"12 m","name":"Main road","height":null},
 "geometry":{"type":"LineString","coordinates":[[10.1,10.1],[10.9,10.6]]}},
{"type":"Feature","properties":{"kind":"road","width":null,"name":null,"height":null},
 "geometry":{"type":"LineString","coordinates":[[10.2,10.2],[10.21,10.25]]}},
{"type":"Feature","properties":{"kind":"building","width":null,"name":"School","height":"15"},
 "geometry":{"type":"Polygon","coordinates":[[[10.5,10.5],[10.5005,10.5],[10.5005,10.5004],[10.5,10.5004],[10.5,10.5]]]}},
{"type":"Feature","properties":{"kind":"mast","width":null,"name":null,"height":40},
 "geometry":{"type":"Point","coordinates":[10.55,10.55]}}
]})";
    const std::string s = " --source \"" + src.string() + "\"";
    ASSERT_EQ(run("vectors " + cdb + s + " --where \"kind = 'road'\" --dataset 201 --selector1 2 --facc AP030" +
                  " --size 4 --size-from width --name-from name" + s +
                  " --where \"kind <> 'road'\" --dataset 100 --selector1 1 --facc AL015 --height-from height" +
                  " --name-from name --max-lod 8"),
              0)
        << read_text(out());
    const std::string text = read_text(out());
    // The mast is a point without a size.
    EXPECT_NE(text.find(": 1 features, 1 left out (no size; give --size)\n"), std::string::npos) << text;
    EXPECT_NE(text.find("RoadNetwork (D201 S002 T003, lines): 2 features in "), std::string::npos) << text;
    EXPECT_NE(text.find("GSFeature (D100 S001 T005, polygons): 1 features in 1 tiles (L00 to L00)\n"),
              std::string::npos)
        << text;

    const Store store = Store::open(root_);
    // The building's footprint is about 62 m across: LOD 0 (CDB 1.3 Vol 1 §8.3.6 Table 3-1).
    const VectorComponent buildings{kGSFeature, 1, FeatureKind::polygon};
    const auto b = store.read_vector({kCell, 0, 0, 0}, buildings);
    ASSERT_TRUE(b);
    ASSERT_EQ(b->features.size(), 1u);
    EXPECT_EQ(b->fields.size(), 3u);  // CNAM, HGT, LNAM
    EXPECT_EQ(std::get<std::string>(b->features[0].values[0]), "AL015_000");
    EXPECT_DOUBLE_EQ(std::get<double>(b->features[0].values[1]), 15.0);
    EXPECT_EQ(std::get<std::string>(b->features[0].values[2]), "School");
    ASSERT_EQ(b->classes.size(), 1u);
    EXPECT_EQ(std::get<std::string>(b->classes[0][1]), "AL015");
    EXPECT_EQ(std::get<std::int64_t>(b->classes[0][2]), 0);

    // Roads: the main road takes its width from the column, the track gets --size.
    std::set<double> widths;
    for (const TileFile& f : store.list_tiles({kRoadNetwork, std::nullopt, std::nullopt})) {
        if (f.extension != "shp") continue;
        const auto t = store.read_vector(f.tile, {kRoadNetwork, 2, FeatureKind::lineal});
        ASSERT_TRUE(t);
        for (const VectorFeature& v : t->features) widths.insert(std::get<double>(v.values[1]));
    }
    EXPECT_EQ(widths, (std::set<double>{4.0, 12.0}));

    ASSERT_EQ(run("check " + cdb), 0) << read_text(out());

    EXPECT_NE(run("vectors " + cdb), 0);
    EXPECT_NE(run("vectors " + cdb + " --dataset 100" + s), 0);                            // before --source
    EXPECT_NE(run("vectors " + cdb + s + " --dataset 4 --selector1 1 --facc AL015"), 0);  // not vectors
    EXPECT_NE(run("vectors " + cdb + s + " --dataset 100 --selector1 1"), 0);             // no --facc
    EXPECT_NE(run("vectors " + cdb + s + " --dataset 100 --selector1 1 --facc AL015 --size 0"), 0);
}

// Buildings become 3D models placed by points; trees take models from the GTModel library.
TEST_F(GenTest, VectorModels) {
    const std::string cdb = "\"" + root_.string() + "\"";
    const fs::path src = dir_ / "src" / "models.geojson";
    std::ofstream(src) << R"({"type":"FeatureCollection","features":[
{"type":"Feature","properties":{"kind":"building","height":"15","levels":null,"name":"School"},
 "geometry":{"type":"Polygon","coordinates":[[[10.5,10.5],[10.5005,10.5],[10.5005,10.5004],[10.5,10.5004],[10.5,10.5]]]}},
{"type":"Feature","properties":{"kind":"building","height":null,"levels":"4","name":null},
 "geometry":{"type":"Polygon","coordinates":[[[10.51,10.51],[10.5101,10.51],[10.5101,10.5101],[10.51,10.5101],[10.51,10.51]]]}},
{"type":"Feature","properties":{"kind":"building","height":null,"levels":null,"name":null},
 "geometry":{"type":"Polygon","coordinates":[[[10.52,10.52],[10.52,10.52],[10.52,10.52],[10.52,10.52]]]}},
{"type":"Feature","properties":{"kind":"mast","height":40,"levels":null,"name":null},
 "geometry":{"type":"Point","coordinates":[10.55,10.55]}},
{"type":"Feature","properties":{"kind":"tree","height":7,"levels":null,"name":null},
 "geometry":{"type":"Point","coordinates":[10.6,10.6]}},
{"type":"Feature","properties":{"kind":"tree","height":9,"levels":null,"name":null},
 "geometry":{"type":"Point","coordinates":[10.61,10.6]}},
{"type":"Feature","properties":{"kind":"tree","height":17,"levels":null,"name":null},
 "geometry":{"type":"Point","coordinates":[10.62,10.6]}}
]})";
    const std::string s = " --source \"" + src.string() + "\"";
    const std::string buildings = s + " --where \"kind = 'building'\" --dataset 100 --selector1 1 --facc AL015";
    const std::string trees = s + " --where \"kind = 'tree'\" --dataset 101 --selector1 2 --facc EC030";
    ASSERT_EQ(run("vectors " + cdb + buildings + " --model building --height-from height --levels-from levels" +
                  " --name-from name" + s + " --where \"kind = 'mast'\" --dataset 100 --selector1 1 --facc AT080" +
                  " --size 10 --height-from height" + trees + " --model tree --height-from height --max-lod 8"),
              0)
        << read_text(out());
    const std::string text = read_text(out());
    EXPECT_NE(text.find(": 2 features, 1 left out (footprint not usable)\n"), std::string::npos) << text;
    EXPECT_NE(text.find("GSModelGeometry: 2 models in "), std::string::npos) << text;
    EXPECT_NE(text.find("GSFeature (D100 S001 T001, points): 3 features in "), std::string::npos) << text;

    // The points: MODL, MODT, MLOD and the rest after CNAM, HGT and LNAM.
    const Store store = Store::open(root_);
    std::map<std::string, std::pair<VectorTile, std::size_t>> by_modl;
    std::size_t plain = 0;
    for (int dataset : {kGSFeature, kGTFeature})
        for (const TileFile& f : store.list_tiles({dataset, std::nullopt, std::nullopt})) {
            if (f.extension != "shp") continue;
            const auto t = store.read_vector(f.tile, {dataset, dataset == kGSFeature ? 1 : 2, FeatureKind::point});
            ASSERT_TRUE(t);
            for (std::size_t i = 0; i < t->features.size(); ++i) {
                const auto modl = attribute(*t, i, "MODL");
                const auto* m = modl ? std::get_if<std::string>(&*modl) : nullptr;
                if (m && !m->empty()) by_modl.emplace(*m + "@" + std::to_string(f.tile.lod), std::make_pair(*t, i));
                else ++plain;
            }
        }
    EXPECT_EQ(plain, 1u);  // the mast
    // School: 15 m, 62 x 44 m (LOD 0); the 4-level house: 12 m, 11 x 11 m.
    std::map<std::string, double> heights;
    for (const auto& [key, ti] : by_modl) {
        const auto& [t, i] = ti;
        const std::string modl = std::get<std::string>(*attribute(t, i, "MODL"));
        const std::string modt = std::get<std::string>(*attribute(t, i, "MODT"));
        const std::int64_t mlod = std::get<std::int64_t>(*attribute(t, i, "MLOD"));
        EXPECT_LE(mlod, t.tile.lod) << key;
        EXPECT_GT(std::get<double>(*attribute(t, i, "BSR")), 0.0) << key;
        EXPECT_DOUBLE_EQ(std::get<double>(*attribute(t, i, "AO1")), 0.0) << key;
        heights[modl] = std::get<double>(*attribute(t, i, "HGT"));
        if (modt == "S") {
            const Position& at = t.features[i].points[0];
            const auto models = read_gsmodel_tile(root_, *tile_from_latlon(at.lat, at.lon, int(mlod)));
            EXPECT_TRUE(std::any_of(models.begin(), models.end(), [&](const GSModel& m) { return m.id.modl == modl; }))
                << key;
        } else {
            EXPECT_EQ(modt, "T");
            EXPECT_TRUE(find_gtmodel(root_, {"EC030", 0, modl})) << key;
        }
    }
    EXPECT_EQ(heights, (std::map<std::string, double>{
                           {"Building000001", 15.0}, {"Building000002", 12.0}, {"Tree08", 8.0}, {"Tree16", 16.0}}));
    EXPECT_FALSE(find_gtmodel(root_, {"EC030", 0, "Tree04"}));

    ASSERT_EQ(run("check " + cdb), 0) << read_text(out());
    // A point naming a model that is not there.
    fs::remove_all(root_ / "GTModel");
    EXPECT_NE(run("check " + cdb), 0);
    EXPECT_NE(read_text(out()).find("model Tree08 is not in the GTModel library"), std::string::npos)
        << read_text(out());

    EXPECT_NE(run("vectors " + cdb + buildings + " --model house"), 0);
    EXPECT_NE(run("vectors " + cdb + s + " --dataset 101 --selector1 2 --facc AL015 --model building"), 0);
    EXPECT_NE(run("vectors " + cdb + trees + " --model tree --size 5"), 0);
    EXPECT_NE(run("vectors " + cdb + trees + " --levels-from levels"), 0);  // needs --model
    EXPECT_NE(run("vectors " + cdb + s + " --dataset 101 --selector1 2 --facc AL013 --model tree"), 0);
}
