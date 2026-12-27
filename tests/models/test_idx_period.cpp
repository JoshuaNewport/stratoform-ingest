/**
 * test_idx_period.cpp - which .idx message is a 6-hour (GFS/GEFS) or hourly
 * (HRRR/RRFS) statistical field at a forecast hour (IdxPeriod.h).
 */

#include "sci/models/IdxPeriod.h"

#include <cassert>
#include <iostream>

using namespace sci::models;

int main() {
    // GFS: 3-hourly files, 6-hour buckets.
    assert(!periodFieldAt(0, 6));
    assert(!periodFieldAt(3, 6));
    assert(periodFieldAt(6, 6));
    assert(!periodFieldAt(9, 6));
    assert(periodFieldAt(12, 6));
    // HRRR: every hour.
    assert(periodFieldAt(1, 1) && periodFieldAt(7, 1) && !periodFieldAt(0, 1));

    // Lines from a real GFS 18z inventory.
    assert(matchesPeriod("0-6 hour max fcst", 6, 6, "max"));
    assert(matchesPeriod("6-12 hour min fcst", 12, 6, "min"));
    assert(matchesPeriod("6-12 hour ave fcst", 12, 6, "ave"));
    assert(!matchesPeriod("6-9 hour max fcst", 9, 6, "max"));     // 3-hour extreme
    assert(!matchesPeriod("0-3 hour max fcst", 3, 6, "max"));
    assert(!matchesPeriod("0-12 hour max fcst", 12, 6, "max"));   // wrong period
    assert(!matchesPeriod("6-12 hour max fcst", 12, 6, "min"));   // wrong kind
    assert(!matchesPeriod("12 hour fcst", 12, 6, "ave"));          // instantaneous
    assert(!matchesPeriod("16-12 hour max fcst", 12, 6, "max"));  // no prefix confusion
    // Hourly models: any period of the kind (as before).
    assert(matchesPeriod("4-5 hour max fcst", 5, 1, "max"));
    assert(!matchesPeriod("5 hour fcst", 5, 1, "max"));

    std::cout << "idx period: ok" << std::endl;
    return 0;
}
