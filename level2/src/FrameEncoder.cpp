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

void pack_rda_grid(const std::vector<uint16_t>& grid, std::vector<uint8_t>& bitmask_bytes,
               std::vector<uint8_t>& value_bytes) {
    const size_t n = grid.size();
    size_t nonzero = 0;
    for (size_t c = 0; c < n; ++c) nonzero += grid[c] != 0;
    bitmask_bytes.assign((n + 7) / 8, 0);
    value_bytes.resize(nonzero * 2);
    uint8_t* out = value_bytes.data();
    const uint16_t* g = grid.data();
    for (size_t byte = 0; byte < bitmask_bytes.size(); ++byte) {
        const size_t base = byte * 8;
        const size_t end = std::min(base + 8, n);
        uint8_t bits = 0;
        for (size_t c = base; c < end; ++c) {
            const uint16_t v = g[c];
            if (v == 0) continue;
            bits |= static_cast<uint8_t>(1u << (7 - (c - base)));
            *out++ = static_cast<uint8_t>(v & 0xFF);
            *out++ = static_cast<uint8_t>(v >> 8);
        }
        bitmask_bytes[byte] = bits;
    }
}

namespace {

// The sweep build_rda_grids uses for `tilt` among sweeps [0, sweep_limit).
int select_sweep_in(const RadarFrame& frame, float tilt, size_t sweep_limit) {
    // One sweep per tilt. Split cuts and SAILS repeat an elevation; merging
    // them (the old per-gate max) mixed scan times and biased velocity high.
    // Use the sweep with the most gates of this moment, earliest on ties so
    // it matches the volume timestamp.
    const size_t limit = std::min(sweep_limit, frame.sweeps.size());
    size_t most_bins = 0;
    for (size_t si = 0; si < limit; ++si) {
        const auto& sweep = frame.sweeps[si];
        if (std::abs(sweep.elevation_deg - tilt) <= kTiltMatchDeg) {
            most_bins = std::max(most_bins, sweep.bins.size());
        }
    }
    for (size_t si = 0; si < limit && most_bins > 0; ++si) {
        const auto& sweep = frame.sweeps[si];
        if (std::abs(sweep.elevation_deg - tilt) <= kTiltMatchDeg &&
            sweep.bins.size() * 10 >= most_bins * 9) {
            return static_cast<int>(si);
        }
    }
    return -1;
}

// The sweep as gridded: dealiased for velocity (from the cache when there).
const RadarFrame::Sweep* prepared_sweep(const RadarFrame& frame, int index, bool is_velocity,
                                        DealiasCache* cache, RadarFrame::Sweep& scratch) {
    const RadarFrame::Sweep* sweep = &frame.sweeps[static_cast<size_t>(index)];
    if (!is_velocity) return sweep;
    if (cache) {
        auto it = cache->find(index);
        if (it != cache->end()) return &it->second;
    }
    scratch = *sweep;
    dealias_sweep(scratch, frame.gate_spacing_meters, frame.first_gate_meters);
    if (cache) return &cache->emplace(index, std::move(scratch)).first->second;
    return &scratch;
}

// Grid one sweep at its own resolution; also fill its tilt of the volume
// grid when vol_grid is given.
uint16_t grid_sweep(const RadarFrame& frame, const RadarFrame::Sweep& sweep, const QuantizationParams& params,
                    uint16_t vol_num_gates, std::vector<uint16_t>& grid_2d,
                    std::vector<uint16_t>* vol_grid, size_t tilt_idx, uint16_t vol_num_rays) {
    const uint16_t num_rays = sweep.ray_count > 400 ? 720 : 360;
    const float resolution_factor = num_rays == 720 ? 2.0f : 1.0f;
    grid_2d.assign(static_cast<size_t>(num_rays) * vol_num_gates, 0);

    for (size_t j = 0; j + 2 < sweep.bins.size(); j += 3) {
        const float azimuth = sweep.bins[j];
        const float range = sweep.bins[j + 1];
        const uint16_t val = quantize_value16(sweep.bins[j + 2], params.value_min, params.value_max);

        const long gate_idx = std::lround((range - frame.first_gate_meters) / frame.gate_spacing_meters);
        if (gate_idx < 0 || gate_idx >= static_cast<long>(vol_num_gates)) continue;

        int ray_idx_2d = static_cast<int>(std::floor(azimuth * resolution_factor + 0.01f)) % num_rays;
        if (ray_idx_2d < 0) ray_idx_2d += num_rays;
        grid_2d[static_cast<size_t>(ray_idx_2d) * vol_num_gates + gate_idx] = val;

        if (!vol_grid) continue;
        // Volume rays are 0.5 degree. Index at the sweep's own resolution
        // first (as the tilt grid above does): radial azimuths are beam
        // centres, so a 1-degree radial at about k + 0.5 covers [k, k+1)
        // and fills volume rays 2k and 2k+1. Indexing the 1-degree
        // azimuth at 0.5-degree resolution gave 2k+1 and 2k+2 (half a
        // degree off, and flipping when the centre jittered below k+0.5).
        const int vol_per_ray = vol_num_rays / num_rays;
        const size_t tilt_base = tilt_idx * vol_num_rays * vol_num_gates;
        for (int k = 0; k < vol_per_ray; ++k) {
            const size_t ray_idx_3d = static_cast<size_t>(ray_idx_2d) * vol_per_ray + k;
            (*vol_grid)[tilt_base + ray_idx_3d * vol_num_gates + gate_idx] = val;
        }
    }
    return num_rays;
}

} // namespace

