/**
 * test_latlon_wrap.cpp - column lookup on global lat/lon grids across the
 * prime meridian (LatLonWrap.h). The GEFS 0.5 deg grid starts at 0 E with
 * 720 columns; output longitude -0.25 lies between column 719 (359.5 E)
 * and column 0.
 */

#include "sci/models/LatLonWrap.h"

#include <cassert>
#include <cmath>
#include <iostream>

using namespace sci::models;

namespace {
bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }
}

int main() {
    assert(wrapsGlobally(720, 0.5));
    assert(wrapsGlobally(1440, 0.25));
    assert(!wrapsGlobally(641, 0.25));   // a regional grid
    assert(!wrapsGlobally(1, 360.0));

    // GEFS 0.5 deg, first column at 0 E.
    assert(near(latLonColumn(-0.25, 0.0, 0.5, 720), 719.5));
    assert(near(latLonColumn(-0.5, 0.0, 0.5, 720), 719.0));
    assert(near(latLonColumn(0.0, 0.0, 0.5, 720), 0.0));
    assert(near(latLonColumn(-180.0, 0.0, 0.5, 720), 360.0));
    assert(near(latLonColumn(180.0, 0.0, 0.5, 720), 360.0));
    assert(near(latLonColumn(-97.25, 0.0, 0.5, 720), 525.5));
    // GFS 0.25 deg: output points fall on source columns.
    assert(near(latLonColumn(-0.25, 0.0, 0.25, 1440), 1439.0));

    // A regional grid (180 W .. 20 W at 0.25): no neighbour past its east edge.
    assert(near(latLonColumn(-20.0, -180.0, 0.25, 641), 640.0));
    assert(latLonColumn(-19.9, -180.0, 0.25, 641) < 0);
    assert(latLonColumn(10.0, -180.0, 0.25, 641) < 0);

    // Neighbours.
    assert(nextColumn(719, 720, true) == 0);
    assert(nextColumn(719, 720, false) == 719);
    assert(nextColumn(10, 720, true) == 11);
    assert(nearestColumn(719.6, 720, true) == 0);
    assert(nearestColumn(719.6, 720, false) == 719);
    assert(nearestColumn(719.4, 720, true) == 719);

    std::cout << "lat/lon wrap: ok" << std::endl;
    return 0;
}
