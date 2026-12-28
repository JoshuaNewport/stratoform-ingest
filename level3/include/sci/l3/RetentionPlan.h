/**
 * RetentionPlan.h - which Level III frames cleanup removes.
 *
 * The count limit applies per tilt (station, product, filename), not per
 * timestamp directory. A WSR-88D writes every tilt of a volume under one
 * timestamp, so the two are the same there. A TDWR in hazardous mode writes
 * each tilt under its own scan time (the lowest tilt every minute, upper
 * tilts in between), so counting directories would split the limit between
 * the tilts and leave each with a fraction of it.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace sci::l3 {

struct IndexedFrame {
    std::string station;
    std::string product;
    std::string timestamp;  // YYYYMMDD_HHMMSS, sorts as a string
    std::string filename;   // e.g. "0.2.RDA", one per tilt
};

struct RetentionPlan {
    /// Timestamp directories every frame of which goes: remove the directory.
    std::vector<IndexedFrame> directories;  // filename left empty
    /// Single frames whose directory keeps other tilts: remove the file only.
    std::vector<IndexedFrame> files;
    /// Index rows removed by the plan, directories and files together.
    std::size_t frame_count = 0;
};

/// Keeps the newest `max_frames` frames of each tilt and drops frames older
/// than `cutoff` (empty: no age limit). `max_frames` <= 0 keeps everything.
inline RetentionPlan plan_retention(const std::vector<IndexedFrame>& frames, int max_frames,
                                    const std::string& cutoff) {
    RetentionPlan plan;
    if (max_frames <= 0) return plan;

    using Tilt = std::tuple<std::string, std::string, std::string>;  // station, product, filename
    using Dir = std::tuple<std::string, std::string, std::string>;   // station, product, timestamp
    std::map<Tilt, std::vector<std::string>> by_tilt;
    std::map<Dir, std::vector<std::string>> by_dir;
    for (const auto& f : frames) {
        by_tilt[{f.station, f.product, f.filename}].push_back(f.timestamp);
        by_dir[{f.station, f.product, f.timestamp}].push_back(f.filename);
    }

    std::map<Dir, std::vector<std::string>> doomed;  // filenames to drop per directory
    for (auto& [tilt, stamps] : by_tilt) {
        std::sort(stamps.begin(), stamps.end());
        stamps.erase(std::unique(stamps.begin(), stamps.end()), stamps.end());
        std::size_t drop = stamps.size() > static_cast<std::size_t>(max_frames)
                               ? stamps.size() - static_cast<std::size_t>(max_frames) : 0;
        while (!cutoff.empty() && drop < stamps.size() && stamps[drop] < cutoff) ++drop;
        const auto& [station, product, filename] = tilt;
        for (std::size_t i = 0; i < drop; ++i) doomed[{station, product, stamps[i]}].push_back(filename);
    }

    for (auto& [dir, names] : doomed) {
        const auto& [station, product, timestamp] = dir;
        auto& all = by_dir[dir];
        std::sort(all.begin(), all.end());
        all.erase(std::unique(all.begin(), all.end()), all.end());
        plan.frame_count += names.size();
        if (names.size() >= all.size()) {
            plan.directories.push_back({station, product, timestamp, {}});
        } else {
            for (const auto& name : names) plan.files.push_back({station, product, timestamp, name});
        }
    }
    return plan;
}

} // namespace sci::l3
