#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "models.hpp"
#include "ogccdb/cdb13/vector_tiling.hpp"

using namespace ogccdb::cdb13;
using namespace ogccdb_gen;

TEST(Models, LocalFrame) {
    const LocalFrame f(39.9, 32.8);
    // A degree of latitude at 39.9 N is 111.03 km, of longitude 85.52 km
    // (series for the WGS-84 ellipsoid).
    const auto north = f.to_metres(Position{32.8, 40.0, 0});
    EXPECT_NEAR(north[0], 0.0, 1e-9);
    EXPECT_NEAR(north[1] * 10, 111030, 30);
    const auto east = f.to_metres(Position{32.9, 39.9, 0});
    EXPECT_NEAR(east[0] * 10, 85518, 30);
    const Position back = f.to_position(123.4, -56.7);
    const auto m = f.to_metres(back);
    EXPECT_NEAR(m[0], 123.4, 1e-6);
    EXPECT_NEAR(m[1], -56.7, 1e-6);
}

TEST(Models, BoundingSphereAndSizes) {
    const GeneratedModel tree = simple_tree("Tree08", 8.0, 4.0);
    EXPECT_NEAR(bounding_sphere_radius(tree.model), 8.0, 1e-6);  // the crown top
    for (int lod : {-3, 0, 5, 12}) EXPECT_EQ(lod_for_significant_size(significant_size_for_lod(lod)), lod);
    EXPECT_EQ(tree_height_class(1.0), 4);
    EXPECT_EQ(tree_height_class(9.9), 8);
    EXPECT_EQ(tree_height_class(10.1), 12);
    EXPECT_EQ(tree_height_class(90.0), 40);
}

// A tile whose models would not fit sends them one LOD finer.
TEST(Models, PackerMovesFullTilesFiner) {
    GsModelPacker gs;
    std::size_t one = 0;
    const double ss = significant_size_for_lod(2);
    for (int i = 0; i < 4; ++i) {
        const std::string modl = "Box" + std::to_string(i);
        GeneratedModel m = extruded_building(modl, {{0, 0}, {20, 0}, {20, 10}, {0, 10}}, 6.0);
        one = std::max(one, ogccdb::openflight::openflight_bytes(m.model).size());
        gs.add(10.1 + 0.05 * (i / 2), 10.1 + 0.05 * (i % 2), GSModel{{"AL015", 0, modl}, std::move(m.model)}, ss);
    }
    gs.pack(12);
    for (std::size_t i = 0; i < gs.size(); ++i) EXPECT_EQ(gs.lod(i), 2);
    EXPECT_EQ(gs.tiles().size(), 1u);  // all in the south-west quarter tile at LOD 2

    GsModelPacker small = gs;
    small.pack(12, one + 256);  // room for one model per tile: L03 splits them
    for (std::size_t i = 0; i < small.size(); ++i) EXPECT_EQ(small.lod(i), 3);
    EXPECT_EQ(small.tiles().size(), 4u);

    GsModelPacker capped = gs;
    EXPECT_THROW(capped.pack(2, one + 256), std::runtime_error);
}
