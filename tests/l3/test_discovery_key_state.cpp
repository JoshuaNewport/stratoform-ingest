// The L3 fetcher's per-product key state stays bounded: handled keys older
// than the lookback are dropped, and only two days of StartAfter keys are kept.
#include "sci/l3/DiscoveryKeyState.h"

#include <cassert>
#include <iostream>

using namespace sci::l3;

int main() {
    // 2026-12-26 20:00:00 UTC
    const std::time_t t = 1798315200;
    assert(keyAtTime("TLX_N0B_2026_12_26_19_00_00", t) == "TLX_N0B_2026_12_26_20_00_00");
    assert(keyAtTime("OKC_TZ0_2026_01_01_00_00_00", t) == "OKC_TZ0_2026_12_26_20_00_00");
    assert(keyAtTime("garbage", t).empty());

    std::set<std::string> keys = {
        "TLX_N0B_2026_12_25_23_59_59",  // yesterday
        "TLX_N0B_2026_12_26_17_30_00",
        "TLX_N0B_2026_12_26_19_59_59",
        "TLX_N0B_2026_12_26_20_00_00",  // exactly at the cutoff: kept
        "TLX_N0B_2026_12_26_20_05_00",
        "TLX_N0B_2026_12_26_22_10_00",
    };
    pruneKeysBefore(keys, t);
    assert(keys.size() == 3);
    assert(*keys.begin() == "TLX_N0B_2026_12_26_20_00_00");

    // Nothing to prune / empty set.
    pruneKeysBefore(keys, t - 3600);
    assert(keys.size() == 3);
    std::set<std::string> empty;
    pruneKeysBefore(empty, t);
    assert(empty.empty());

    std::map<std::string, std::string> byDay;
    for (const char* day : {"2026_12_23", "2026_12_24", "2026_12_25", "2026_12_26"}) {
        byDay[day] = std::string("TLX_N0B_") + day + "_23_59_00";
        keepNewestDays(byDay, 2);
    }
    assert(byDay.size() == 2);
    assert(byDay.begin()->first == "2026_12_25");
    assert(byDay.rbegin()->first == "2026_12_26");

    std::cout << "test_discovery_key_state: OK" << std::endl;
    return 0;
}
