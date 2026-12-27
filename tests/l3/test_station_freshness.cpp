// Stations that deliver no frames are flagged: never since start, or not for
// kStationStaleAfter.
#include "sci/l3/StationFreshness.h"

#include <cassert>
#include <iostream>

using namespace sci::l3;
using std::chrono::minutes;
using std::chrono::system_clock;

int main() {
    const system_clock::time_point start = system_clock::from_time_t(1'800'000'000);
    const std::set<std::string> monitored = {"KTLX", "KLIX", "TLVE", "KAMX"};
    std::map<std::string, system_clock::time_point> last = {
        {"KTLX", start + minutes(40)},  // delivering
        {"KAMX", start + minutes(5)},   // stopped
    };

    // Shortly after start nothing is stale yet, even stations with no frame.
    assert(staleStations(monitored, last, start, start + minutes(10)).empty());

    const auto now = start + minutes(45);
    const auto stale = staleStations(monitored, last, start, now);
    assert(stale == (std::set<std::string>{"KAMX", "KLIX", "TLVE"}));
    assert(secondsWithoutFrame("KTLX", last, start, now) == 5 * 60);
    assert(secondsWithoutFrame("KLIX", last, start, now) == 45 * 60);
    assert(secondsWithoutFrame("KAMX", last, start, now) == 40 * 60);

    // Exactly at the threshold counts as stale; just under does not.
    assert(staleStations({"KX"}, {}, start, start + kStationStaleAfter).size() == 1);
    assert(staleStations({"KX"}, {}, start, start + kStationStaleAfter - std::chrono::seconds(1)).empty());

    // A clock step backwards never gives a negative age.
    assert(secondsWithoutFrame("KTLX", last, start, start) == 0);

    std::cout << "test_station_freshness: OK" << std::endl;
    return 0;
}
