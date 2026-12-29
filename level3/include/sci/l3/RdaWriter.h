#pragma once

#include "sci/l3/LevelIII_Types.h"
#include <string>
#include <vector>

namespace sci::l3 {

class RdaWriter {
public:
    // `product` overrides the "p" header field, which otherwise is the
    // category of frame.product_code (the generated precipitation type uses
    // the HHC code but is not hydrometeor classification).
    static bool Write(const std::string& filename, const RadarFrame& frame,
                      const std::string& product = std::string());
    static bool Write(const std::string& filename, const ModelFrame& frame);
    static bool WriteFeature(const std::string& filename, const FeatureFrame& frame);
    // Uncompressed feature RDA bytes, as WriteFeature stores them (gzipped).
    static std::vector<uint8_t> EncodeFeature(const FeatureFrame& frame);

private:
    // rf_bytes > 0 adds the "rf" key (length of the range-fold mask).
    static std::string CreateMetadataJson(const RadarFrame& frame, uint32_t valid_count,
                                          const std::string& product = std::string(),
                                          uint32_t rf_bytes = 0);
    static std::string CreateMetadataJson(const ModelFrame& frame, uint32_t valid_count);
};

} // namespace sci::l3
