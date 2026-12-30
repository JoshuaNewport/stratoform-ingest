#pragma once
/**
 * Projection.h - forward map projections of the model source grids other than
 * Lambert conformal (WindRotation.h) and regular lat/lon (LatLonWrap.h), and
 * the row order of boustrophedon grids.
 *
 *   polar stereographic   HRRR and RRFS Alaska, NBM Alaska
 *   Mercator              NBM Hawaii and Puerto Rico
 *   rotated lat/lon       HRDPS, RDPS
 *
 * Angles are degrees, distances metres on a sphere. Only differences of x and
 * y matter to the callers, so no false origin is applied.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace sci::models {

inline double wrap180(double deg) {
    deg = std::fmod(deg + 180.0, 360.0);
    if (deg < 0) deg += 360.0;
    return deg - 180.0;
}

// North polar stereographic, true at latitude `lad`; `lov` points down the y axis.
inline void polarStereographicForward(double lat, double lon, double lad, double lov, double radius,
                                      double& x, double& y) {
    const double d2r = M_PI / 180.0;
    const double rho = radius * (1.0 + std::sin(lad * d2r)) * std::tan(M_PI / 4 - lat * d2r / 2);
    const double dl = wrap180(lon - lov) * d2r;
    x = rho * std::sin(dl);
    y = -rho * std::cos(dl);
}

// Mercator, true at latitude `lad`; x is measured east from `lon0`.
inline void mercatorForward(double lat, double lon, double lad, double lon0, double radius,
                            double& x, double& y) {
    const double d2r = M_PI / 180.0;
    const double k = radius * std::cos(lad * d2r);
    x = k * wrap180(lon - lon0) * d2r;
    y = k * std::log(std::tan(M_PI / 4 + lat * d2r / 2));
}

// Geographic to rotated latitude/longitude, given the rotated grid's southern
// pole and angle of rotation (GRIB2 template 3.1).
inline void rotatedForward(double lat, double lon, double southPoleLat, double southPoleLon, double angle,
                           double& rlat, double& rlon) {
    const double d2r = M_PI / 180.0;
    const double t = (90.0 + southPoleLat) * d2r;
    const double p = lat * d2r, l = (lon - southPoleLon) * d2r;
    const double x = std::cos(p) * std::cos(l), y = std::cos(p) * std::sin(l), z = std::sin(p);
    const double xr = std::cos(t) * x + std::sin(t) * z;
    const double zr = -std::sin(t) * x + std::cos(t) * z;
    rlat = std::asin(std::clamp(zr, -1.0, 1.0)) / d2r;
    rlon = wrap180(std::atan2(y, xr) / d2r - angle);
}

// GRIB2 scanning-mode bit 5 (value 16): every other row runs the opposite way,
// as all NBM grids do. Turns such data into rows that all run the same way.
constexpr long kAlternateRows = 16;
template <typename T>
void straightenRows(std::vector<T>& values, long nx, long ny) {
    if (nx <= 0 || values.size() < static_cast<size_t>(nx) * static_cast<size_t>(ny)) return;
    for (long j = 1; j < ny; j += 2)
        std::reverse(values.begin() + j * nx, values.begin() + (j + 1) * nx);
}

}  // namespace sci::models
