#include "sci/l2/FrameEncoder.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <nlohmann/json.hpp>

#include "sci/l2/Dealias.h"

namespace sci::l2 {

FrameWriteResult build_rda_grids(const RadarFrame& frame, const std::string& product,
                                 bool save_tilts, bool save_volume,
                                 const std::function<bool(const RdaGrid&)>& sink,
                                 const std::function<bool()>& should_stop) {
    FrameWriteResult result;
    auto is_stopped = [&]() { return should_stop && should_stop(); };
    if (frame.available_tilts.empty()) return result;

    std::vector<float> sorted_tilts = frame.available_tilts;
    std::sort(sorted_tilts.begin(), sorted_tilts.end());

    const uint16_t vol_num_rays = 720;
    const uint16_t vol_num_gates = frame.ngates;
    const uint16_t vol_num_tilts = static_cast<uint16_t>(sorted_tilts.size());
    
    if (vol_num_gates == 0 || frame.gate_spacing_meters <= 0) return result;
    
    // Safety: limit allocation size (16-bit grid, 2 bytes per cell)
    size_t total_elements = static_cast<size_t>(vol_num_tilts) * vol_num_rays * vol_num_gates;
    if (total_elements > 100000000) {
        return result;
    }

    // Every moment is stored 16-bit with its range in the
    // frame metadata, so CC/ZDR/velocity keep native precision.
    const auto params = get_quant_params(product);
    const ValueEncoding encoding{16, params.value_min, params.value_max};
    const bool is_velocity = (product == "velocity");

    std::vector<uint16_t> vol_grid(total_elements, 0);
    std::vector<uint16_t> grid_2d;
    std::vector<uint8_t> bitmask_bytes;
    std::vector<uint8_t> value_bytes;

    // Pack non-zero levels: MSB-first presence bitmask plus
    // little-endian 16-bit values in cell order.
    auto pack = [&](const std::vector<uint16_t>& grid) {
        bitmask_bytes.assign((grid.size() + 7) / 8, 0);
        value_bytes.clear();
        for (size_t c = 0; c < grid.size(); ++c) {
            if (grid[c] == 0) continue;
            bitmask_bytes[c / 8] |= static_cast<uint8_t>(1u << (7 - (c % 8)));
            value_bytes.push_back(static_cast<uint8_t>(grid[c] & 0xFF));
            value_bytes.push_back(static_cast<uint8_t>(grid[c] >> 8));
        }
    };

    for (size_t tilt_idx = 0; tilt_idx < sorted_tilts.size(); ++tilt_idx) {
        if (is_stopped()) break;
        const float tilt = sorted_tilts[tilt_idx];

        // One sweep per tilt. Split cuts and SAILS repeat an
        // elevation; merging them (the old per-gate max) mixed
        // scan times and biased velocity high. Use the sweep
        // with the most gates of this moment, earliest on ties
        // so it matches the volume timestamp.
        int best = -1;
        size_t most_bins = 0;
        for (const auto& sweep : frame.sweeps) {
            if (std::abs(sweep.elevation_deg - tilt) <= kTiltMatchDeg) {
                most_bins = std::max(most_bins, sweep.bins.size());
            }
        }
        for (size_t si = 0; si < frame.sweeps.size() && most_bins > 0; ++si) {
            const auto& sweep = frame.sweeps[si];
            if (std::abs(sweep.elevation_deg - tilt) <= kTiltMatchDeg &&
                sweep.bins.size() * 10 >= most_bins * 9) {
                best = static_cast<int>(si);
                break;
            }
        }
        if (best < 0) continue;

        const RadarFrame::Sweep* sweep = &frame.sweeps[best];
        RadarFrame::Sweep dealiased;
        if (is_velocity) {
            dealiased = *sweep;
            dealias_sweep(dealiased, frame.gate_spacing_meters, frame.first_gate_meters);
            sweep = &dealiased;
        }

        const uint16_t num_rays = sweep->ray_count > 400 ? 720 : 360;
        const float resolution_factor = num_rays == 720 ? 2.0f : 1.0f;
        grid_2d.assign(static_cast<size_t>(num_rays) * vol_num_gates, 0);

        for (size_t j = 0; j + 2 < sweep->bins.size(); j += 3) {
            const float azimuth = sweep->bins[j];
            const float range = sweep->bins[j + 1];
            const uint16_t val = quantize_value16(sweep->bins[j + 2], params.value_min, params.value_max);

            const long gate_idx = std::lround((range - frame.first_gate_meters) / frame.gate_spacing_meters);
            if (gate_idx < 0 || gate_idx >= static_cast<long>(vol_num_gates)) continue;

            int ray_idx_2d = static_cast<int>(std::floor(azimuth * resolution_factor + 0.01f)) % num_rays;
            if (ray_idx_2d < 0) ray_idx_2d += num_rays;
            grid_2d[static_cast<size_t>(ray_idx_2d) * vol_num_gates + gate_idx] = val;

            // Volume rays are 0.5 degree. Index at the sweep's own resolution
            // first (as the tilt grid above does): radial azimuths are beam
            // centres, so a 1-degree radial at about k + 0.5 covers [k, k+1)
            // and fills volume rays 2k and 2k+1. Indexing the 1-degree
            // azimuth at 0.5-degree resolution gave 2k+1 and 2k+2 (half a
            // degree off, and flipping when the centre jittered below k+0.5).
            const int vol_per_ray = vol_num_rays / num_rays;
            const size_t tilt_base = static_cast<size_t>(tilt_idx) * vol_num_rays * vol_num_gates;
            for (int k = 0; k < vol_per_ray; ++k) {
                const size_t ray_idx_3d = static_cast<size_t>(ray_idx_2d) * vol_per_ray + k;
                vol_grid[tilt_base + ray_idx_3d * vol_num_gates + gate_idx] = val;
            }
        }

        if (is_stopped()) break;

        if (save_tilts) {
            pack(grid_2d);
            RdaGrid grid;
            grid.tilt = tilt;
            grid.num_rays = num_rays;
            grid.num_gates = vol_num_gates;
            grid.gate_spacing = frame.gate_spacing_meters;
            grid.first_gate = frame.first_gate_meters;
            grid.bitmask = &bitmask_bytes;
            grid.values = &value_bytes;
            grid.encoding = encoding;
            if (sink(grid)) {
                ++result.tilts;
            }
        }
    }

    if (is_stopped()) return result;

    if (save_volume) {
        pack(vol_grid);
        if (!value_bytes.empty() && !is_stopped()) {
            RdaGrid grid;
            grid.volume = true;
            grid.tilts = &sorted_tilts;
            grid.num_rays = vol_num_rays;
            grid.num_gates = vol_num_gates;
            grid.gate_spacing = frame.gate_spacing_meters;
            grid.first_gate = frame.first_gate_meters;
            grid.bitmask = &bitmask_bytes;
            grid.values = &value_bytes;
            grid.encoding = encoding;
            result.volume = sink(grid);
        }
    }

    return result;
}


std::vector<uint8_t> encode_rda_payload(const RdaGrid& grid, const std::string& station,
                                        const std::string& product, const std::string& timestamp,
                                        const RadarFrame::DualPolMetadata& dualpol) {
    using json = nlohmann::json;
    const std::vector<uint8_t>& bitmask = *grid.bitmask;
    const std::vector<uint8_t>& values = *grid.values;
    json metadata;
    if (grid.volume) {
        metadata = {
            {"s", station}, {"p", product}, {"t", timestamp},
            {"f", "b"}, {"tilts", *grid.tilts}, {"r", grid.num_rays}, {"g", grid.num_gates},
            {"gs", grid.gate_spacing}, {"fg", grid.first_gate}, {"v", values.size()}
        };
    } else {
        // "e" is the published tilt, the value the file is named after
        // (0.527 -> 0.5.RDA, "e": 0.5): readers match frames to the selected
        // tilt by it. The volume frame keeps the measured angles.
        char tilt_text[32];
        std::snprintf(tilt_text, sizeof tilt_text, "%.1f", static_cast<double>(grid.tilt));
        metadata = {
            {"s", station}, {"p", product}, {"t", timestamp}, {"e", std::strtod(tilt_text, nullptr)},
            {"f", "b"}, {"r", grid.num_rays}, {"g", grid.num_gates}, {"gs", grid.gate_spacing},
            {"fg", grid.first_gate}, {"v", values.size()}
        };
    }
    const size_t value_bytes = grid.encoding.bits == 16 ? 2 : 1;
    metadata["v"] = values.size() / value_bytes;
    if (grid.encoding.bits == 16) metadata["b"] = 16;
    if (grid.encoding.has_range()) {
        metadata["qmin"] = grid.encoding.qmin;
        metadata["qmax"] = grid.encoding.qmax;
    }
    if (dualpol.sys_diff_refl != 0.0f || dualpol.sys_diff_phase != 0.0f) {
        metadata["dualpol"] = {
            {"sys_diff_refl", dualpol.sys_diff_refl},
            {"sys_diff_phase", dualpol.sys_diff_phase}
        };
    }

    const std::string metadata_str = metadata.dump();
    const uint32_t metadata_size = static_cast<uint32_t>(metadata_str.size());
    std::vector<uint8_t> out;
    out.reserve(4 + metadata_size + bitmask.size() + values.size());
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(metadata_size >> (8 * i)));
    out.insert(out.end(), metadata_str.begin(), metadata_str.end());
    out.insert(out.end(), bitmask.begin(), bitmask.end());
    out.insert(out.end(), values.begin(), values.end());
    return out;
}

std::vector<EncodedFrame> encode_rda_frames(const RadarFrame& frame, const std::string& station,
                                            const std::string& product, const std::string& timestamp,
                                            bool tilts, bool volume) {
    std::vector<EncodedFrame> out;
    build_rda_grids(frame, product, tilts, volume, [&](const RdaGrid& grid) {
        EncodedFrame f;
        f.volume = grid.volume;
        f.tilt = grid.tilt;
        f.rda = encode_rda_payload(grid, station, product, timestamp, frame.dualpol_meta);
        out.push_back(std::move(f));
        return true;
    });
    return out;
}

} // namespace sci::l2
