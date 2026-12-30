#pragma once
/**
 * GribFields.h - one field out of a GRIB2 message that holds several.
 *
 * Some files (the RAP's) pack U and V of a wind into one message: sections 0
 * and 1 once, then sections 2..7 again for each field, repeating only what
 * changes. The inventory lists them as "211.1" and "211.2" at one offset.
 */

#include <cstdint>
#include <cstring>
#include <string>

namespace sci::models {

// Field `n` (from 1) as a message of its own. Empty when the bytes are not a
// GRIB2 message or it has no such field.
inline std::string gribField(const std::string& message, int n) {
    const auto u8 = [&](size_t at) { return static_cast<uint8_t>(message[at]); };
    if (n < 1 || message.size() < 16 + 5 || message.compare(0, 4, "GRIB") != 0 || u8(7) != 2) return {};
    std::string section[8];   // the latest of each
    std::string bitmap;       // the latest section 6 with a bitmap of its own
    int fields = 0;
    for (size_t at = 16; at + 4 <= message.size();) {
        if (message.compare(at, 4, "7777") == 0) break;
        if (at + 5 > message.size()) return {};
        const size_t length = size_t(u8(at)) << 24 | size_t(u8(at + 1)) << 16 | size_t(u8(at + 2)) << 8 | u8(at + 3);
        const int number = u8(at + 4);
        if (length < 5 || length > message.size() - at || number < 1 || number > 7) return {};
        section[number] = message.substr(at, length);
        at += length;
        if (number == 6 && length > 5) {
            // Indicator 254: the bitmap defined before applies again.
            if (static_cast<uint8_t>(section[6][5]) == 254) section[6] = bitmap;
            else bitmap = section[6];
        }
        if (number != 7 || ++fields != n) continue;
        std::string out = message.substr(0, 16);
        for (int i = 1; i <= 7; ++i) out += section[i];
        out += "7777";
        for (int i = 0; i < 8; ++i) out[8 + i] = static_cast<char>(uint64_t(out.size()) >> (56 - 8 * i));
        return out;
    }
    return {};
}

}  // namespace sci::models
