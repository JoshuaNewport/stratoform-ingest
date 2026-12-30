#include "sci/l2/RadarParser.h"
#include "sci/l2/Level2StreamParser.h"
#include "sci/l2/RadarFrame.h"
#include "sci/l2/DecompressionUtils.h"
#include "sci/l2/VolumetricGenerator.h"
#include "sci/l2/NEXRAD_Types.h"
#include "sci/l2/ByteReader.h"
#include "sci/l2/MessageSegmenter.h"
#include <iostream>
#include <vector>
#include <string>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>

namespace sci::l2 {

namespace {

constexpr bool VERBOSE_LOGGING = false;
// Moments are kept at their native resolution. Rounding to 0.1 here used to
// collapse correlation coefficient (0.97 -> 1.0) and coarsen ZDR.
constexpr bool QUANTIZE_VALUES_DEFAULT = false;

using nexrad::read_be;
using nexrad::read_be_float;
using nexrad::read_le;

float quantize_value_internal(float value, bool quantize) {
    if (!quantize) return value;
    return std::round(value * 10.0f) * 0.1f;
}

uint8_t get_moment_type(const std::string& product_type) {
    if (product_type == "reflectivity") return 1;
    if (product_type == "velocity") return 2;
    if (product_type == "spectrum_width") return 3;
    if (product_type == "differential_reflectivity") return 4;
    if (product_type == "differential_phase") return 5;
    if (product_type == "cross_correlation_ratio" || product_type == "correlation_coefficient") return 6;
    return 1;
}

float group_elevation(float elevation) {
    // Round to nearest 0.1 degree for grouping radials into sweeps
    return std::round(elevation * 10.0f) / 10.0f;
}

std::string format_timestamp(uint32_t julian_day, uint32_t ms) {
    // NEXRAD Julian dates are 1-based (1970-01-01 is day 1). A corrupt header
    // can hold any 32-bit value: reject dates past 2200 or a time past the
    // end of the day instead of overflowing.
    if (julian_day == 0 || julian_day > 84000 || ms > 86400000u) return {};
    const time_t seconds = static_cast<time_t>(julian_day - 1) * 86400 + static_cast<time_t>(ms / 1000);
    struct tm tm_info;
    gmtime_r(&seconds, &tm_info);
    
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y%m%d_%H%M%S", &tm_info);
    return std::string(buffer);
}

} // anonymous namespace

Level2StreamParser::Level2StreamParser(const std::string& station_hint, const std::string& timestamp_hint,
                                       const std::vector<std::string>& product_types)
    : segmenter_(std::make_unique<nexrad::MessageSegmenter>()),
      elevation_ray_counts_(std::make_shared<std::unordered_map<int, int>>()) {
    for (const auto& pt : product_types) {
        auto frame = std::make_unique<RadarFrame>();
        frame->station = station_hint;
        frame->timestamp = timestamp_hint;
        frame->product_type = pt;
        product_to_moment_[pt] = get_moment_type(pt);
        frames_[pt] = std::move(frame);
    }
}

Level2StreamParser::~Level2StreamParser() = default;

void Level2StreamParser::read_volume_header(const uint8_t* data, size_t size) {
    header_read_ = true;
    // Station and time from the volume header, read after decompression
    // (a gzip or bzip2 file's first bytes are not the header). The hints
    // stay when the header is missing or implausible.
    if (size >= 24 && (std::memcmp(data, "ARCHIVE2", 8) == 0 || std::memcmp(data, "AR2V", 4) == 0)) {
        const nexrad::VolumeHeader* vol_header = reinterpret_cast<const nexrad::VolumeHeader*>(data);
        char id[5] = {0};
        std::memcpy(id, vol_header->radar_id, 4);
        const bool id_ok = std::all_of(id, id + 4, [](char c) { return std::isalnum(static_cast<unsigned char>(c)); });
        const uint32_t julian_date = read_be<uint32_t>(reinterpret_cast<const uint8_t*>(&vol_header->julian_date));
        const uint32_t ms = read_be<uint32_t>(reinterpret_cast<const uint8_t*>(&vol_header->milliseconds));
        const std::string actual_timestamp = format_timestamp(julian_date, ms);
        for (auto& pair : frames_) {
            if (id_ok) pair.second->station = id;
            if (!actual_timestamp.empty()) pair.second->timestamp = actual_timestamp;
        }
        offset_ = 24;
        is_archive2_ = true;
    }
}

void Level2StreamParser::parse(const uint8_t* data, size_t size, bool final) {
    if (!header_read_) {
        if (size < 24 && !final) return;
        read_volume_header(data, size);
    }
    parse_messages(data, size, final);
    if (final) complete_sweeps_ = current_sweep_idx_ + 1;
}

void Level2StreamParser::append_and_parse(const uint8_t* data, size_t size, bool final) {
    if (size > 0) buffer_.insert(buffer_.end(), data, data + size);
    parse(buffer_.data(), buffer_.size(), final);
    // Drop what has been parsed; the next call continues at buffer_[0].
    const size_t used = std::min(offset_, buffer_.size());
    buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(used));
    base_ += used;
    offset_ -= used;
    if (final) std::vector<uint8_t>().swap(buffer_);
}

