#pragma once

// Option parsing shared by the ogccdb-gen commands.

#include <locale>
#include <sstream>
#include <stdexcept>
#include <string>

#include "ogccdb/cdb13/geocell.hpp"

namespace ogccdb_gen {

using ogccdb::cdb13::GeoExtent;

// A bad command line: main() prints the message and the usage.
struct UsageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

inline int to_int(const std::string& flag, const std::string& v) {
    std::size_t end = 0;
    int n = 0;
    try {
        n = std::stoi(v, &end);
    } catch (const std::exception&) {
        end = 0;
    }
    if (end == 0 || end != v.size()) throw UsageError(flag + " needs an integer, got '" + v + "'");
    return n;
}

inline GeoExtent to_extent(const std::string& v) {
    double w = 0, s = 0, e = 0, n = 0;
    char c1 = 0, c2 = 0, c3 = 0, rest = 0;
    std::istringstream in(v);
    in.imbue(std::locale::classic());
    if (!(in >> w >> c1 >> s >> c2 >> e >> c3 >> n) || c1 != ',' || c2 != ',' || c3 != ',' ||
        in >> rest || !(w < e && s < n))
        throw UsageError("--extent needs W,S,E,N in degrees with W < E and S < N, got '" + v + "'");
    return GeoExtent{s, w, n, e};
}

// Reads a number of degrees or metres.
inline double to_double(const std::string& flag, const std::string& v) {
    std::istringstream in(v);
    in.imbue(std::locale::classic());
    double d = 0;
    char rest = 0;
    if (!(in >> d) || in >> rest) throw UsageError(flag + " needs a number, got '" + v + "'");
    return d;
}

}  // namespace ogccdb_gen
