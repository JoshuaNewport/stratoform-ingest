#include "sci/l3/FrameEncoder.h"
#include "sci/l3/LevelIII_Parser.h"
#include "sci/l3/RangeFold.h"
#include "sci/l3/RdaWriter.h"
#include <nlohmann/json.hpp>
#include <cstdio>
#include <cstring>

namespace sci::l3 {

SweepPayload BuildSweepPayload(const RadarFrame& frame, uint8_t configured_bits) {
    SweepPayload p;
    if (frame.storage_bits == 16) {
        p.storage_bits = 16;
        p.native16 = true;
    } else {
        p.storage_bits = configured_bits;
    }

    const uint32_t total_bins = frame.ray_count * frame.gate_count;
    p.bitmask.assign((total_bins + 7) / 8, 0);
    p.values.reserve(total_bins / 4);

    static const uint8_t bit_table[] = {0x80, 0x40, 0x20, 0x10, 0x08, 0x04, 0x02, 0x01};
    for (uint32_t i = 0; i < total_bins; ++i) {
        if (frame.data[i] > 1) {  // Level 0 (below threshold) and 1 (range folded) are flags, not data
            p.bitmask[i >> 3] |= bit_table[i & 7];
            p.values.push_back(frame.data[i]);
        }
    }
    if (frame.level1_range_folded) {
        p.rf_bitmask = BuildRangeFoldMask(frame.data, total_bins);
    }
    return p;
}

float StoredElevation(int16_t product_code, float elevation) {
    return product_code == 134 ? 0.0f : elevation;  // VIL/DVL
}

std::string SweepFileName(float stored_elevation) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f.RDA", static_cast<double>(stored_elevation));
    return buf;
}

std::vector<uint8_t> EncodeSweepRda(const SweepHeader& h, const SweepPayload& p) {
    using json = nlohmann::json;
    const char* storage_category = GetProductStorageCategory(h.product_code);

    // "p" is the product (storage category, e.g. "super_res_reflectivity"),
    // as FILE_FORMAT.md documents and the client reads it; the AWIPS id of the
    // source product (e.g. "N0B") is kept in "awips". The value types below
    // fix how numbers are printed: keep them.
    json metadata = {
        {"s", h.station}, {"pc", h.product_code}, {"p", storage_category}, {"awips", h.awips},
        {"t", h.timestamp}, {"e", h.elevation},
        {"f", "b"}, {"b", (int)p.storage_bits}, {"r", h.num_rays}, {"g", h.num_gates}, {"gs", h.gate_spacing},
        {"fg", h.first_gate}, {"v", p.values.size()}, {"qmin", h.qmin}, {"qmax", h.qmax}
    };
    // Optional range-fold mask (RangeFold.h). It must match the main bitmask
    // in size; anything else is dropped rather than written malformed.
    const bool write_rf = !p.rf_bitmask.empty() && p.rf_bitmask.size() == p.bitmask.size();
    if (write_rf) metadata["rf"] = p.rf_bitmask.size();

    const std::string metadata_str = metadata.dump();
    const uint32_t metadata_size = (uint32_t)metadata_str.size();

    const size_t values_bytes = p.values.size() * (p.storage_bits / 8);
    std::vector<uint8_t> out;
    out.reserve(4 + metadata_size + p.bitmask.size() + values_bytes + (write_rf ? p.rf_bitmask.size() : 0));
    uint8_t size_le[4];
    std::memcpy(size_le, &metadata_size, 4);
    out.insert(out.end(), size_le, size_le + 4);
    out.insert(out.end(), metadata_str.begin(), metadata_str.end());
    out.insert(out.end(), p.bitmask.begin(), p.bitmask.end());

    if (p.storage_bits == 16) {
        for (uint16_t v : p.values) {
            uint16_t val = v;
            if (!p.native16 && val <= 255) val = val * 257;
            uint8_t b[2];
            std::memcpy(b, &val, 2);
            out.insert(out.end(), b, b + 2);
        }
    } else {
        for (uint16_t v : p.values) out.push_back(static_cast<uint8_t>(v));
    }

    if (write_rf) out.insert(out.end(), p.rf_bitmask.begin(), p.rf_bitmask.end());
    return out;
}

