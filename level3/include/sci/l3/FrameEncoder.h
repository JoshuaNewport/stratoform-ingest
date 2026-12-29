#pragma once

// Parsed Level III frame -> RDA bytes, exactly as stratoform-l3 stores it.
//
// This is the one place that turns a RadarFrame into the bitmask/values
// layout and metadata of docs/l3/FILE_FORMAT.md. The daemon
// (BackgroundFrameFetcher + FrameStorageManager) and other consumers, such as
// the StratoForm app's archive playback, both call it, so they produce the
// same bytes. Part of sci_l3_decode: no AWS, SQLite or file I/O here.

#include "sci/l3/LevelIII_Types.h"
#include <cstdint>
#include <string>
#include <vector>

namespace sci::l3 {

// The packed form of one sweep: one bitmask bit per bin (MSB first), a value
// for each set bit, and the optional range-fold mask (RangeFold.h).
struct SweepPayload {
    std::vector<uint8_t> bitmask;
    std::vector<uint16_t> values;
    std::vector<uint8_t> rf_bitmask;
    uint8_t storage_bits = 8;
    bool native16 = false;  // values are already 16-bit (DPR, DVL): no *257 widening
};

// Identity and geometry of one stored sweep (the "s", "pc", "awips", "t",
// "e", "r", "g", "gs", "fg", "qmin" and "qmax" metadata keys).
struct SweepHeader {
    std::string station;     // e.g. "KDGX"; the requested station, not the product header's
    int16_t product_code = 0;
    std::string awips;       // source product id, e.g. "N0G"
    std::string timestamp;   // YYYYMMDD_HHMMSS
    float elevation = 0.0f;
    uint16_t num_rays = 0;
    uint16_t num_gates = 0;
    float gate_spacing = 0.0f;
    float first_gate = 0.0f;
    float qmin = 0.0f;
    float qmax = 0.0f;
};

// Packs a parsed frame. Levels 0 (below threshold) and 1 (range folded) are
// flags, not data. `configured_bits` applies unless the frame is native
// 16-bit. frame.data must hold ray_count * gate_count levels.
SweepPayload BuildSweepPayload(const RadarFrame& frame, uint8_t configured_bits);

// VIL/DVL are composites with no native tilt: they are stored at 0.0.
float StoredElevation(int16_t product_code, float elevation);

// "<elevation with one decimal>.RDA", e.g. "0.5.RDA".
std::string SweepFileName(float stored_elevation);

// Uncompressed RDA bytes: [u32 metadata length][metadata JSON][bitmask]
// [values][range-fold mask]. `header.elevation` must already be the stored
// elevation. The caller gzips it.
std::vector<uint8_t> EncodeSweepRda(const SweepHeader& header, const SweepPayload& payload);

// A raw Level III product converted the way the daemon stores it.
struct EncodedFrame {
    bool feature = false;
    std::string category;   // storage category, e.g. "super_res_velocity"
    std::string timestamp;  // YYYYMMDD_HHMMSS
    std::string filename;   // e.g. "0.5.RDA"
    float elevation = 0.0f;
    bool none_detected = false;  // feature product that reported nothing
    std::vector<uint8_t> rda;    // uncompressed RDA bytes
};

// What a product's headers say about where it will be stored, read without
// decoding its data (Parser::LoadHeaders). `filename` and `category` match
// what EncodeLevel3Product produces for the whole product.
struct ProductHeader {
    int16_t product_code = 0;
    bool feature = false;
    std::string category;
    float elevation = 0.0f;
    std::string filename;
};

// Reads the headers from the first part of a raw product (2 KB is plenty
// for an uncompressed product). Returns false when they do not parse.
bool PeekLevel3Product(const std::vector<uint8_t>& prefix, ProductHeader& out);

// Converts one raw Level III product. `station`, `awips` and `timestamp`
// come from the bucket key, as in the daemon. Returns false with `error` set
// when the product does not parse or holds no data.
bool EncodeLevel3Product(const std::vector<uint8_t>& raw, const std::string& station,
                         const std::string& awips, const std::string& timestamp,
                         uint8_t configured_bits, EncodedFrame& out, std::string* error = nullptr);

} // namespace sci::l3
