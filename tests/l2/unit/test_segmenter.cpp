// MessageSegmenter must never index past a pending message's segment vector:
// sequence numbers wrap, so a later segment with the same number can claim a
// different segment count (it used to write out of bounds when the count
// grew). Also: bad counts must not leave entries behind, and an empty
// segment must not be counted twice.
#include "sci/l2/MessageSegmenter.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <vector>

using sci::l2::nexrad::MessageHeader;
using sci::l2::nexrad::MessageSegmenter;

static uint16_t be16(uint16_t v) { return static_cast<uint16_t>((v >> 8) | (v << 8)); }

static MessageHeader header(uint8_t type, uint16_t seq, uint16_t count, uint16_t num) {
    MessageHeader h{};
    h.type = type;
    h.sequence_num = be16(seq);
    h.num_segments = be16(count);
    h.segment_num = be16(num);
    return h;
}

int main() {
    MessageSegmenter seg;
    MessageSegmenter::SegmentedMessage out;
    const std::vector<uint8_t> a = {1, 2, 3};
    const std::vector<uint8_t> b = {4, 5};
    const std::vector<uint8_t> c = {6};

    // Normal two-segment message.
    assert(!seg.add_segment(header(2, 7, 2, 1), a.data(), a.size(), out));
    assert(seg.add_segment(header(2, 7, 2, 2), b.data(), b.size(), out));
    assert(out.type == 2 && out.sequence_num == 7);
    assert((out.data == std::vector<uint8_t>{1, 2, 3, 4, 5}));

    // Segments out of order.
    assert(!seg.add_segment(header(5, 8, 3, 3), c.data(), c.size(), out));
    assert(!seg.add_segment(header(5, 8, 3, 1), a.data(), a.size(), out));
    assert(seg.add_segment(header(5, 8, 3, 2), b.data(), b.size(), out));
    assert((out.data == std::vector<uint8_t>{1, 2, 3, 4, 5, 6}));

    // The OOB case: seq 9 starts with 2 segments, then a segment of an
    // unrelated message with the same (wrapped) sequence number claims 50
    // segments and is number 40. Must not crash (ASan/valgrind would flag
    // the old write); the entry restarts for the new message.
    assert(!seg.add_segment(header(13, 9, 2, 1), a.data(), a.size(), out));
    assert(!seg.add_segment(header(13, 9, 50, 40), b.data(), b.size(), out));
    for (uint16_t n = 1; n <= 50; ++n) {
        if (n == 40) continue;
        const bool done = seg.add_segment(header(13, 9, 50, n), c.data(), c.size(), out);
        assert(done == (n == 50));
    }
    assert(out.data.size() == 49 * c.size() + b.size());

    // Same sequence number, same count, different type: restarts too.
    assert(!seg.add_segment(header(18, 10, 2, 1), a.data(), a.size(), out));
    assert(!seg.add_segment(header(2, 10, 2, 2), b.data(), b.size(), out));
    assert(seg.add_segment(header(2, 10, 2, 1), c.data(), c.size(), out));
    assert(out.type == 2);
    assert((out.data == std::vector<uint8_t>{6, 4, 5}));

    // Bad counts are rejected.
    assert(!seg.add_segment(header(2, 11, 2001, 1), a.data(), a.size(), out));
    assert(!seg.add_segment(header(2, 11, 3, 0), a.data(), a.size(), out));
    assert(!seg.add_segment(header(2, 11, 3, 4), a.data(), a.size(), out));

    // An empty segment repeated is counted once: the message needs all three.
    assert(!seg.add_segment(header(2, 12, 3, 1), nullptr, 0, out));
    assert(!seg.add_segment(header(2, 12, 3, 1), nullptr, 0, out));
    assert(!seg.add_segment(header(2, 12, 3, 1), nullptr, 0, out));
    assert(!seg.add_segment(header(2, 12, 3, 2), a.data(), a.size(), out));
    assert(seg.add_segment(header(2, 12, 3, 3), b.data(), b.size(), out));
    assert((out.data == std::vector<uint8_t>{1, 2, 3, 4, 5}));

    std::cout << "test_segmenter: OK" << std::endl;
    return 0;
}
