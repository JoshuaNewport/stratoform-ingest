// Single-site precipitation type: which tilt counts as a station's lowest,
// and where each radar cell is sampled.
#include "sci/l3/PrecipTypeSampling.h"

#include <cassert>
#include <cmath>
#include <iostream>

using sci::l3::LowestTiltTracker;

static bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }

int main() {
    // Elevation numbers and ids below are from real bucket objects
    // (2026-12-26): TLX N0B/N1B/N2B/N3B = cuts 1/3/5/6, AMX SAILS N0B = cuts
    // 1 and 4, MUX NYB (0.0 deg) = cut 1 with N0B (0.5) = cut 2, OKC TZL = cut
    // 1, TZ0/TZ1/TZ2 = cuts 2/3/4.
    assert(LowestTiltTracker::definesLowest(153, 1, "N0B"));
    assert(!LowestTiltTracker::definesLowest(153, 3, "N1B"));
    assert(!LowestTiltTracker::definesLowest(153, 4, "N0B"));  // SAILS re-scan
    assert(LowestTiltTracker::definesLowest(153, 1, "NYB"));
    assert(!LowestTiltTracker::definesLowest(153, 2, "N0B"));
    assert(LowestTiltTracker::definesLowest(94, 1, "N0Q"));
    assert(LowestTiltTracker::definesLowest(180, 2, "TZ0"));
    assert(!LowestTiltTracker::definesLowest(180, 3, "TZ1"));
    assert(!LowestTiltTracker::definesLowest(180, 4, "TZ2"));

    const std::time_t t0 = 1'000'000;
    {
        // Cold start, upper tilts first (the bug in #14): nothing is the
        // lowest until the lowest cut itself arrives.
        LowestTiltTracker tracker(7200);
        assert(!tracker.isLowest("KAMX", 3.1f, false, t0));
        assert(!tracker.isLowest("KAMX", 1.3f, false, t0 + 1));
        assert(tracker.isLowest("KAMX", 0.5f, true, t0 + 2));
        // Upper tilts of later volumes are still not the lowest.
        assert(!tracker.isLowest("KAMX", 0.9f, false, t0 + 3));
        assert(!tracker.isLowest("KAMX", 3.1f, false, t0 + 4));
        // A SAILS re-scan of the lowest angle (cut 4) is.
        assert(tracker.isLowest("KAMX", 0.5f, false, t0 + 200));
        // Other stations are independent.
        assert(!tracker.isLowest("KTLX", 0.5f, false, t0 + 5));
        // After the window without a defining cut it is forgotten.
        assert(!tracker.isLowest("KAMX", 0.5f, false, t0 + 2 + 7201));
        assert(tracker.isLowest("KAMX", 0.5f, true, t0 + 8000));
    }
    {
        // A site whose lowest cut is below 0.5 (MUX NYB at 0.0): N0B is not
        // the lowest there.
        LowestTiltTracker tracker(7200);
        assert(tracker.isLowest("KMUX", 0.0f, true, t0));
        assert(!tracker.isLowest("KMUX", 0.5f, false, t0 + 1));
        // VCP change to one whose first cut is 0.5: learned from that cut.
        assert(tracker.isLowest("KMUX", 0.5f, true, t0 + 600));
        assert(!tracker.isLowest("KMUX", 0.9f, false, t0 + 601));
    }
    {
        // TDWR: TZ0 defines, TZ1/TZ2 never count.
        LowestTiltTracker tracker(7200);
        assert(!tracker.isLowest("TOKC", 2.5f, false, t0));
        assert(tracker.isLowest("TOKC", 0.5f, true, t0 + 1));
        assert(!tracker.isLowest("TOKC", 1.0f, false, t0 + 2));
        assert(!tracker.isLowest("TOKC", 2.5f, false, t0 + 3));
    }

    // Cell centres (#17): ray i of N covers [i, i+1) * 360/N, gate g covers
    // first + [g, g+1) * spacing.
    assert(near(sci::l3::rayCenterBearingDeg(0, 360), 0.5));
    assert(near(sci::l3::rayCenterBearingDeg(0, 720), 0.25));
    assert(near(sci::l3::rayCenterBearingDeg(359, 360), 359.5));
    assert(near(sci::l3::rayCenterBearingDeg(719, 720), 359.75));
    assert(near(sci::l3::gateCenterRangeKm(0, 0.0, 0.25), 0.125));
    assert(near(sci::l3::gateCenterRangeKm(10, 2.0, 0.25), 4.625));

    assert(sci::l3::awipsIdFromKey("TLX_N0B_2026_12_26_20_04_35") == "N0B");
    assert(sci::l3::awipsIdFromKey("OKC_TZ0_2026_12_26_20_01_10") == "TZ0");
    assert(sci::l3::awipsIdFromKey("garbage").empty());

    std::cout << "test_precip_type_sampling: OK" << std::endl;
    return 0;
}
