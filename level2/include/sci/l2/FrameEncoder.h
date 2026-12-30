#pragma once

// Level II RDA frame encoding without storage, SQLite or network: grids one
// parsed moment into tilt and volume frames and encodes their RDA payloads.
// Part of sci_l2_decode (decode.cmake), which stratoform-l2, l2-convert and
// the StratoForm app's archive playback share, so all three write the same
// bytes.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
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
    std::string rescan_time;                   // low rescans: when the cut began; else empty
    int sweep_index = -1;                      // tilt frames: the sweep gridded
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
// Dealiased velocity sweeps by sweep index, so a sweep published early (one
// tilt as soon as it is complete) is not dealiased again for the volume.
using DealiasCache = std::map<int, RadarFrame::Sweep>;

struct RdaBuildOptions {
    // Called before a tilt frame is packed: return false to skip it (it was
    // already written from the same sweep). The volume still includes it.
    std::function<bool(float tilt, int sweep_index)> want_tilt;
    DealiasCache* dealias_cache = nullptr;
    // Write the low rescans (SAILS, MESO-SAILS, MRLE) as tilt frames of
    // their own, with RdaGrid::rescan_time set, instead of leaving them out.
    // A tilt frame is then never a rescan. The volume frame is the same.
    bool rescans = false;
};

FrameWriteResult build_rda_grids(const RadarFrame& frame, const std::string& product,
                                 bool tilts, bool volume,
                                 const std::function<bool(const RdaGrid&)>& sink,
                                 const std::function<bool()>& should_stop = {},
                                 const RdaBuildOptions& options = {});

// The tilt frames of a volume when rescans are written on their own.
struct TiltPick {
    float tilt = 0.0f;
    int sweep = -1;         // the sweep to grid
    int rescan_start = -1;  // first sweep of the rescan's cut; -1 for the scan's own tilts
};

/**
 * `angles`: median angle of each sweep, in scan order. `gates`: gates of the
 * moment in a sweep. A rescan is a cut the antenna came back down to after
 * scanning it earlier in the volume. Sweeps in a row at one angle (a split
 * cut) are one cut. Calling this with the first sweeps of a volume gives the
 * same rescans as calling it with all of them.
 */
std::vector<TiltPick> pick_tilts(const std::vector<float>& angles, const std::function<size_t(size_t)>& gates);

// Index of the sweep build_rda_grids grids for `tilt`, or -1.
int select_sweep(const RadarFrame& frame, float tilt);

/**
 * Grid one sweep as the tilt frame `tilt`: the same frame build_rda_grids
 * writes when it picks this sweep for that tilt. Used to publish each tilt
 * of a real-time volume as soon as its sweep is complete. Returns what the
 * sink returned (false when the sweep cannot be gridded).
 */
bool build_rda_tilt(const RadarFrame& frame, const std::string& product, int sweep_index, float tilt,
                    const std::function<bool(const RdaGrid&)>& sink, DealiasCache* dealias_cache = nullptr);

// Pack a grid of 16-bit levels (0 = no data) as RDA stores it: MSB-first
// presence bitmask plus little-endian values of the set cells, in order.
void pack_rda_grid(const std::vector<uint16_t>& grid, std::vector<uint8_t>& bitmask,
                   std::vector<uint8_t>& values);

// The name a tilt frame is published under ("0.5" for 0.527 degrees).
std::string rda_tilt_name(float tilt);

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
