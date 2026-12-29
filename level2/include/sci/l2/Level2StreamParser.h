#pragma once

// Resumable Level II message parser. parse_nexrad_level2_multi() runs it once
// over a whole decompressed volume; stratoform-l2 feeds it one real-time
// chunk at a time (unidata-nexrad-level2-chunks) and publishes each sweep as
// soon as it is complete. Both paths run the same message loop, so a volume
// parsed chunk by chunk yields the same frames as the archive file.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "sci/l2/RadarFrame.h"

namespace sci::l2 {

namespace nexrad {
class MessageSegmenter;
}

class Level2StreamParser {
public:
    Level2StreamParser(const std::string& station_hint, const std::string& timestamp_hint,
                       const std::vector<std::string>& product_types);
    ~Level2StreamParser();
    Level2StreamParser(const Level2StreamParser&) = delete;
    Level2StreamParser& operator=(const Level2StreamParser&) = delete;

    // Read station and volume time from an Archive II volume header
    // ("AR2V..."/"ARCHIVE2", 24 bytes). The hints stay when the header is
    // missing or implausible.
    void read_volume_header(const uint8_t* data, size_t size);

    // Parse messages from data[offset()..size). `data` is the whole
    // decompressed stream so far (volume header first). With final = false
    // parsing stops before a message that may need bytes not yet there; call
    // again with more data (same prefix). With final = true the rest is
    // parsed as a complete volume.
    void parse(const uint8_t* data, size_t size, bool final);

    // Owning variant for the real-time path: append decompressed bytes and
    // parse what is complete. Consumed bytes are dropped, so memory stays at
    // about one chunk of messages.
    void append_and_parse(const uint8_t* data, size_t size, bool final);

    // Bytes of the stream consumed so far.
    size_t offset() const { return base_ + offset_; }

    // Sweeps [0, complete_sweeps()) will receive no more radials.
    int complete_sweeps() const { return complete_sweeps_; }
    int sweep_count() const { return current_sweep_idx_ + 1; }

    // Median elevation of a sweep's radials (the angle the archive path uses).
    float sweep_elevation(int sweep_index) const;

    // Frames being filled, by product. Valid until finish().
    const std::unordered_map<std::string, std::unique_ptr<RadarFrame>>& frames() const { return frames_; }
    RadarFrame* mutable_frame(const std::string& product) {
        auto it = frames_.find(product);
        return it == frames_.end() ? nullptr : it->second.get();
    }

    // Finish the volume: sweep angles, tilt list and frame metadata.
    std::unordered_map<std::string, std::unique_ptr<RadarFrame>> finish(bool generate_3d);

    // The frames as they are, without finishing (input rejected).
    std::unordered_map<std::string, std::unique_ptr<RadarFrame>> take_frames();

private:
    void parse_messages(const uint8_t* data, size_t size, bool final);

    std::unordered_map<std::string, std::unique_ptr<RadarFrame>> frames_;
    std::unordered_map<std::string, uint8_t> product_to_moment_;
    std::unique_ptr<nexrad::MessageSegmenter> segmenter_;

    std::vector<uint8_t> buffer_;  // append_and_parse: unconsumed bytes
    size_t base_ = 0;              // stream offset of buffer_[0]
    size_t offset_ = 0;            // parse position relative to the data passed in
    bool header_read_ = false;
    bool is_archive2_ = false;

    int message_count_ = 0;
    int radial_count_ = 0;
    float min_elevation_ = 999.0f;
    std::shared_ptr<std::unordered_map<int, int>> elevation_ray_counts_;
    std::vector<std::vector<float>> sweep_elevations_;
    int current_sweep_idx_ = -1;
    uint8_t current_elev_num_ = 0xFF;
    float current_sweep_elevation_ = -99.0f;
    int complete_sweeps_ = 0;
};

} // namespace sci::l2
