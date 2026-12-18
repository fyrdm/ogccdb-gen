#include "models.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "ogccdb/cdb13/lod.hpp"
#include "ogccdb/cdb13/vector_tiling.hpp"
#include "ogccdb/openflight/openflight.hpp"

using namespace ogccdb::cdb13;

namespace ogccdb_gen {

namespace {
constexpr double kPi = 3.14159265358979323846;
}

LocalFrame::LocalFrame(double lat0, double lon0) : lat0_(lat0), lon0_(lon0) {
    // WGS-84 radii of curvature at lat0: meridian (north) and prime vertical (east).
    const double a = 6378137.0, f = 1.0 / 298.257223563, e2 = f * (2.0 - f);
    const double s = std::sin(lat0 * kPi / 180.0);
    const double w = std::sqrt(1.0 - e2 * s * s);
    per_deg_lat_ = a * (1.0 - e2) / (w * w * w) * kPi / 180.0;
    per_deg_lon_ = a / w * std::cos(lat0 * kPi / 180.0) * kPi / 180.0;
}

std::array<double, 2> LocalFrame::to_metres(const Position& p) const {
    return {(p.lon - lon0_) * per_deg_lon_, (p.lat - lat0_) * per_deg_lat_};
}

Position LocalFrame::to_position(double east, double north) const {
    Position p;
    p.lon = lon0_ + east / per_deg_lon_;
    p.lat = lat0_ + north / per_deg_lat_;
    return p;
}

double bounding_sphere_radius(const ogccdb::openflight::Model& m) {
    double r = 0;
    for (const auto& v : m.vertices)
        if (v.z >= 0) r = std::max(r, std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z));
    return r;
}

double significant_size_for_lod(int lod) {
    // Between the lower bounds of `lod` and of the LOD above, which is twice
    // as large (CDB 1.3 Vol 1 §8.3.6 Table 3-1).
    return 1.5 * significant_size_lower_bound(lod);
}

int tree_height_class(double metres) {
    const int c = int(std::lround(metres / 4.0)) * 4;
    return std::clamp(c, 4, 40);
}

std::size_t GsModelPacker::add(double lat, double lon, GSModel model, double significant_size) {
    const std::size_t bytes = ogccdb::openflight::openflight_bytes(model.model).size();
    entries_.push_back({lat, lon, std::move(model), bytes, lod_for_significant_size(significant_size)});
    return entries_.size() - 1;
}

std::map<std::array<int, 5>, std::vector<std::size_t>> GsModelPacker::by_tile() const {
    std::map<std::array<int, 5>, std::vector<std::size_t>> out;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        const Entry& e = entries_[i];
        const auto t = tile_from_latlon(e.lat, e.lon, e.lod);
        if (!t) throw std::runtime_error("model position outside the world");
        out[{t->geocell.lat, t->geocell.lon, t->lod, t->u, t->r}].push_back(i);
    }
    return out;
}

void GsModelPacker::pack(int max_lod, std::size_t limit) {
    for (Entry& e : entries_) e.lod = std::min(e.lod, max_lod);
    // Uncompressed sizes plus room for the archive's own records: the archive
    // is smaller, as its members are compressed.
    constexpr std::size_t kPerMember = 256;
    for (bool moved = true; moved;) {
        moved = false;
        for (const auto& [key, members] : by_tile()) {
            std::size_t bytes = 0;
            for (std::size_t i : members) bytes += entries_[i].bytes + kPerMember;
            if (bytes <= limit) continue;
            if (key[2] >= max_lod)
                throw std::runtime_error("models of one tile at " + lod_name(key[2]) +
                                         " need more than " +
                                         std::to_string(limit >> 20) + " MB; raise --max-lod");
            for (std::size_t i : members) ++entries_[i].lod;
            moved = true;
        }
    }
}

std::vector<TileAddress> GsModelPacker::tiles() const {
    std::vector<TileAddress> out;
    for (const auto& [key, members] : by_tile()) out.push_back({{key[0], key[1]}, key[2], key[3], key[4]});
    std::stable_sort(out.begin(), out.end(), [](const TileAddress& a, const TileAddress& b) { return a.lod < b.lod; });
    return out;
}

void GsModelPacker::write(const std::filesystem::path& root) const {
    for (const auto& [key, members] : by_tile()) {
        std::vector<GSModel> models;
        models.reserve(members.size());
        for (std::size_t i : members) models.push_back(entries_[i].model);
        write_gsmodel_tile(root, {{key[0], key[1]}, key[2], key[3], key[4]}, models);
    }
}

}  // namespace ogccdb_gen
