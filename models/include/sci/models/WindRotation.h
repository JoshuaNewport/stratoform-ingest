#pragma once

// Grid-relative to earth-relative wind for Lambert conformal grids.
//
// HRRR and RRFS publish U/V relative to their grid axes (GRIB2
// resolutionAndComponentFlags bit 5, ecCodes key uvRelativeToGrid). On a
// Lambert conformal grid the grid's +y axis points to true north only along
// the central meridian LoV; elsewhere it is turned by n * (lon - LoV), where
// n is the cone constant. Without rotating, a wind direction near either
// coast of CONUS is off by 10-20 degrees.

#include <cmath>

namespace sci::models {

// Cone constant of a Lambert conformal projection with standard parallels
// latin1/latin2 (degrees). Tangent cone when they are equal.
inline double lambertConeConstant(double latin1Deg, double latin2Deg) {
    const double d2r = M_PI / 180.0;
    const double p1 = latin1Deg * d2r, p2 = latin2Deg * d2r;
    if (std::abs(p1 - p2) < 1e-9) return std::sin(p1);
    return std::log(std::cos(p1) / std::cos(p2)) /
           std::log(std::tan(M_PI / 4 + p2 / 2) / std::tan(M_PI / 4 + p1 / 2));
}

// Angle (radians) between the grid's +y axis and true north at longitude
// lonDeg, positive east of LoV.
inline double lambertRotationAngle(double coneConstant, double lonDeg, double lovDeg) {
    double dl = lonDeg - lovDeg;
    while (dl > 180) dl -= 360;
    while (dl < -180) dl += 360;
    return coneConstant * dl * M_PI / 180.0;
}

// Rotates grid-relative (u, v) to earth-relative (east, north) in place,
// given sin/cos of lambertRotationAngle at the point.
inline void gridToEarthWind(double sinA, double cosA, double& u, double& v) {
    const double ue = cosA * u + sinA * v;
    const double ve = -sinA * u + cosA * v;
    u = ue;
    v = ve;
}

}  // namespace sci::models
