#pragma once
/**
 * LatLonWrap.h - column lookup on regular lat/lon source grids, with the
 * wrap at the antimeridian / prime meridian for global grids.
 *
 * A global grid of nx columns, di degrees apart (nx * di == 360), has its
 * last column next to its first: an output longitude between them (e.g.
 * -0.25 on the 0.5 deg GEFS grid that starts at 0 E) lies at a fractional
 * column in [nx-1, nx) and interpolates between column nx-1 and column 0.
 * A regional grid has no such neighbour, so those longitudes are outside it.
 */

#include <cmath>

namespace sci::models {

// Whether nx columns of di degrees go all the way round.
inline bool wrapsGlobally(long nx, double di) {
    return nx > 1 && di > 0 && std::fabs(nx * di - 360.0) < di * 0.5;
}

// Fractional source column of longitude lon (degrees, any range) on a grid
// whose first column is at lon1, or a negative value when outside the grid.
inline double latLonColumn(double lon, double lon1, double di, long nx) {
    double dl = std::fmod(lon - lon1, 360.0);
    if (dl < 0) dl += 360.0;
    if (dl >= 360.0) dl -= 360.0;
    const double i = dl / di;
    if (i <= nx - 1) return i;
    return wrapsGlobally(nx, di) && i < nx ? i : -1.0;
}

// The column east of i0 (wrapping on a global grid, else clamped).
inline long nextColumn(long i0, long nx, bool wrap) {
    if (wrap) return (i0 + 1) % nx;
    return i0 + 1 < nx ? i0 + 1 : nx - 1;
}

// The nearest column to a fractional column fi.
inline long nearestColumn(double fi, long nx, bool wrap) {
    const long i = std::lround(fi);
    if (wrap) return i % nx;
    return i < nx ? i : nx - 1;
}

}  // namespace sci::models
