#pragma once
// Which monitored stations have delivered no frame for too long. A station
// that never delivers (radar down, wrong TDWR id, bucket gap) used to show up
// only as frames_fetched = 0 in the metrics, with nothing in the log.

#include <chrono>
#include <cstdlib>
#include <map>
#include <set>
#include <string>

namespace sci::l3 {

// A WSR-88D or TDWR sends a new reflectivity tilt every few minutes in every
// VCP, so half an hour without any frame means the station is not delivering.
constexpr std::chrono::minutes kStationStaleAfter{30};

// kStationStaleAfter, or SC_L3_STATION_STALE_MINUTES when set to a positive
// number (read once).
inline std::chrono::seconds stationStaleAfter() {
    static const std::chrono::seconds value = [] {
        const char* env = std::getenv("SC_L3_STATION_STALE_MINUTES");
        if (env != nullptr) {
            char* end = nullptr;
            const long minutes = std::strtol(env, &end, 10);
            if (end != env && *end == '\0' && minutes > 0) {
                return std::chrono::seconds(minutes * 60);
            }
        }
        return std::chrono::duration_cast<std::chrono::seconds>(kStationStaleAfter);
    }();
    return value;
}

// Seconds since the station's last frame, or since `start` when it has not
// delivered one since the process started.
inline long long secondsWithoutFrame(
    const std::string& station,
    const std::map<std::string, std::chrono::system_clock::time_point>& lastFrame,
    std::chrono::system_clock::time_point start, std::chrono::system_clock::time_point now) {
    const auto found = lastFrame.find(station);
    const auto since = found != lastFrame.end() ? found->second : start;
    const auto age = std::chrono::duration_cast<std::chrono::seconds>(now - since).count();
    return age > 0 ? age : 0;
}

inline std::set<std::string> staleStations(
    const std::set<std::string>& monitored,
    const std::map<std::string, std::chrono::system_clock::time_point>& lastFrame,
    std::chrono::system_clock::time_point start, std::chrono::system_clock::time_point now,
    std::chrono::seconds staleAfter = kStationStaleAfter) {
    std::set<std::string> stale;
    for (const auto& station : monitored) {
        if (secondsWithoutFrame(station, lastFrame, start, now) >= staleAfter.count()) {
            stale.insert(station);
        }
    }
    return stale;
}

}  // namespace sci::l3