float Level2StreamParser::sweep_elevation(int sweep_index) const {
    if (sweep_index < 0 || static_cast<size_t>(sweep_index) >= sweep_elevations_.size() ||
        sweep_elevations_[sweep_index].empty()) {
        for (const auto& pair : frames_) {
            if (static_cast<size_t>(sweep_index) < pair.second->sweeps.size())
                return pair.second->sweeps[sweep_index].elevation_deg;
        }
        return 0.0f;
    }
    std::vector<float> elevs = sweep_elevations_[sweep_index];
    std::nth_element(elevs.begin(), elevs.begin() + elevs.size() / 2, elevs.end());
    return elevs[elevs.size() / 2];
}

void Level2StreamParser::parse_messages(const uint8_t* data, size_t size, bool final) {
    auto plausible_header = [&](size_t at) {
        if (at + sizeof(nexrad::MessageHeader) > size) return false;
        const nexrad::MessageHeader* h = reinterpret_cast<const nexrad::MessageHeader*>(data + at);
        uint16_t size_hw = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&h->size));
        uint16_t julian = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&h->julian_date));
        return h->type > 0 && h->type <= 32 && size_hw >= 8 && size_hw < 32768 && julian > 10000;
    };

    while (offset_ + sizeof(nexrad::MessageHeader) <= size && message_count_ < 200000) {
        const size_t iter_start = offset_;
        size_t msg_header_offset = offset_;
        bool found_header = false;
        // Archive II messages follow each other exactly: a 12-byte CTM
        // prefix, then the header. Try that position before any scanning:
        // skipping zero bytes first would also eat a header whose size
        // field starts with 0x00 and lose sync for dozens of radials.
        if (is_archive2_ && plausible_header(offset_ + 12)) {
            msg_header_offset = offset_ + 12;
            found_header = true;
        }
        // Not final: a resync below may scan up to 4 KB ahead, so wait
        // for those bytes rather than decide on a partial view.
        if (!found_header && !final && offset_ + 12 + 4096 + sizeof(nexrad::MessageHeader) > size) {
            offset_ = iter_start;
            return;
        }
        if (!found_header && is_archive2_) {
            while (offset_ < size && data[offset_] == 0) offset_++;
            msg_header_offset = offset_;
        }
        if (offset_ + sizeof(nexrad::MessageHeader) > size) break;

        if (!found_header) for (size_t skip : { 0UL, 12UL }) {
            if (offset_ + skip + sizeof(nexrad::MessageHeader) > size) continue;
            const nexrad::MessageHeader* test_hdr = reinterpret_cast<const nexrad::MessageHeader*>(data + offset_ + skip);
            uint8_t type = test_hdr->type;
            uint16_t size_hw = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&test_hdr->size));
            uint16_t julian = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&test_hdr->julian_date));
            if (type > 0 && type <= 32 && size_hw >= 8 && size_hw < 32768 && julian > 10000) {
                msg_header_offset = offset_ + skip;
                found_header = true;
                break;
            }
        }

        if (!found_header && is_archive2_) {
            for (size_t skip = 1; skip <= 4096; ++skip) {
                if (offset_ + skip + sizeof(nexrad::MessageHeader) > size) break;
                const nexrad::MessageHeader* test_hdr = reinterpret_cast<const nexrad::MessageHeader*>(data + offset_ + skip);
                if (test_hdr->type > 0 && test_hdr->type <= 32) {
                     uint16_t size_hw = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&test_hdr->size));
                     uint16_t julian = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&test_hdr->julian_date));
                     if (size_hw >= 8 && size_hw < 32768 && julian > 10000) {
                         msg_header_offset = offset_ + skip;
                         found_header = true;
                         break;
                     }
                }
            }
        }

        if (!found_header) {
            offset_++;
            continue;
        }

        const nexrad::MessageHeader* msg_header = reinterpret_cast<const nexrad::MessageHeader*>(data + msg_header_offset);
        uint8_t type = msg_header->type;
        uint16_t msg_size_halfwords = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&msg_header->size));
        size_t message_size_bytes = static_cast<size_t>(msg_size_halfwords) * 2;
        
        if (!final && message_size_bytes >= sizeof(nexrad::MessageHeader) &&
            msg_header_offset + message_size_bytes > size) {
            offset_ = iter_start;  // rest of the message is in the next chunk
            return;
        }
        if (message_size_bytes < sizeof(nexrad::MessageHeader) || msg_header_offset + message_size_bytes > size) {
            offset_ = msg_header_offset + 1;
            continue;
        }

        const uint8_t* msg_data_start_seg = data + msg_header_offset + sizeof(nexrad::MessageHeader);
        size_t msg_data_size_seg = message_size_bytes - sizeof(nexrad::MessageHeader);

        nexrad::MessageSegmenter::SegmentedMessage complete_msg;
        if (!segmenter_->add_segment(*msg_header, msg_data_start_seg, msg_data_size_seg, complete_msg)) {
            message_count_++;
            offset_ = msg_header_offset + message_size_bytes;
            if (is_archive2_ && message_size_bytes < 2420 && type != 31 && type != 29) {
                offset_ = msg_header_offset + (2432 - 12);
            }
            continue;
        }

        const uint8_t* payload_ptr = complete_msg.data.data();
        size_t payload_size = complete_msg.data.size();
        uint8_t effective_type = complete_msg.type;
        
        offset_ = msg_header_offset + message_size_bytes;
        if (is_archive2_ && message_size_bytes < 2420 && type != 31 && type != 29) {
            offset_ = msg_header_offset + (2432 - 12);
        }
        
        if (effective_type == 1) { // Legacy Digital Radar Data (before Build 10, 2008)
            // ICD 2620002 Table III: a fixed 100-byte data header, then
            // 8-bit moments at byte offsets from the start of that header.
            if (payload_size < 100) { message_count_++; continue; }
            const float azimuth = static_cast<float>(read_be<uint16_t>(payload_ptr + 8)) * (180.0f / 32768.0f);
            const uint16_t radial_status = read_be<uint16_t>(payload_ptr + 12);
            const float elevation = static_cast<float>(read_be<uint16_t>(payload_ptr + 14)) * (180.0f / 32768.0f);
            const uint16_t elev_num = read_be<uint16_t>(payload_ptr + 16);
            if (azimuth < -0.1f || azimuth > 360.1f || elevation < -5.0f || elevation > 90.0f) { message_count_++; continue; }

            const bool is_new_sweep = (radial_status == nexrad::STATUS_START_ELEVATION ||
                                       radial_status == nexrad::STATUS_START_VOLUME ||
                                       (elev_num != current_elev_num_ && current_sweep_idx_ >= 0) ||
                                       current_sweep_idx_ == -1);
            if (is_new_sweep) {
                complete_sweeps_ = current_sweep_idx_ + 1;
                current_sweep_idx_++;
                current_sweep_elevation_ = elevation;
                current_elev_num_ = static_cast<uint8_t>(elev_num);
                const std::string start_time =
                    format_timestamp(read_be<uint16_t>(payload_ptr + 4), read_be<uint32_t>(payload_ptr));
                for (auto& pair : frames_) {
                    RadarFrame::Sweep sweep;
                    sweep.index = current_sweep_idx_;
                    sweep.elevation_deg = elevation;
                    sweep.elevation_num = static_cast<uint8_t>(elev_num);
                    sweep.start_time = start_time;
                    pair.second->sweeps.push_back(std::move(sweep));
                }
            }
            if (elevation < min_elevation_) min_elevation_ = elevation;
            if (sweep_elevations_.size() <= static_cast<size_t>(current_sweep_idx_)) sweep_elevations_.resize(current_sweep_idx_ + 1);
            sweep_elevations_[current_sweep_idx_].push_back(elevation);
            const int active_key = RadarFrame::get_tilt_key(current_sweep_elevation_);
            (*elevation_ray_counts_)[active_key]++;

            const float unambiguous_m = static_cast<float>(read_be<uint16_t>(payload_ptr + 6)) * 100.0f;
            const float sur_first = static_cast<float>(read_be<int16_t>(payload_ptr + 18));
            const float dop_first = static_cast<float>(read_be<int16_t>(payload_ptr + 20));
            const float sur_step = static_cast<float>(read_be<uint16_t>(payload_ptr + 22));
            const float dop_step = static_cast<float>(read_be<uint16_t>(payload_ptr + 24));
            const uint16_t sur_n = read_be<uint16_t>(payload_ptr + 26);
            const uint16_t dop_n = read_be<uint16_t>(payload_ptr + 28);
            const uint16_t ref_ptr = read_be<uint16_t>(payload_ptr + 36);
            const uint16_t vel_ptr = read_be<uint16_t>(payload_ptr + 38);
            const uint16_t sw_ptr = read_be<uint16_t>(payload_ptr + 40);
            const uint16_t vel_res = read_be<uint16_t>(payload_ptr + 42);  // 2: 0.5 m/s, 4: 1 m/s
            const float nyquist = static_cast<float>(read_be<uint16_t>(payload_ptr + 60)) * 0.01f;

            for (auto& pair : frames_) {
                auto& frame = *pair.second;
                if (static_cast<size_t>(current_sweep_idx_) >= frame.sweeps.size()) continue;
                auto& sweep = frame.sweeps[current_sweep_idx_];
                sweep.ray_count++;

                const uint8_t tm = product_to_moment_[pair.first];
                uint16_t ptr = 0, n = 0;
                float first = 0.0f, step = 0.0f, scale = 0.5f, base = 129.0f;
                if (tm == 1) { ptr = ref_ptr; n = sur_n; first = sur_first; step = sur_step; base = 66.0f; }
                else if (tm == 2) { ptr = vel_ptr; n = dop_n; first = dop_first; step = dop_step; if (vel_res == 4) scale = 1.0f; }
                else if (tm == 3) { ptr = sw_ptr; n = dop_n; first = dop_first; step = dop_step; }
                if (ptr == 0 || n == 0 || step <= 0.0f || static_cast<size_t>(ptr) + n > payload_size) continue;

                if (unambiguous_m > 0) {
                    frame.unambiguous_range_meters = unambiguous_m;
                    frame.max_range_meters = std::max(frame.max_range_meters, unambiguous_m);
                }
                if ((tm == 2 || tm == 3) && nyquist > 0) {
                    frame.nyquist_velocity[active_key] = nyquist;
                    sweep.nyquist_velocity = nyquist;
                }
                if (frame.ngates == 0 && n > 10) {
                    frame.ngates = (n + DOWNSAMPLE_GATES - 1) / DOWNSAMPLE_GATES;
                    frame.gate_spacing_meters = step * DOWNSAMPLE_GATES;
                    frame.range_spacing_meters = step * DOWNSAMPLE_GATES;
                    frame.first_gate_meters = first;
                }
                if (sweep.bins.empty()) sweep.bins.reserve(static_cast<size_t>(n) * 3);

                const uint8_t* gate_data = payload_ptr + ptr;
                for (uint16_t g = 0; g < n; g += DOWNSAMPLE_GATES) {
                    const uint8_t raw = gate_data[g];
                    if (raw <= 1) continue;  // 0: below threshold, 1: range folded
                    float value = (static_cast<float>(raw) - base) * scale;
                    if (tm == 1 && value < -32.0f) continue;
                    value = quantize_value_internal(value, QUANTIZE_VALUES_DEFAULT);
                    sweep.bins.push_back(azimuth);
                    sweep.bins.push_back(first + static_cast<float>(g) * step);
                    sweep.bins.push_back(value);
                }
            }
            radial_count_++;
        } else if (effective_type == 31) { // Generic Digital Radar Data
            if (payload_size < sizeof(nexrad::Message31Header)) { message_count_++; continue; }
            auto m31_opt = nexrad::safe_read_struct<nexrad::Message31Header>(payload_ptr, payload_size, 0, "Message31Header");
            if (!m31_opt) { message_count_++; continue; }
            const nexrad::Message31Header* m31 = *m31_opt;
            
            uint16_t block_count = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&m31->block_count));
            if (block_count == 0 || block_count > 10) { message_count_++; continue; }

            // Bounds check for variable-length block_pointers array
            if (payload_size < sizeof(nexrad::Message31Header) + (block_count > 10 ? (block_count - 10) : 0) * sizeof(uint32_t)) {
                message_count_++;
                continue;
            }

            float azimuth = read_be_float(reinterpret_cast<const uint8_t*>(&m31->azimuth_angle));
            float elevation = read_be_float(reinterpret_cast<const uint8_t*>(&m31->elev_angle));
            if (azimuth < -0.1f || azimuth > 360.1f || elevation < -5.0f || elevation > 90.0f) { message_count_++; continue; }

            uint8_t radial_status = m31->radial_status;
            uint8_t elev_num = m31->elev_number;

            bool is_new_sweep = (radial_status == nexrad::STATUS_START_ELEVATION || 
                                 radial_status == nexrad::STATUS_START_VOLUME ||
                                 radial_status == nexrad::STATUS_START_ELEVATION_SEGMENTED ||
                                 (elev_num != current_elev_num_ && current_sweep_idx_ >= 0) ||
                                 current_sweep_idx_ == -1);

            if (is_new_sweep) {
                complete_sweeps_ = current_sweep_idx_ + 1;
                current_sweep_idx_++;
                current_elev_num_ = elev_num;
                current_sweep_elevation_ = elevation;
                const std::string start_time =
                    format_timestamp(read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&m31->collection_date)),
                                     read_be<uint32_t>(reinterpret_cast<const uint8_t*>(&m31->collection_time)));
                if (radial_status == nexrad::STATUS_START_VOLUME) segmenter_->clear();
                for (auto& pair : frames_) {
                    RadarFrame::Sweep sweep;
                    sweep.index = current_sweep_idx_;
                    sweep.elevation_num = elev_num;
                    sweep.start_time = start_time;
                    sweep.elevation_deg = elevation;
                    // No reservation here: a cut carries only some moments
                    // (surveillance: REF/ZDR/PHI/RHO, Doppler: VEL/SW), and
                    // the first gate data of a moment reserves its size.
                    pair.second->sweeps.push_back(std::move(sweep));
                }
            }

            if (current_sweep_idx_ >= 0) {
                if (elevation < min_elevation_) min_elevation_ = elevation;
                if (sweep_elevations_.size() <= static_cast<size_t>(current_sweep_idx_)) sweep_elevations_.resize(current_sweep_idx_ + 1);
                sweep_elevations_[current_sweep_idx_].push_back(elevation);
                int active_key = RadarFrame::get_tilt_key(current_sweep_elevation_);
                (*elevation_ray_counts_)[active_key]++;
                
                for (auto& pair : frames_) {
                    if (static_cast<size_t>(current_sweep_idx_) >= pair.second->sweeps.size()) {
                        if (VERBOSE_LOGGING) std::cerr << "⚠️  Message 31: Sweep index " << current_sweep_idx_ << " out of bounds (size: " << pair.second->sweeps.size() << ")" << std::endl;
                        continue;
                    }
                    pair.second->sweeps[current_sweep_idx_].ray_count++;
                }

                for (uint16_t b = 0; b < block_count; ++b) {
                    uint32_t b_off = read_be<uint32_t>(reinterpret_cast<const uint8_t*>(&m31->block_pointers[b]));
                    if (!nexrad::safe_pointer_dereference(b_off, sizeof(nexrad::DataBlock_Header), payload_size, "DBH")) continue;
                    const nexrad::DataBlock_Header* block_hdr = reinterpret_cast<const nexrad::DataBlock_Header*>(payload_ptr + b_off);
                    
                    if (strncmp(block_hdr->name, "VOL", 3) == 0) {
                        auto vol_opt = nexrad::safe_read_struct<nexrad::DataBlock_Volume>(payload_ptr, payload_size, b_off, "DBV");
                        if (vol_opt) {
                            const nexrad::DataBlock_Volume* vol = *vol_opt;
                            uint16_t vcp = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&vol->vcp_number));
                            float sys_dr = nexrad::read_be_float(reinterpret_cast<const uint8_t*>(&vol->sys_diff_refl));
                            float sys_dp = nexrad::read_be_float(reinterpret_cast<const uint8_t*>(&vol->sys_diff_phase));
                            float lat = read_be_float(reinterpret_cast<const uint8_t*>(&vol->lat));
                            float lon = read_be_float(reinterpret_cast<const uint8_t*>(&vol->lon));
                            int16_t site_h = read_be<int16_t>(reinterpret_cast<const uint8_t*>(&vol->site_height));
                            uint16_t feed_h = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&vol->feedhorn_height));
                            
                            for (auto& pair : frames_) {
                                pair.second->vcp_number = vcp;
                                pair.second->dualpol_meta.sys_diff_refl = sys_dr;
                                pair.second->dualpol_meta.sys_diff_phase = sys_dp;
                                pair.second->radar_lat = static_cast<double>(lat);
                                pair.second->radar_lon = static_cast<double>(lon);
                                pair.second->radar_height_asl_meters = static_cast<float>(site_h) + static_cast<float>(feed_h);
                            }
                        }
                    } else if (strncmp(block_hdr->name, "RAD", 3) == 0) {
                        auto rad_opt = nexrad::safe_read_struct<nexrad::DataBlock_Radial>(payload_ptr, payload_size, b_off, "DBR");
                        if (rad_opt) {
                            float nyq = static_cast<float>(read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&(*rad_opt)->nyquist_velocity))) * 0.01f;
                            uint16_t ur = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&(*rad_opt)->unambiguous_range));
                            for (auto& pair : frames_) {
                                auto& f = *pair.second;
                                if (static_cast<size_t>(current_sweep_idx_) < f.sweeps.size()) {
                                    if (nyq > 0) { f.nyquist_velocity[active_key] = nyq; f.sweeps[current_sweep_idx_].nyquist_velocity = nyq; }
                                }
                                if (ur > 0) { f.unambiguous_range_meters = static_cast<float>(ur) * 100.0f; f.max_range_meters = std::max(f.max_range_meters, f.unambiguous_range_meters); }
                            }
                        }
                    } else if (block_hdr->type == 'D') {
                        auto moment_opt = nexrad::safe_read_struct<nexrad::DataBlock_Moment>(payload_ptr, payload_size, b_off, "DBM");
                        if (!moment_opt) continue;
                        const nexrad::DataBlock_Moment* moment = *moment_opt;
                        char dname[4] = {0}; std::memcpy(dname, moment->name, 3);
                        
                        uint16_t ng = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&moment->num_gates));
                        float fg = static_cast<float>(read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&moment->first_gate)));
                        float gs = static_cast<float>(read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&moment->gate_spacing)));
                        float sc = read_be_float(reinterpret_cast<const uint8_t*>(&moment->scale));
                        float ov = read_be_float(reinterpret_cast<const uint8_t*>(&moment->offset));
                        uint16_t ws = read_be<uint16_t>(reinterpret_cast<const uint8_t*>(&moment->data_word_size));
                        if (ws == 0) ws = 8;
                        if (ng == 0 || ng > 8000 || gs == 0 || (ws != 8 && ws != 16)) continue;
                        
                        size_t dsize = static_cast<size_t>(ng) * (ws / 8);
                        if (b_off + sizeof(nexrad::DataBlock_Moment) + dsize > payload_size) continue;
                        const uint8_t* gdata = payload_ptr + b_off + sizeof(nexrad::DataBlock_Moment);

                        for (auto& pair : frames_) {
                            uint8_t tm = product_to_moment_[pair.first];
                            bool is_target = false;
                            if (tm == 1 && strncmp(dname, "REF", 3) == 0) is_target = true;
                            else if (tm == 2 && strncmp(dname, "VEL", 3) == 0) is_target = true;
                            else if (tm == 3 && strncmp(dname, "SW", 2) == 0) is_target = true;
                            else if (tm == 4 && strncmp(dname, "ZDR", 3) == 0) is_target = true;
                            else if (tm == 5 && strncmp(dname, "PHI", 3) == 0) is_target = true;
                            else if (tm == 6 && strncmp(dname, "RHO", 3) == 0) is_target = true;
                            
                            if (!is_target) continue;
                            auto& f = *pair.second;
                            if (static_cast<size_t>(current_sweep_idx_) >= f.sweeps.size()) {
                                if (VERBOSE_LOGGING) std::cerr << "⚠️  Moment block: Sweep index " << current_sweep_idx_ << " out of bounds (size: " << f.sweeps.size() << ")" << std::endl;
                                continue;
                            }
                            
                            if (f.ngates == 0 && ng > 10) { 
                                f.ngates = (ng + DOWNSAMPLE_GATES - 1) / DOWNSAMPLE_GATES; 
                                f.gate_spacing_meters = gs * DOWNSAMPLE_GATES; 
                                f.range_spacing_meters = gs * DOWNSAMPLE_GATES; 
                                f.first_gate_meters = fg; 
                            }
                            
                            if (f.sweeps[current_sweep_idx_].bins.empty()) {
                                f.sweeps[current_sweep_idx_].bins.reserve(ng * 3);
                            }
                            
                            for (uint16_t g = 0; g < ng; g += DOWNSAMPLE_GATES) {
                                uint16_t raw = (ws == 16) ? read_be<uint16_t>(gdata + g * 2) : gdata[g];
                                if (raw <= 1) continue;
                                float val = (static_cast<float>(raw) - ov) / sc;
                                if (tm == 1 && val < -32.0f) continue;
                                val = quantize_value_internal(val, QUANTIZE_VALUES_DEFAULT);
                                float range_m = fg + static_cast<float>(g) * gs;
                                f.sweeps[current_sweep_idx_].bins.push_back(azimuth);
                                f.sweeps[current_sweep_idx_].bins.push_back(range_m);
                                f.sweeps[current_sweep_idx_].bins.push_back(val);
                            }
                        }
                    }
                }
            }
            radial_count_++;
            if (current_sweep_idx_ >= 0 && (radial_status == nexrad::STATUS_END_ELEVATION ||
                                            radial_status == nexrad::STATUS_END_VOLUME)) {
                complete_sweeps_ = current_sweep_idx_ + 1;
            }
        }
        message_count_++;
    }
    
}

