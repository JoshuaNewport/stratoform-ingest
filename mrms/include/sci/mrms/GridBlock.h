#pragma once
/**
 * GridBlock.h - reading a block of native MRMS cells for one output cell.
 *
 * The MRMS products are 0.01 degree; the published frames are 0.02 degree,
 * so each output cell covers a 2x2 block of native cells. Reflectivity takes
 * the block maximum (as the analysis products do), so a 1-2 km core is not
 * dropped when it misses the one sampled pixel. The precipitation-type gate
 * reads the reflectivity grid through that grid's own geometry, so a
 * PrecipFlag grid on a different domain or spacing is not indexed with the
 * wrong row/column.
 */

#include <cmath>

namespace sci::mrms {

// A regular lat/lon grid whose first point is its north-west corner (rows run
// south, columns east), longitudes in the GRIB's own 0..360 space.
struct BlockGeom {
    long ni = 0;
    long nj = 0;
    double latFirst = 0.0;
    double lonFirst = 0.0;
    double di = 0.0;
    double dj = 0.0;
};

inline bool sameGeometry(const BlockGeom& a, const BlockGeom& b) {
    constexpr double eps = 1e-6;
    return a.ni == b.ni && a.nj == b.nj && std::fabs(a.latFirst - b.latFirst) < eps &&
           std::fabs(a.lonFirst - b.lonFirst) < eps && std::fabs(a.di - b.di) < eps &&
           std::fabs(a.dj - b.dj) < eps;
}

// Native cells per side of an output cell of stepDeg.
inline long cellsPerOutput(double stepDeg, double di) {
    if (di <= 0.0) return 1;
    const long n = std::lround(stepDeg / di);
    return n < 1 ? 1 : n;
}

// The largest value passing `valid` in the cells x cells block whose
// north-west cell is the one nearest (lat, lon). False when the block is
// outside the grid or holds no valid value.
template <class Values, class Valid>
bool blockMax(const Values& values, const BlockGeom& g, double lat, double lon, long cells,
              Valid valid, double& out) {
    if (g.di <= 0.0 || g.dj <= 0.0) return false;
    const long row0 = std::lround((g.latFirst - lat) / g.dj);
    const long col0 = std::lround((lon - g.lonFirst) / g.di);
    bool any = false;
    for (long r = row0; r < row0 + cells; ++r) {
        if (r < 0 || r >= g.nj) continue;
        for (long c = col0; c < col0 + cells; ++c) {
            if (c < 0 || c >= g.ni) continue;
            const double v = values[static_cast<size_t>(r) * static_cast<size_t>(g.ni) +
                                    static_cast<size_t>(c)];
            if (!valid(v)) continue;
            if (!any || v > out) out = v;
            any = true;
        }
    }
    return any;
}

}  // namespace sci::mrms
