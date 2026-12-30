#pragma once

// One Level II volume assembled from the real-time chunks bucket
// (unidata-nexrad-level2-chunks: SITE/<volume number>/<YYYYMMDD-HHMMSS>-<seq>-<S|I|E>).
//
// The chunks of a volume, concatenated in order, are byte for byte the
// archive file in unidata-nexrad-level2: an S chunk with the 24-byte volume
// header and the metadata record, then one LDM bzip2 record per chunk. Each
// chunk is decompressed and parsed as it arrives. When a sweep is complete
// its tilt frame is produced at once (never a partial sweep), and the sweep
// is kept only as its packed grid, so a volume in flight holds about one
// sweep of parsed gates.
//
// The frames are the bytes build_rda_grids() writes for the archive file:
//  - each tilt frame is the sweep build_rda_grids picks for that tilt, and a
//    tilt is published again if a later sweep of the same cut replaces it;
//  - a low rescan (SAILS, MESO-SAILS, MRLE) is a tilt frame of its own,
//    under its own start time;
//  - the volume frame is built from the packed grids at the end;
//  - a tilt published under a name that no longer exists at the end (the
//    tilt angle moved past a rounding boundary) is listed as stale.

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "sci/l2/FrameEncoder.h"
#include "sci/l2/Level2StreamParser.h"

namespace sci::l2 {

struct StreamedFrame {
    std::string product;
    bool volume = false;
    std::string rescan_time;       // low rescans: their own timestamp; else empty
    std::string name;              // "0.5" for tilts, "volumetric" for the volume
    std::vector<uint8_t> payload;  // uncompressed RDA (encode_rda_payload)
};

class StreamingVolume {
public:
    // station and timestamp are written into every frame (as the archive
    // path writes the ones from the object key).
    StreamingVolume(const std::string& station, const std::string& timestamp,
                    const std::vector<std::string>& products, bool save_tilts, bool save_volume);
    ~StreamingVolume();

    // Add the next chunk. `first`: the S chunk (volume header + metadata
    // record). `last`: the E chunk. Returns false when the chunk is not a
    // complete run of LDM records; the volume is then unusable.
    bool add_chunk(const uint8_t* data, size_t size, bool first, bool last);

    // Frames ready since the last call (tilts as sweeps finish; after the
    // last chunk, changed tilts and the volume frames).
    std::vector<StreamedFrame> take_frames();

    // After the last chunk: tilt files published early whose name is not
    // part of the finished volume. Only product, rescan_time and name are set.
    std::vector<StreamedFrame> take_stale_tilts();

    bool finished() const { return finished_; }
    bool failed() const { return failed_; }
    int complete_sweeps() const { return processed_sweeps_; }
    size_t bytes_in() const { return bytes_in_; }

    std::string station() const;
    std::string timestamp() const;

    // Approximate heap held: packed grids plus unparsed bytes.
    size_t memory_bytes() const { return grid_bytes_; }

private:
    struct PackedSweep {
        size_t bin_count = 0;
        uint16_t num_rays = 0;
        size_t bitmask_size = 0;
        std::vector<uint8_t> bitmask_z;  // deflated: mostly zeros, ~1% of its size
        std::vector<uint8_t> values;
        std::vector<uint8_t> bitmask() const;
    };
    struct Published {
        int sweep_index = -1;
        float sys_diff_refl = 0.0f;
        float sys_diff_phase = 0.0f;
    };
    struct ProductState {
        std::map<int, PackedSweep> grids;            // by sweep index, sweeps with gates
        // By rescan time (empty for the scan's own tilts) and tilt name.
        std::map<std::pair<std::string, std::string>, Published> published;
    };

    void process_complete_sweeps();
    // Publishes what changed; returns every current tilt frame.
    std::set<std::pair<std::string, std::string>> publish_ready_tilts(const std::string& product, ProductState& state, const RadarFrame& frame);
    void finish_volume();
    int select(const ProductState& state, float tilt) const;
    StreamedFrame tilt_frame(const std::string& product, const RadarFrame& frame, const PackedSweep& grid,
                             float tilt, int sweep_index, const std::string& rescan_time);

    std::vector<std::string> products_;
    std::string station_;
    std::string timestamp_;
    bool save_tilts_;
    bool save_volume_;
    std::unique_ptr<Level2StreamParser> parser_;
    std::unordered_map<std::string, std::unique_ptr<RadarFrame>> finished_frames_;
    std::map<std::string, ProductState> state_;
    std::vector<float> sweep_elevations_;  // median angle of each complete sweep
    std::vector<StreamedFrame> ready_;
    std::vector<StreamedFrame> stale_;
    std::vector<uint8_t> scratch_;
    int processed_sweeps_ = 0;
    size_t bytes_in_ = 0;
    size_t grid_bytes_ = 0;
    bool finished_ = false;
    bool failed_ = false;
};

} // namespace sci::l2