std::unordered_map<std::string, std::unique_ptr<RadarFrame>> Level2StreamParser::finish(bool generate_3d) {
    complete_sweeps_ = current_sweep_idx_ + 1;
    for (auto& elevs : sweep_elevations_) {
        if (elevs.empty()) continue;
        std::nth_element(elevs.begin(), elevs.begin() + elevs.size() / 2, elevs.end());
    }
    for (auto& pair : frames_) {
        auto& frame = *pair.second;
        for (auto& sweep : frame.sweeps) {
            const size_t idx = static_cast<size_t>(sweep.index);
            if (idx < sweep_elevations_.size() && !sweep_elevations_[idx].empty()) {
                sweep.elevation_deg = sweep_elevations_[idx][sweep_elevations_[idx].size() / 2];
            }
        }
        // One tilt per distinct cut: split cuts and SAILS repeats share an
        // angle (within kTiltMatchDeg) and become one tilt.
        std::vector<float> angles;
        for (const auto& sweep : frame.sweeps) angles.push_back(sweep.elevation_deg);
        std::sort(angles.begin(), angles.end());
        frame.available_tilts.clear();
        for (float a : angles) {
            if (frame.available_tilts.empty() || a - frame.available_tilts.back() > kTiltMatchDeg) {
                frame.available_tilts.push_back(a);
            }
        }
        
        if (frame.max_range_meters <= 0) frame.max_range_meters = 230000.0f;
        if (frame.unambiguous_range_meters <= 0) frame.unambiguous_range_meters = 230000.0f;
        frame.nsweeps = frame.sweeps.size();
        frame.nrays = radial_count_;
        frame.elevation_ray_counts = elevation_ray_counts_;
        if (!frame.sweeps.empty()) frame.elevation_deg = frame.sweeps[0].elevation_deg;
        else frame.elevation_deg = min_elevation_;
        
        for (auto& sweep : frame.sweeps) sweep.bins.shrink_to_fit();
        if (generate_3d && !frame.sweeps.empty()) {
            try { VolumetricGenerator::generate_volumetric_3d(frame); } catch (...) {}
        }
    }
    segmenter_->clear();
    return std::move(frames_);
}

