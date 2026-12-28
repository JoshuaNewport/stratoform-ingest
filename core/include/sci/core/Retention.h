/**
 * Retention.h - how long the daemons keep frames, so a data root never grows
 * past what the StratoForm client can use.
 *
 * The client asks the data server for at most kClientFrameLimit frames of a
 * product tilt (serve.py MAX_INDEX_LIMIT), and loops cover hours, not days.
 * Every daemon therefore keeps, per station, product and tilt, the newest
 * kClientFrameLimit frames and nothing older than max_frame_age_hours().
 * Frame directories are named by UTC timestamp (YYYYMMDD_HHMMSS), so age is
 * read from the name.
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace sci::core {

/// Frames per product tilt the client reads (serve.py MAX_INDEX_LIMIT).
inline constexpr int kClientFrameLimit = 90;

/// Default oldest frame kept, in hours.
inline constexpr int kDefaultMaxFrameAgeHours = 24;

/// SC_MAX_FRAME_AGE_HOURS when set to a non-negative integer, else
/// kDefaultMaxFrameAgeHours. 0 turns the age limit off (count limit only).
int max_frame_age_hours();

/// True when SC_MAX_FRAME_AGE_HOURS is set to a valid value, i.e. when
/// max_frame_age_hours() comes from the environment, not the default.
bool max_frame_age_hours_from_env();

/// "YYYYMMDD_HHMMSS" (UTC) for now minus `hours`; empty when hours <= 0.
/// Frame timestamps sort as strings, so ts < cutoff means "too old".
std::string age_cutoff_stamp(int hours);

/// True for a frame timestamp directory name (YYYYMMDD_HHMMSS).
bool is_frame_stamp(const std::string& name);

struct PruneResult {
    std::size_t dirs = 0;
    std::uintmax_t bytes = 0;
};

/// Removes the frame timestamp directories `depth` levels below `dir` whose
/// name is older than `cutoff`, whether or not an index row points at them
/// (crash leftovers, products no longer written, stations no longer
/// monitored). Symbolic links and other daemons' data roots are not
/// followed; empty parents left behind are removed too. Does nothing when
/// `cutoff` is empty.
PruneResult prune_stamp_dirs(const std::filesystem::path& dir, const std::string& cutoff, int depth);

} // namespace sci::core
