#pragma once

#include "sci/l3/LevelIII_Types.h"
#include <iostream>
#include <memory>
#include <optional>
#include <vector>

namespace sci::l3 {

class Parser {
public:
    Parser();
    ~Parser();

    bool LoadFile(const std::string& filename);
    bool LoadData(std::istream& is);
    // Zero-copy-ish entry point that parses directly from an in-memory buffer.
    bool LoadData(const std::vector<uint8_t>& bytes);
    // Parses only the headers and product description block, so a prefix of
    // the product (its first ~2 KB) is enough. Products wrapped in zlib/gzip
    // may need more; callers fall back to the whole product.
    bool LoadHeaders(const std::vector<uint8_t>& prefix);

    const WmoHeader& wmo_header() const { return wmo_header_; }
    const CcbHeader& ccb_header() const { return ccb_header_; }
    const WmoHeader& inner_wmo_header() const { return inner_wmo_header_; }
    const MessageHeader& message_header() const { return message_header_; }
    const ProductDescriptionBlock& product_description_block() const { return pdb_; }
    const SymbologyBlock& symbology_block() const { return symbology_; }

    RadarFrame ExtractRadarFrame() const;

    // The antenna tilt a radar frame is stored under (0.0 for volume and
    // composite products). Valid after LoadHeaders or LoadData.
    float TiltElevation() const;

    // For symbology-based products (STI/HI/TVS/TRU): returns decoded points,
    // tracks, symbols and the text blocks that carry their attributes.
    FeatureFrame ExtractFeatureFrame() const;

    bool is_compressed() const { return compressed_; }

    // True when the product is only a message header and PDB, with no
    // symbology, graphic or tabular block. The RPG sends feature products
    // (NMD, NTV, NHI, ...) like that when it detected nothing: a valid
    // "none detected" product, not a parse failure.
    bool has_no_data_blocks() const {
        return message_header_.length_of_message <= 18 + 102 &&
               pdb_.offset_to_symbology == 0 && pdb_.offset_to_graphic == 0 &&
               pdb_.offset_to_tabular == 0;
    }

private:
    bool ParseWmoHeader(std::istream& is, WmoHeader& header);
    bool ParseCcbHeader(std::istream& is);
    bool ParseMessageHeader(std::istream& is);
    bool ParseProductDescriptionBlock(std::istream& is);
    bool ParseSymbologyBlock(std::istream& is);
    void CaptureTextBlocks(std::istream& is, bool compressed);
    bool FinishParsing(std::istream& is, std::streampos message_start);
    bool Decompress(std::istream& is, std::string& out);
    // Largest decompressed product accepted. Real products are under ~2 MB
    // (super-res: 720 radials x 1840 gates); this is a safety ceiling.
    static constexpr size_t kMaxBzip2Output = 32u << 20;
    bool DecompressBzip2(std::istream& is, std::ostream& os, size_t compressed_size);
    bool IsCompressionEnabled() const;
    std::string FormatTimestamp(uint16_t volume_scan_date, uint32_t volume_scan_start_time) const;

    WmoHeader wmo_header_;
    CcbHeader ccb_header_;
    WmoHeader inner_wmo_header_;
    MessageHeader message_header_;
    ProductDescriptionBlock pdb_;
    SymbologyBlock symbology_;
    std::vector<uint8_t> graphic_block_;
    std::vector<uint8_t> tabular_block_;
    bool compressed_ = false;
    bool headers_only_ = false;
};

} // namespace sci::l3
