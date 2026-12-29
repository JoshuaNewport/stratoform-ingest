#include "sci/l2/StreamingVolume.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <set>

#include <zlib.h>

#include "sci/l2/DecompressionUtils.h"
#include "sci/l2/NEXRAD_Types.h"

namespace sci::l2 {

namespace {

constexpr size_t kVolumeHeaderSize = 24;

// Chain sweep angles into tilts as Level2StreamParser::finish does: sorted,
// a new tilt where the gap to the previous tilt start exceeds kTiltMatchDeg.
std::vector<float> tilt_starts(std::vector<float> angles) {
    std::sort(angles.begin(), angles.end());
    std::vector<float> tilts;
    for (float a : angles) {
        if (tilts.empty() || a - tilts.back() > kTiltMatchDeg) tilts.push_back(a);
    }
    return tilts;
}

std::vector<uint8_t> deflate_fast(const std::vector<uint8_t>& in) {
    uLongf len = compressBound(static_cast<uLong>(in.size()));
    std::vector<uint8_t> out(len);
    if (compress2(out.data(), &len, in.data(), static_cast<uLong>(in.size()), 1) != Z_OK) return in;
    out.resize(len);
    out.shrink_to_fit();
    return out;
}

} // namespace

std::vector<uint8_t> StreamingVolume::PackedSweep::bitmask() const {
    std::vector<uint8_t> out(bitmask_size);
    uLongf len = static_cast<uLongf>(bitmask_size);
    if (bitmask_z.size() == bitmask_size ||
        uncompress(out.data(), &len, bitmask_z.data(), static_cast<uLong>(bitmask_z.size())) != Z_OK ||
        len != bitmask_size) {
        return bitmask_z;  // stored raw
    }
    return out;
}

StreamingVolume::StreamingVolume(const std::string& station, const std::string& timestamp,
                                 const std::vector<std::string>& products, bool save_tilts, bool save_volume)
    : products_(products),
      station_(station),
      timestamp_(timestamp),
      save_tilts_(save_tilts),
      save_volume_(save_volume),
      parser_(std::make_unique<Level2StreamParser>(station, timestamp, products)) {
    for (const auto& p : products_) state_[p];
}

StreamingVolume::~StreamingVolume() = default;

std::string StreamingVolume::station() const { return station_; }
std::string StreamingVolume::timestamp() const { return timestamp_; }

bool StreamingVolume::add_chunk(const uint8_t* data, size_t size, bool first, bool last) {
    if (failed_ || finished_) return false;
    bytes_in_ += size;
    scratch_.clear();
    const uint8_t* records = data;
    size_t records_size = size;
    if (first) {
        if (size < kVolumeHeaderSize || (std::memcmp(data, "AR2V", 4) != 0 && std::memcmp(data, "ARCHIVE2", 8) != 0)) {
            failed_ = true;
            return false;
        }
        scratch_.assign(data, data + kVolumeHeaderSize);
        records += kVolumeHeaderSize;
        records_size -= kVolumeHeaderSize;
    }
    size_t found = 0;
    const long decoded = RadarDecompression::decompress_ldm_records(records, records_size, scratch_, &found);
    if (decoded <= 0 || static_cast<size_t>(decoded) != found) {
        failed_ = true;
        return false;
    }
    parser_->append_and_parse(scratch_.data(), scratch_.size(), last);
    std::vector<uint8_t>().swap(scratch_);
    process_complete_sweeps();
    if (last) finish_volume();
    return true;
}

void StreamingVolume::process_complete_sweeps() {
    const int complete = parser_->complete_sweeps();
    if (complete <= processed_sweeps_) return;
    for (int i = processed_sweeps_; i < complete; ++i) {
        sweep_elevations_.push_back(parser_->sweep_elevation(i));
        for (const auto& product : products_) {
            RadarFrame* frame = parser_->mutable_frame(product);
            if (!frame || static_cast<size_t>(i) >= frame->sweeps.size()) continue;
            RadarFrame::Sweep& sweep = frame->sweeps[static_cast<size_t>(i)];
            if (!sweep.bins.empty() && frame->ngates > 0 && frame->gate_spacing_meters > 0) {
                PackedSweep packed;
                packed.bin_count = sweep.bins.size();
                build_rda_tilt(*frame, product, i, 0.0f, [&](const RdaGrid& g) {
                    packed.num_rays = g.num_rays;
                    packed.bitmask_size = g.bitmask->size();
                    packed.bitmask_z = deflate_fast(*g.bitmask);
                    packed.values = *g.values;
                    return true;
                });
                grid_bytes_ += packed.bitmask_z.size() + packed.values.size();
                state_[product].grids.emplace(i, std::move(packed));
            }
            // The packed grid is all that is used from here on.
            std::vector<float>().swap(sweep.bins);
        }
    }
    processed_sweeps_ = complete;
    if (!save_tilts_) return;
    for (const auto& product : products_) {
        const RadarFrame* frame = parser_->mutable_frame(product);
        if (frame) publish_ready_tilts(product, state_[product], *frame);
    }
}

int StreamingVolume::select(const ProductState& state, float tilt, size_t sweep_limit) const {
    // Same rule as select_sweep() in FrameEncoder.cpp, on the gate counts
    // kept for each sweep.
    const size_t limit = std::min(sweep_limit, sweep_elevations_.size());
    auto count_of = [&](size_t si) -> size_t {
        auto it = state.grids.find(static_cast<int>(si));
        return it == state.grids.end() ? 0 : it->second.bin_count;
    };
    size_t most_bins = 0;
    for (size_t si = 0; si < limit; ++si) {
        if (std::abs(sweep_elevations_[si] - tilt) <= kTiltMatchDeg) most_bins = std::max(most_bins, count_of(si));
    }
    for (size_t si = 0; si < limit && most_bins > 0; ++si) {
        if (std::abs(sweep_elevations_[si] - tilt) <= kTiltMatchDeg && count_of(si) * 10 >= most_bins * 9) {
            return static_cast<int>(si);
        }
    }
    return -1;
}

StreamedFrame StreamingVolume::tilt_frame(const std::string& product, const RadarFrame& frame,
                                          const PackedSweep& grid, float tilt, int sweep_index) {
    const auto params = get_quant_params(product);
    const std::vector<uint8_t> bitmask = grid.bitmask();
    RdaGrid g;
    g.tilt = tilt;
    g.sweep_index = sweep_index;
    g.num_rays = grid.num_rays;
    g.num_gates = static_cast<uint16_t>(frame.ngates);
    g.gate_spacing = frame.gate_spacing_meters;
    g.first_gate = frame.first_gate_meters;
    g.bitmask = &bitmask;
    g.values = &grid.values;
    g.encoding = ValueEncoding{16, params.value_min, params.value_max};
    StreamedFrame out;
    out.product = product;
    out.name = rda_tilt_name(tilt);
    out.payload = encode_rda_payload(g, station_, product, timestamp_, frame.dualpol_meta);
    return out;
}

void StreamingVolume::publish_ready_tilts(const std::string& product, ProductState& state, const RadarFrame& frame) {
    if (frame.ngates <= 0 || frame.gate_spacing_meters <= 0) return;
    // Tilts of the sweeps complete so far, each with the sweep build_rda_grids
    // would pick among them. A later name collision overwrites, as on disk.
    std::map<std::string, std::pair<float, int>> chosen;
    for (float tilt : tilt_starts(sweep_elevations_)) {
        const int best = select(state, tilt, sweep_elevations_.size());
        if (best >= 0) chosen[rda_tilt_name(tilt)] = {tilt, best};
    }
    for (const auto& [name, pick] : chosen) {
        Published& pub = state.published[name];
        if (pub.sweep_index == pick.second && pub.sys_diff_refl == frame.dualpol_meta.sys_diff_refl &&
            pub.sys_diff_phase == frame.dualpol_meta.sys_diff_phase) {
            continue;
        }
        ready_.push_back(tilt_frame(product, frame, state.grids.at(pick.second), pick.first, pick.second));
        pub.sweep_index = pick.second;
        pub.sys_diff_refl = frame.dualpol_meta.sys_diff_refl;
        pub.sys_diff_phase = frame.dualpol_meta.sys_diff_phase;
    }
}

void StreamingVolume::finish_volume() {
    process_complete_sweeps();
    finished_frames_ = parser_->finish(false);
    finished_ = true;

    for (const auto& product : products_) {
        ProductState& state = state_[product];
        auto fit = finished_frames_.find(product);
        std::set<std::string> final_names;
        if (fit != finished_frames_.end() && fit->second && !fit->second->available_tilts.empty()) {
            const RadarFrame& frame = *fit->second;
            std::vector<float> sorted_tilts = frame.available_tilts;
            std::sort(sorted_tilts.begin(), sorted_tilts.end());
            const uint16_t vol_num_rays = 720;
            const uint16_t vol_num_gates = static_cast<uint16_t>(frame.ngates);
            const size_t total = static_cast<size_t>(sorted_tilts.size()) * vol_num_rays * vol_num_gates;
            if (vol_num_gates > 0 && frame.gate_spacing_meters > 0 && total <= 100000000) {
                std::map<std::string, std::pair<float, int>> chosen;
                std::vector<uint16_t> vol_grid;
                if (save_volume_) vol_grid.assign(total, 0);
                for (size_t tilt_idx = 0; tilt_idx < sorted_tilts.size(); ++tilt_idx) {
                    const float tilt = sorted_tilts[tilt_idx];
                    const int best = select(state, tilt, sweep_elevations_.size());
                    if (best < 0) continue;
                    chosen[rda_tilt_name(tilt)] = {tilt, best};
                    if (!save_volume_) continue;
                    // Expand the packed tilt grid into this tilt of the volume
                    // (0.5-degree rays; a 1-degree ray fills two).
                    const PackedSweep& g = state.grids.at(best);
                    const std::vector<uint8_t> g_bitmask = g.bitmask();
                    const int vol_per_ray = vol_num_rays / g.num_rays;
                    const size_t tilt_base = tilt_idx * vol_num_rays * vol_num_gates;
                    const size_t cells = static_cast<size_t>(g.num_rays) * vol_num_gates;
                    size_t v = 0;
                    for (size_t c = 0; c < cells; ++c) {
                        if (!(g_bitmask[c / 8] & (1u << (7 - c % 8)))) continue;
                        const uint16_t val = static_cast<uint16_t>(g.values[v] | (g.values[v + 1] << 8));
                        v += 2;
                        const size_t ray = c / vol_num_gates;
                        const size_t gate = c % vol_num_gates;
                        for (int k = 0; k < vol_per_ray; ++k) {
                            vol_grid[tilt_base + (ray * vol_per_ray + k) * vol_num_gates + gate] = val;
                        }
                    }
                }
                if (save_tilts_) {
                    for (const auto& [name, pick] : chosen) {
                        final_names.insert(name);
                        auto pub = state.published.find(name);
                        if (pub != state.published.end() && pub->second.sweep_index == pick.second &&
                            pub->second.sys_diff_refl == frame.dualpol_meta.sys_diff_refl &&
                            pub->second.sys_diff_phase == frame.dualpol_meta.sys_diff_phase) {
                            continue;
                        }
                        ready_.push_back(tilt_frame(product, frame, state.grids.at(pick.second), pick.first, pick.second));
                    }
                }
                if (save_volume_) {
                    std::vector<uint8_t> bitmask, values;
                    pack_rda_grid(vol_grid, bitmask, values);
                    std::vector<uint16_t>().swap(vol_grid);
                    if (!values.empty()) {
                        const auto params = get_quant_params(product);
                        RdaGrid g;
                        g.volume = true;
                        g.tilts = &sorted_tilts;
                        g.num_rays = vol_num_rays;
                        g.num_gates = vol_num_gates;
                        g.gate_spacing = frame.gate_spacing_meters;
                        g.first_gate = frame.first_gate_meters;
                        g.bitmask = &bitmask;
                        g.values = &values;
                        g.encoding = ValueEncoding{16, params.value_min, params.value_max};
                        StreamedFrame out;
                        out.product = product;
                        out.volume = true;
                        out.name = "volumetric";
                        out.payload = encode_rda_payload(g, station_, product, timestamp_, frame.dualpol_meta);
                        ready_.push_back(std::move(out));
                    }
                }
            }
        }
        for (const auto& [name, pub] : state.published) {
            if (!final_names.count(name)) stale_.emplace_back(product, name);
        }
        state.grids.clear();
    }
    grid_bytes_ = 0;
    finished_frames_.clear();
}

std::vector<StreamedFrame> StreamingVolume::take_frames() {
    std::vector<StreamedFrame> out;
    out.swap(ready_);
    return out;
}

std::vector<std::pair<std::string, std::string>> StreamingVolume::take_stale_tilts() {
    std::vector<std::pair<std::string, std::string>> out;
    out.swap(stale_);
    return out;
}

} // namespace sci::l2