namespace {
void set_error(std::string* error, const std::string& msg) {
    if (error) *error = msg;
}

bool IsNullPrecipProduct(int16_t code) {
    // "No precipitation detected" is a text-only product with no grid.
    return code == 169 || code == 170 || code == 172 || code == 173 || code == 176;
}
} // namespace

bool PeekLevel3Product(const std::vector<uint8_t>& prefix, ProductHeader& out) {
    out = ProductHeader{};
    Parser parser;
    if (!parser.LoadHeaders(prefix)) return false;
    out.product_code = parser.product_description_block().product_code;
    const char* category = GetProductStorageCategory(out.product_code);
    if (!category || !*category || std::string(category) == "unknown") return false;
    out.category = category;
    out.feature = IsFeatureProduct(out.product_code);
    out.elevation = out.feature ? 0.0f : StoredElevation(out.product_code, parser.TiltElevation());
    out.filename = SweepFileName(out.elevation);
    return true;
}

bool EncodeLevel3Product(const std::vector<uint8_t>& raw, const std::string& station,
                         const std::string& awips, const std::string& timestamp,
                         uint8_t configured_bits, EncodedFrame& out, std::string* error) {
    out = EncodedFrame{};
    Parser parser;
    if (!parser.LoadData(raw)) {
        set_error(error, "not a readable Level III product");
        return false;
    }
    const int16_t product_code = parser.product_description_block().product_code;

    if (IsFeatureProduct(product_code)) {
        FeatureFrame feature = parser.ExtractFeatureFrame();
        const bool none_detected = feature.features.empty() && feature.text_lines.empty() &&
                                   parser.has_no_data_blocks();
        if (feature.features.empty() && feature.text_lines.empty() && !none_detected) {
            set_error(error, "feature product has no features or text");
            return false;
        }
        feature.station_id = station;
        feature.product_code = product_code;
        feature.product_name = awips;
        if (!timestamp.empty()) feature.timestamp = timestamp;
        feature.elevation = 0.0f;

        out.feature = true;
        out.none_detected = none_detected;
        out.category = GetProductStorageCategory(product_code);
        out.timestamp = feature.timestamp;
        out.elevation = 0.0f;
        out.filename = SweepFileName(0.0f);
        out.rda = RdaWriter::EncodeFeature(feature);
        return true;
    }

    RadarFrame frame = parser.ExtractRadarFrame();
    if (frame.ray_count == 0 || frame.gate_count == 0) {
        set_error(error, IsNullPrecipProduct(frame.product_code) ? "no precipitation detected"
                                                                 : "product has no data");
        return false;
    }
    const uint32_t total_bins = frame.ray_count * frame.gate_count;
    if (frame.data.size() < total_bins) {
        set_error(error, "product data is incomplete");
        return false;
    }

    SweepHeader h;
    h.station = station;
    h.product_code = frame.product_code;
    h.awips = awips;
    h.timestamp = timestamp.empty() ? frame.timestamp : timestamp;
    h.elevation = StoredElevation(frame.product_code, frame.elevation);
    h.num_rays = frame.ray_count;
    h.num_gates = frame.gate_count;
    h.gate_spacing = frame.gate_spacing;
    h.first_gate = frame.first_gate_dist;
    h.qmin = frame.qmin;
    h.qmax = frame.qmax;

    out.category = GetProductStorageCategory(frame.product_code);
    out.timestamp = h.timestamp;
    out.elevation = h.elevation;
    out.filename = SweepFileName(h.elevation);
    out.rda = EncodeSweepRda(h, BuildSweepPayload(frame, configured_bits));
    return true;
}

} // namespace sci::l3
