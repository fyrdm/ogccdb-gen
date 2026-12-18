#pragma once

// 3D models made by the `vectors` command: buildings raised from their
// footprints (geospecific models in per-tile archives) and trees from a few
// geotypical models in the GTModel library. Point features place them
// (CDB 1.3 Vol 1 §10.7.1.1.1 Requirement 108).

#include <array>
#include <cstddef>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "ogccdb/cdb13/model_archive.hpp"
#include "ogccdb/cdb13/model_gen.hpp"
#include "ogccdb/cdb13/model_path.hpp"
#include "ogccdb/cdb13/model_store.hpp"
#include "ogccdb/cdb13/tile.hpp"
#include "ogccdb/cdb13/vector.hpp"

namespace ogccdb_gen {

/// Metres east and north of a point on the WGS-84 ellipsoid, for sizes up to
/// a few kilometres (local tangent plane; the error at 1 km is a few cm).
class LocalFrame {
public:
    LocalFrame(double lat0, double lon0);
    std::array<double, 2> to_metres(const ogccdb::cdb13::Position& p) const;
    ogccdb::cdb13::Position to_position(double east, double north) const;

private:
    double lat0_, lon0_, per_deg_lat_, per_deg_lon_;
};

/// Bounding Sphere Radius of a model: the radius of the hemisphere centred at
/// the origin that holds the part of the model above its XY plane (CDB 1.3
/// Vol 1 §10.7.1.3, "Bounding Sphere Radius (BSR)").
double bounding_sphere_radius(const ogccdb::openflight::Model& m);

/// A Significant Size that lod_for_significant_size() maps to exactly `lod`.
double significant_size_for_lod(int lod);

/// The tree height class of a tree `metres` high: 4, 8, ... 40 m.
int tree_height_class(double metres);

/// Geospecific models collected before they are written, so that each tile
/// archive stays under 32 MB (CDB 1.3 Vol 1 §10.8.1.1).
class GsModelPacker {
public:
    /// Adds a model whose origin lies at (lat, lon); returns its index.
    std::size_t add(double lat, double lon, ogccdb::cdb13::GSModel model, double significant_size);

    /// Gives each model its LOD: that of its Significant Size, at most
    /// `max_lod`, or finer where a tile would hold more than `limit` bytes.
    /// Throws std::runtime_error if a tile is still too full at `max_lod`.
    void pack(int max_lod, std::size_t limit = ogccdb::cdb13::kMaxModelArchiveBytes);

    std::size_t size() const { return entries_.size(); }
    int lod(std::size_t i) const { return entries_[i].lod; }
    /// The tiles that pack() filled, coarsest LOD first.
    std::vector<ogccdb::cdb13::TileAddress> tiles() const;

    /// Writes one geometry and one descriptor archive per tile (model_store.hpp).
    void write(const std::filesystem::path& root) const;

private:
    struct Entry {
        double lat, lon;
        ogccdb::cdb13::GSModel model;
        std::size_t bytes;
        int lod;
    };
    std::map<std::array<int, 5>, std::vector<std::size_t>> by_tile() const;
    std::vector<Entry> entries_;
};

}  // namespace ogccdb_gen