std::unordered_map<std::string, std::unique_ptr<RadarFrame>> Level2StreamParser::take_frames() {
    segmenter_->clear();
    return std::move(frames_);
}

class NEXRADParser {
public:
    static std::unordered_map<std::string, std::unique_ptr<RadarFrame>> parse(
        const std::vector<uint8_t>& data,
        const std::string& station_hint,
        const std::string& timestamp_hint,
        const std::vector<std::string>& product_types,
        std::vector<uint8_t>* decompressed_out = nullptr,
        bool generate_3d = true
    ) {
        Level2StreamParser parser(station_hint, timestamp_hint, product_types);
        if (data.size() < sizeof(nexrad::VolumeHeader)) {
            if (VERBOSE_LOGGING) std::cerr << "❌ File too small for Volume Header" << std::endl;
            return parser.take_frames();
        }

        const uint8_t* parse_data = data.data();
        size_t parse_size = data.size();

        std::vector<uint8_t> local_decompressed;
        std::vector<uint8_t>& decompressed_data = decompressed_out ? *decompressed_out : local_decompressed;

        if (!RadarDecompression::auto_decompress(data, decompressed_data)) {
            return parser.take_frames();
        }
        if (!decompressed_data.empty()) {
            parse_data = decompressed_data.data();
            parse_size = decompressed_data.size();
        }
        if (parse_size < sizeof(nexrad::VolumeHeader)) {
            return parser.take_frames();
        }

        parser.parse(parse_data, parse_size, true);
        auto frames = parser.finish(generate_3d);
        if (!decompressed_out) {
            local_decompressed.clear();
            local_decompressed.shrink_to_fit();
        }
        return frames;
    }
};

std::unique_ptr<RadarFrame> parse_nexrad_level2(
    const std::vector<uint8_t>& data,
    const std::string& station,
    const std::string& timestamp,
    const std::string& product_type,
    bool generate_3d)
{
    auto results = NEXRADParser::parse(data, station, timestamp, {product_type}, nullptr, generate_3d);
    auto it = results.find(product_type);
    if (it != results.end()) {
        return std::move(it->second);
    }
    return nullptr;
}

std::unordered_map<std::string, std::unique_ptr<RadarFrame>> parse_nexrad_level2_multi(
    const std::vector<uint8_t>& data,
    const std::string& station,
    const std::string& timestamp,
    const std::vector<std::string>& product_types,
    std::vector<uint8_t>* decompressed_buffer,
    bool generate_3d)
{
    return NEXRADParser::parse(data, station, timestamp, product_types, decompressed_buffer, generate_3d);
}

} // namespace sci::l2
