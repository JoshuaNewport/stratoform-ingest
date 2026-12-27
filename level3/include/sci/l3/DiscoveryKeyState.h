#pragma once
// Small helpers that keep the L3 fetcher's per-product key state bounded.

#include <cstddef>
#include <ctime>
#include <map>
#include <set>
#include <string>

namespace sci::l3 {

// Bucket keys look like TLX_N0B_2026_12_26_20_04_35. The key for the same
// station/product at `t` (UTC); keys of one station/product sort by time.
inline std::string keyAtTime(const std::string& sampleKey, std::time_t t) {
    const size_t first = sampleKey.find('_');
    if (first == std::string::npos) return std::string();
    const size_t second = sampleKey.find('_', first + 1);
    if (second == std::string::npos) return std::string();
    std::tm tm{};
    if (gmtime_r(&t, &tm) == nullptr) return std::string();
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y_%m_%d_%H_%M_%S", &tm);
    return sampleKey.substr(0, second + 1) + buf;
}

// Drop handled keys older than `cutoff`. Polling never lists keys older than
// the lookback window, so keys before it cannot come back and only cost
// memory. `keys` holds one station/product.
inline void pruneKeysBefore(std::set<std::string>& keys, std::time_t cutoff) {
    if (keys.empty()) return;
    const std::string cutoffKey = keyAtTime(*keys.rbegin(), cutoff);
    if (cutoffKey.empty()) return;
    keys.erase(keys.begin(), keys.lower_bound(cutoffKey));
}

// last-key-by-day map ("YYYY_MM_DD" -> last key): only today's and
// yesterday's listings use it, so keep the newest `keep` days.
inline void keepNewestDays(std::map<std::string, std::string>& byDay, size_t keep) {
    while (byDay.size() > keep) byDay.erase(byDay.begin());
}

}  // namespace sci::l3
