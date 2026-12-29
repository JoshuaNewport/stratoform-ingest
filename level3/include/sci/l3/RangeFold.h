#pragma once

// Range-folded bins in Level III digital products.
//
// For the digital base velocity, spectrum width and dual-polarization
// products, data level 1 means "range folded" (ICD 2620001): the radar saw
// an echo there but could not place it in range. The values block of an .RDA
// frame only holds levels above 1, so these bins are recorded in a second,
// optional bitmask that follows the values block. The metadata key "rf" gives
// its length in bytes; it is the same size as the main bitmask. Frames
// without range-folded bins carry neither the key nor the mask.

#include <cstdint>
#include <vector>

namespace sci::l3 {

// True for products whose data level 1 is the range-folded flag.
inline bool ProductHasRangeFoldLevel(int16_t product_code) {
    switch (product_code) {
        case 99:   // N0U etc.: digital base velocity
        case 154:  // N0G: super-resolution digital velocity
        case 155:  // NSW: digital spectrum width
        case 182:  // TV0: TDWR digital velocity
        case 159:  // N0X: differential reflectivity
        case 161:  // N0C: correlation coefficient
        case 163:  // N0K: specific differential phase
            return true;
        default:
            return false;
    }
}

// Packed bitmask (MSB first, same layout as the main bitmask) of the bins
// whose level is 1. Empty when there are none, so frames without range
// folding are written exactly as before.
inline std::vector<uint8_t> BuildRangeFoldMask(const std::vector<uint16_t>& levels,
                                               uint32_t total_bins) {
    std::vector<uint8_t> mask;
    const uint32_t n = total_bins < levels.size() ? total_bins
                                                  : static_cast<uint32_t>(levels.size());
    for (uint32_t i = 0; i < n; ++i) {
        if (levels[i] != 1) continue;
        if (mask.empty()) mask.assign((total_bins + 7) / 8, 0);
        mask[i >> 3] |= static_cast<uint8_t>(0x80u >> (i & 7));
    }
    return mask;
}

} // namespace sci::l3
