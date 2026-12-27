#pragma once
// Helpers for the single-site precipitation type the L3 daemon derives from a
// station's lowest reflectivity tilt and the MRMS consensus grid.

#include <cmath>
#include <cstdint>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <utility>

namespace sci::l3 {

// Which reflectivity tilt is a station's lowest. A tracker that learns "the
// lowest elevation seen so far" calls the first tilt to arrive after a start
// the lowest (an upper tilt, at random), so the lowest elevation is taken only
// from products that are known to be the lowest cut of their volume:
//   - WSR-88D reflectivity (94, 153): PDB elevation number 1 (the first cut of
//     the VCP; N0B normally, NYB at sites with a negative/0.0 cut),
//   - TDWR reflectivity (180): TZ0 (TZL, the long-range scan at the same
//     angle, is cut 1 but is not ingested).
// SAILS re-scans of the lowest angle carry a higher elevation number; they
// still count as the lowest tilt because their angle matches the learned one.
// Until a defining product has arrived (or after the window expires) no tilt
// is called the lowest.
class LowestTiltTracker {
public:
    explicit LowestTiltTracker(std::time_t windowSeconds) : window_(windowSeconds) {}

    // True when this product is the station's lowest cut. `definesLowest`
    // marks a product that is the lowest cut by definition (see above).
    bool isLowest(const std::string& station, float elevationDeg, bool definesLowest,
                  std::time_t now) {
        const long tenth = std::lround(static_cast<double>(elevationDeg) * 10.0);
        std::lock_guard<std::mutex> lock(mutex_);
        if (definesLowest) {
            lowest_[station] = {tenth, now};
            return true;
        }
        const auto found = lowest_.find(station);
        if (found == lowest_.end()) return false;
        if (now - found->second.second > window_) {
            lowest_.erase(found);
            return false;
        }
        return tenth <= found->second.first;
    }

    // Whether a reflectivity product defines its station's lowest tilt.
    static bool definesLowest(int productCode, uint16_t elevationNumber,
                              const std::string& awipsId) {
        if (productCode == 180) return awipsId == "TZ0";
        return elevationNumber == 1;
    }

private:
    std::mutex mutex_;
    std::time_t window_;
    // station -> (lowest elevation in tenths of a degree, when it was seen)
    std::map<std::string, std::pair<long, std::time_t>> lowest_;
};

// Radials are stored by beam centre: ray i covers [i, i + 1) * 360 / rayCount
// (see PacketHandlers.cpp), and first_gate_dist is the leading edge of gate 0
// (gate g covers first + [g, g + 1) * spacing). Sample each cell at its centre.
inline double rayCenterBearingDeg(uint32_t ray, uint32_t rayCount) {
    return (static_cast<double>(ray) + 0.5) * 360.0 / static_cast<double>(rayCount);
}

inline double gateCenterRangeKm(uint32_t gate, double firstGateKm, double gateSpacingKm) {
    return firstGateKm + (static_cast<double>(gate) + 0.5) * gateSpacingKm;
}

// The AWIPS product id from a bucket key such as TLX_N0B_2026_12_26_20_04_35.
inline std::string awipsIdFromKey(const std::string& key) {
    const size_t first = key.find('_');
    if (first == std::string::npos) return std::string();
    const size_t second = key.find('_', first + 1);
    if (second == std::string::npos) return std::string();
    return key.substr(first + 1, second - first - 1);
}

}  // namespace sci::l3
