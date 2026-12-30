/**
 * test_projection.cpp - the model grids' forward projections (Projection.h),
 * against points of real files as wgrib2 and ecCodes place them, and the row
 * order of the NBM grids.
 */

#include "sci/models/Projection.h"

#include <cassert>
#include <cmath>
#include <iostream>

using namespace sci::models;

namespace {
bool near(double a, double b, double eps) { return std::fabs(a - b) < eps; }
}

int main() {
    assert(near(wrap180(190.0), -170.0, 1e-9));
    assert(near(wrap180(-190.0), 170.0, 1e-9));
    assert(near(wrap180(345.179), -14.821, 1e-9));

    // NBM Alaska: 2976.56 m polar stereographic, true at 60 N, 210 E down.
    // Points 0 and 1 of the first row.
    {
        double x0, y0, x1, y1;
        polarStereographicForward(40.530, 181.429, 60.0, 210.0, 6371200.0, x0, y0);
        polarStereographicForward(40.541, 181.456, 60.0, 210.0, 6371200.0, x1, y1);
        // The points are printed to 0.001 deg, about 100 m.
        assert(near(x1 - x0, 2976.56, 150.0));
        assert(near(y1 - y0, 0.0, 150.0));
        // North along the central meridian is up.
        polarStereographicForward(60.0, 210.0, 60.0, 210.0, 6371200.0, x0, y0);
        polarStereographicForward(61.0, -150.0, 60.0, 210.0, 6371200.0, x1, y1);
        assert(near(x1, 0.0, 1e-3) && y1 > y0);
        // True scale at 60 N: one degree is close to its length on the sphere.
        assert(near(y1 - y0, 6371200.0 * M_PI / 180.0, 600.0));
    }

    // NBM Hawaii: 2500 m Mercator, true at 20 N.
    {
        double x0, y0, x1, y1, x2, y2;
        mercatorForward(14.351, 195.030, 20.0, 195.030, 6371200.0, x0, y0);
        mercatorForward(14.351, -164.946, 20.0, 195.030, 6371200.0, x1, y1);
        mercatorForward(14.375, 195.030, 20.0, 195.030, 6371200.0, x2, y2);
        assert(near(x0, 0.0, 1e-6));
        assert(near(x1 - x0, 2500.0, 120.0) && near(y1, y0, 1e-6));
        assert(near(y2 - y0, 2500.0, 200.0));
    }

    // HRDPS: rotated lat/lon. Its first point is 12.3025 S, 14.821 W rotated.
    {
        double rlat, rlon;
        rotatedForward(39.626, -133.630, -36.0885, 245.305, 0.0, rlat, rlon);
        assert(near(rlat, -12.3025, 0.002));
        assert(near(rlon, -14.821, 0.002));
        // The rotated origin is 90 degrees north of the southern pole.
        rotatedForward(90.0 - 36.0885, 245.305, -36.0885, 245.305, 0.0, rlat, rlon);
        assert(near(rlat, 0.0, 1e-6) && near(rlon, 0.0, 1e-6));
        // An unrotated pole changes nothing.
        rotatedForward(41.0, -96.0, -90.0, 0.0, 0.0, rlat, rlon);
        assert(near(rlat, 41.0, 1e-9) && near(rlon, -96.0, 1e-9));
    }

    // Alternate rows run the other way.
    {
        std::vector<int> v{1, 2, 3, 6, 5, 4, 7, 8, 9};
        straightenRows(v, 3, 3);
        assert((v == std::vector<int>{1, 2, 3, 4, 5, 6, 7, 8, 9}));
        std::vector<int> tooShort{1, 2, 3, 4};
        straightenRows(tooShort, 3, 2);   // left alone
        assert((tooShort == std::vector<int>{1, 2, 3, 4}));
    }

    std::cout << "projection: all tests passed\n";
    return 0;
}