std::vector<TiltPick> pick_tilts(const std::vector<float>& angles, const std::function<size_t(size_t)>& gates) {
    // Repeats of a cut differ by up to about 0.1 degree; neighbouring cuts
    // are at least 0.2 apart.
    constexpr float kSameCutDeg = 0.15f;
    std::vector<int> rescan(angles.size(), -1);  // first sweep of the rescan's cut
    float highest = -90.0f;
    for (size_t i = 0; i < angles.size(); ++i) {
        if (i > 0 && std::abs(angles[i] - angles[i - 1]) <= kSameCutDeg) {
            rescan[i] = rescan[i - 1];
        } else if (angles[i] < highest - kSameCutDeg) {
            for (size_t j = 0; j < i; ++j) {
                if (rescan[j] < 0 && std::abs(angles[i] - angles[j]) <= kSameCutDeg) {
                    rescan[i] = static_cast<int>(i);
                    break;
                }
            }
        }
        highest = std::max(highest, angles[i]);
    }

    // The earliest sweep with nearly the most gates, among those `in` accepts.
    auto best_of = [&](const std::function<bool(size_t)>& in) {
        size_t most = 0;
        for (size_t i = 0; i < angles.size(); ++i) {
            if (in(i)) most = std::max(most, gates(i));
        }
        for (size_t i = 0; i < angles.size() && most > 0; ++i) {
            if (in(i) && gates(i) * 10 >= most * 9) return static_cast<int>(i);
        }
        return -1;
    };

    std::vector<float> own;
    for (size_t i = 0; i < angles.size(); ++i) {
        if (rescan[i] < 0) own.push_back(angles[i]);
    }
    std::sort(own.begin(), own.end());
    std::vector<TiltPick> picks;
    float tilt = -90.0f;
    for (float a : own) {
        if (a - tilt <= kTiltMatchDeg) continue;
        tilt = a;
        const int best = best_of([&](size_t i) { return rescan[i] < 0 && std::abs(angles[i] - tilt) <= kTiltMatchDeg; });
        if (best >= 0) picks.push_back({tilt, best, -1});
    }
    for (size_t start = 0; start < angles.size(); ++start) {
        const int cut = static_cast<int>(start);
        if (rescan[start] != cut) continue;
        const int best = best_of([&](size_t i) { return rescan[i] == cut; });
        if (best >= 0) picks.push_back({angles[start], best, cut});
    }
    return picks;
}

int select_sweep(const RadarFrame& frame, float tilt) {
    return select_sweep_in(frame, tilt, frame.sweeps.size());
}

