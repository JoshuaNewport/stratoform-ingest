/**
 * test_wind_rotation.cpp - grid-relative to earth-relative wind on Lambert grids
 *
 * Builds the grid-relative components of known earth-relative winds by
 * projecting a short step east and north through the HRRR Lambert projection
 * (finite differences, independent of the closed-form rotation angle), then
 * checks that gridToEarthWind turns them back into east/north.
 */

#include "sci/models/WindRotation.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <iostream>

using namespace sci::models;

namespace {

// HRRR CONUS: tangent cone at 38.5 N, LoV 262.5 E (-97.5).
constexpr double kLatin = 38.5;
constexpr double kLov = -97.5;

void forward(double latDeg, double lonDeg, double& x, double& y) {
    const double d2r = M_PI / 180.0;
    const double n = lambertConeConstant(kLatin, kLatin);
    const double p1 = kLatin * d2r;
    const double F = std::cos(p1) * std::pow(std::tan(M_PI / 4 + p1 / 2), n) / n;
    const double rho = 6371229.0 * F / std::pow(std::tan(M_PI / 4 + latDeg * d2r / 2), n);
    const double theta = n * (lonDeg - kLov) * d2r;
    x = rho * std::sin(theta);
    y = -rho * std::cos(theta);
}

// Unit vector, in grid x/y, of the earth direction (dLat, dLon) at a point.
void gridUnit(double lat, double lon, double dLat, double dLon, double& gx, double& gy) {
    double x0, y0, x1, y1;
    forward(lat, lon, x0, y0);
    forward(lat + dLat, lon + dLon, x1, y1);
    const double len = std::hypot(x1 - x0, y1 - y0);
    gx = (x1 - x0) / len;
    gy = (y1 - y0) / len;
}

// Meteorological "from" direction of earth-relative (u, v).
double fromDirection(double u, double v) {
    double deg = std::atan2(-u, -v) * 180.0 / M_PI;
    return deg < 0 ? deg + 360.0 : deg;
}

}  // namespace

int main() {
    const double n = lambertConeConstant(kLatin, kLatin);
    assert(std::abs(n - std::sin(kLatin * M_PI / 180.0)) < 1e-12);

    // On the central meridian the grid is aligned with north: no rotation.
    assert(std::abs(lambertRotationAngle(n, kLov, kLov)) < 1e-12);
    // LoV given as 0..360 east and lon west-negative give the same angle.
    assert(std::abs(lambertRotationAngle(n, -75.0, kLov) - lambertRotationAngle(n, -75.0, kLov + 360.0)) < 1e-12);

    const double points[][2] = {{40.7, -74.0}, {47.6, -122.3}, {25.8, -80.2}, {32.7, -117.2},
                                {38.5, -97.5}, {45.0, -68.0}, {30.0, -125.0}, {48.5, -95.0}};
    for (const auto& pt : points) {
        const double lat = pt[0], lon = pt[1];
        const double a = lambertRotationAngle(n, lon, kLov);
        const double s = std::sin(a), c = std::cos(a);
        const double step = 1e-4;  // degrees

        // A 10 m/s wind blowing toward true north (a south wind).
        double gx, gy;
        gridUnit(lat, lon, step, 0.0, gx, gy);
        double u = 10 * gx, v = 10 * gy;
        gridToEarthWind(s, c, u, v);
        assert(std::abs(u) < 1e-3 && std::abs(v - 10) < 1e-3);
        assert(std::abs(fromDirection(u, v) - 180.0) < 0.01);

        // A 10 m/s wind blowing toward true east (a west wind).
        gridUnit(lat, lon, 0.0, step, gx, gy);
        u = 10 * gx;
        v = 10 * gy;
        gridToEarthWind(s, c, u, v);
        assert(std::abs(u - 10) < 1e-3 && std::abs(v) < 1e-3);
        assert(std::abs(fromDirection(u, v) - 270.0) < 0.01);
    }

    // The size of the error the rotation removes: about 14 degrees at New York.
    const double nyc = lambertRotationAngle(n, -74.0, kLov) * 180.0 / M_PI;
    assert(nyc > 13.0 && nyc < 16.0);

    std::cout << "Wind rotation tests passed" << std::endl;
    return 0;
}
