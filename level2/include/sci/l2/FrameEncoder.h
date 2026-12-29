#pragma once

// Level II RDA frame encoding without storage, SQLite or network: grids one
// parsed moment into tilt and volume frames and encodes their RDA payloads.
// Part of sci_l2_decode (decode.cmake), which stratoform-l2, l2-convert and
// the StratoForm app's archive playback share, so all three write the same
// bytes.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "sci/l2/RadarFrame.h"

namespace sci::l2 {

/**
 * How the packed values of a frame are encoded. 16-bit values are stored
 * little-endian; with a range, the frame metadata carries "b", "qmin" and
 * "qmax" and a level decodes as qmin + level / (2^b - 1) * (qmax - qmin).
 */
struct ValueEncoding {
    int bits = 8;
    float qmin = 0.0f;
    float qmax = 0.0f;
    bool has_range() const { return qmax > qmin; }
};

struct FrameWriteResult {
    std::size_t tilts = 0;  // tilt frames produced
    bool volume = false;    // volumetric frame produced
};

// One gridded frame, valid only during the sink call.
struct RdaGrid {
    bool volume = false;
    float tilt = 0.0f;                         // tilt frames
    const std::vector<float>* tilts = nullptr; // volume frames: every tilt, ascending
    uint16_t num_rays = 0;
    uint16_t num_gates = 0;
    float gate_spacing = 0.0f;
    float first_gate = 0.0f;
    const std::vector<uint8_t>* bitmask = nullptr;  // MSB-first presence bits, one per cell
    const std::vector<uint8_t>* values = nullptr;   // packed little-endian levels
    ValueEncoding encoding;
};

/**
 * Grid one parsed Level II moment: one frame per tilt and one volume frame.
 * - One sweep per tilt (most gates of this moment, earliest on ties), so
 *   split cuts and SAILS repeats are never merged across scan times.
 * - Velocity sweeps are dealiased (region-based, see Dealias.h).
 * - Values are stored 16-bit with qmin/qmax in the metadata.
 * The sink returns true when it kept the frame; that is what is counted.
 */
FrameWriteResult build_rda_grids(const RadarFrame& frame, const std::string& product,
                                 bool tilts, bool volume,
                                 const std::function<bool(const RdaGrid&)>& sink,
                                 const std::function<bool()>& should_stop = {});

// Uncompressed RDA bytes: [u32 metadata size][JSON metadata][bitmask][values].
// Files on disk hold these gzipped.
std::vector<uint8_t> encode_rda_payload(const RdaGrid& grid, const std::string& station,
                                        const std::string& product, const std::string& timestamp,
                                        const RadarFrame::DualPolMetadata& dualpol);

// Tilt frames, then the volume frame, of one moment, as uncompressed RDA.
struct EncodedFrame {
    bool volume = false;
    float tilt = 0.0f;
    std::vector<uint8_t> rda;
};
std::vector<EncodedFrame> encode_rda_frames(const RadarFrame& frame, const std::string& station,
                                            const std::string& product, const std::string& timestamp,
                                            bool tilts = true, bool volume = false);

}  // namespace sci::l2
