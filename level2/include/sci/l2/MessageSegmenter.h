#pragma once

#include "sci/l2/NEXRAD_Types.h"
#include "sci/l2/ByteReader.h"
#include <vector>
#include <unordered_map>
#include <cstdint>

namespace sci::l2 {

namespace nexrad {

class MessageSegmenter {
public:
    struct SegmentedMessage {
        uint16_t sequence_num;
        uint8_t type;
        std::vector<uint8_t> data;
    };

    /**
     * Adds a message segment.
     * @param header The message header of the segment.
     * @param segment_data Pointer to the data portion of the segment (excluding header).
     * @param segment_size Size of the data portion of the segment.
     * @param out_msg If this segment completes a message, it is populated here.
     * @return true if a full message is completed, false otherwise.
     */
    bool add_segment(const MessageHeader& header, const uint8_t* segment_data, size_t segment_size, SegmentedMessage& out_msg) {
        uint16_t num_segments = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&header.num_segments));
        uint16_t segment_num = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&header.segment_num));
        uint16_t seq_num = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&header.sequence_num));

        // Trivial case: single segment message
        if (num_segments <= 1) {
            out_msg.sequence_num = seq_num;
            out_msg.type = header.type;
            out_msg.data.assign(segment_data, segment_data + segment_size);
            return true;
        }

        // Reject bad counts before touching the pending map, so a malformed
        // header never leaves an empty entry behind.
        // Safety: limit number of segments to prevent excessive memory allocation
        if (num_segments > 2000) {
            return false;
        }
        if (segment_num < 1 || segment_num > num_segments) {
            return false;
        }

        // Segmented message. Sequence numbers wrap (uint16), so an entry can
        // belong to an unrelated earlier message: if the segment count or
        // type disagrees, start over instead of indexing the old vector
        // (a larger num_segments used to write past its end).
        auto& info = m_pending_messages[seq_num];
        if (info.segments.size() != num_segments || info.type != header.type) {
            info.segments.assign(num_segments, std::vector<uint8_t>());
            info.received.assign(num_segments, 0);
            info.type = header.type;
            info.segments_received = 0;
            info.total_data_size = 0;
        }

        // Store each segment once (an empty segment counts as received too).
        const size_t index = static_cast<size_t>(segment_num - 1);
        if (!info.received[index]) {
            info.segments[index].assign(segment_data, segment_data + segment_size);
            info.received[index] = 1;
            info.segments_received++;
            info.total_data_size += segment_size;
        }

        // Check if all segments are received
        if (info.segments_received == info.segments.size()) {
            out_msg.sequence_num = seq_num;
            out_msg.type = info.type;
            out_msg.data.clear();
            out_msg.data.reserve(info.total_data_size);
            
            for (const auto& seg : info.segments) {
                out_msg.data.insert(out_msg.data.end(), seg.begin(), seg.end());
            }
            
            m_pending_messages.erase(seq_num);
            return true;
        }

        return false;
    }

    void clear() {
        m_pending_messages.clear();
    }

private:
    struct MessageInfo {
        uint8_t type = 0;
        std::vector<std::vector<uint8_t>> segments;
        std::vector<uint8_t> received;  // per segment: stored yet
        size_t segments_received = 0;
        size_t total_data_size = 0;
    };
    
    // Map of sequence number to message info
    std::unordered_map<uint16_t, MessageInfo> m_pending_messages;
};

} // namespace nexrad

} // namespace sci::l2
