/**
 * test_grib_fields.cpp - splitting a GRIB2 message with several fields
 * (GribFields.h). The sections here have the right framing and dummy content.
 */

#include "sci/models/GribFields.h"

#include <cassert>
#include <iostream>

using namespace sci::models;

namespace {
std::string section(int number, const std::string& body) {
    const size_t n = body.size() + 5;
    std::string s;
    for (int shift = 24; shift >= 0; shift -= 8) s += static_cast<char>(n >> shift);
    return s + static_cast<char>(number) + body;
}
std::string message(const std::string& sections) {
    std::string m = std::string("GRIB\0\0\0\2", 8) + std::string(8, '\0') + sections + "7777";
    for (int i = 0; i < 8; ++i) m[8 + i] = static_cast<char>(uint64_t(m.size()) >> (56 - 8 * i));
    return m;
}
}

int main() {
    const std::string s1 = section(1, "id"), s3 = section(3, "grid"), s5 = section(5, "pack");
    const std::string own = section(6, std::string(1, '\0') + "bits"), again = section(6, std::string(1, '\xfe'));
    const std::string u4 = section(4, "U"), v4 = section(4, "V"), u7 = section(7, "uuu"), v7 = section(7, "vvvv");
    const std::string both = message(s1 + s3 + u4 + s5 + own + u7 + v4 + s5 + again + v7);

    // The first field alone, and the second with the grid and the bitmap it shares.
    assert(gribField(both, 1) == message(s1 + s3 + u4 + s5 + own + u7));
    assert(gribField(both, 2) == message(s1 + s3 + v4 + s5 + own + v7));
    assert(gribField(both, 3).empty());
    assert(gribField(both, 0).empty());

    // A message with one field comes back unchanged.
    const std::string one = message(s1 + s3 + u4 + s5 + own + u7);
    assert(gribField(one, 1) == one);

    // Not GRIB2, cut short, or with a bad section length: nothing.
    assert(gribField("<html>not found</html>........", 1).empty());
    assert(gribField(both.substr(0, 40), 1).empty());
    std::string broken = both;
    broken[16] = '\x7f';
    assert(gribField(broken, 1).empty());

    std::cout << "grib fields: all tests passed\n";
    return 0;
}