FrameWriteResult build_rda_grids(const RadarFrame& frame, const std::string& product,
                                 bool save_tilts, bool save_volume,
                                 const std::function<bool(const RdaGrid&)>& sink,
                                 const std::function<bool()>& should_stop,
                                 const RdaBuildOptions& options) {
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

    if (options.rescans && save_tilts) {
        std::vector<float> angles;
        for (const auto& s : frame.sweeps) angles.push_back(s.elevation_deg);
        RdaBuildOptions rest = options;
        rest.rescans = false;
        for (const TiltPick& pick : pick_tilts(angles, [&](size_t i) { return frame.sweeps[i].bins.size(); })) {
            if (is_stopped()) return result;
            if (options.want_tilt && !options.want_tilt(pick.tilt, pick.sweep)) continue;
            std::string time;
            if (pick.rescan_start >= 0) {
                time = frame.sweeps[static_cast<size_t>(pick.rescan_start)].start_time;
                if (time.empty()) continue;  // no usable time in the data
            }
            const bool kept = build_rda_tilt(frame, product, pick.sweep, pick.tilt, [&](const RdaGrid& g) {
                RdaGrid timed = g;
                timed.rescan_time = time;
                return sink(timed);
            }, rest.dealias_cache);
            if (kept) ++result.tilts;
        }
        if (save_volume) result.volume = build_rda_grids(frame, product, false, true, sink, should_stop, rest).volume;
        return result;
    }

    std::vector<uint16_t> vol_grid;
    if (save_volume) vol_grid.assign(total_elements, 0);
    std::vector<uint16_t> grid_2d;
    std::vector<uint8_t> bitmask_bytes;
    std::vector<uint8_t> value_bytes;
    RadarFrame::Sweep scratch;

    for (size_t tilt_idx = 0; tilt_idx < sorted_tilts.size(); ++tilt_idx) {
        if (is_stopped()) break;
        const float tilt = sorted_tilts[tilt_idx];
        const int best = select_sweep(frame, tilt);
        if (best < 0) continue;

        const bool want_tilt = save_tilts && (!options.want_tilt || options.want_tilt(tilt, best));
        if (!want_tilt && !save_volume) continue;

        const RadarFrame::Sweep* sweep = prepared_sweep(frame, best, is_velocity, options.dealias_cache, scratch);
        const uint16_t num_rays = grid_sweep(frame, *sweep, params, vol_num_gates, grid_2d,
                                             save_volume ? &vol_grid : nullptr, tilt_idx, vol_num_rays);

        if (is_stopped()) break;

        if (want_tilt) {
            pack_rda_grid(grid_2d, bitmask_bytes, value_bytes);
            RdaGrid grid;
            grid.tilt = tilt;
            grid.sweep_index = best;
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
        pack_rda_grid(vol_grid, bitmask_bytes, value_bytes);
        std::vector<uint16_t>().swap(vol_grid);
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

bool build_rda_tilt(const RadarFrame& frame, const std::string& product, int sweep_index, float tilt,
                    const std::function<bool(const RdaGrid&)>& sink, DealiasCache* dealias_cache) {
    if (sweep_index < 0 || static_cast<size_t>(sweep_index) >= frame.sweeps.size()) return false;
    const uint16_t vol_num_gates = frame.ngates;
    if (vol_num_gates == 0 || frame.gate_spacing_meters <= 0) return false;
    const auto params = get_quant_params(product);
    RadarFrame::Sweep scratch;
    const RadarFrame::Sweep* sweep =
        prepared_sweep(frame, sweep_index, product == "velocity", dealias_cache, scratch);
    std::vector<uint16_t> grid_2d;
    const uint16_t num_rays = grid_sweep(frame, *sweep, params, vol_num_gates, grid_2d, nullptr, 0, 720);
    std::vector<uint8_t> bitmask_bytes;
    std::vector<uint8_t> value_bytes;
    pack_rda_grid(grid_2d, bitmask_bytes, value_bytes);
    RdaGrid grid;
    grid.tilt = tilt;
    grid.sweep_index = sweep_index;
    grid.num_rays = num_rays;
    grid.num_gates = vol_num_gates;
    grid.gate_spacing = frame.gate_spacing_meters;
    grid.first_gate = frame.first_gate_meters;
    grid.bitmask = &bitmask_bytes;
    grid.values = &value_bytes;
    grid.encoding = ValueEncoding{16, params.value_min, params.value_max};
    return sink(grid);
}

std::string rda_tilt_name(float tilt) {
    // Files are named after the published tilt: 0.527 -> "0.5" (0.5.RDA).
    char text[32];
    std::snprintf(text, sizeof text, "%.1f", static_cast<double>(tilt));
    return text;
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
