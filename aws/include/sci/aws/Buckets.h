#pragma once

// Public NOAA Open Data buckets read by the ingest daemons (all us-east-1,
// anonymous access).
namespace sci::aws {

inline constexpr const char* kRegion = "us-east-1";
inline constexpr const char* kNexradLevel2Bucket = "unidata-nexrad-level2";
// Real-time Level II: SITE/<volume 1-999>/<YYYYMMDD-HHMMSS>-<seq>-<S|I|E>, one
// LDM record per chunk as the radar sends it.
inline constexpr const char* kNexradLevel2ChunksBucket = "unidata-nexrad-level2-chunks";
inline constexpr const char* kNexradLevel3Bucket = "unidata-nexrad-level3";
inline constexpr const char* kMrmsBucket = "noaa-mrms-pds";
inline constexpr const char* kHrrrBucket = "noaa-hrrr-bdp-pds";
inline constexpr const char* kGfsBucket = "noaa-gfs-bdp-pds";

} // namespace sci::aws
