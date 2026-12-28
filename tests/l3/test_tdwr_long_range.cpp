// TDWR long-range reflectivity (TZL, product 186): it is registered, polled
// under its bucket id and decodes to the radar's 300 m long-range gates.
#include "sci/l3/LevelIII_Parser.h"
#include "sci/l3/ProductDatabase.h"

#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>

using sci::l3::Parser;
using sci::l3::ProductDatabase;

static bool near(double a, double b, double tol) { return std::fabs(a - b) < tol; }

int main(int argc, char** argv) {
    const auto& db = ProductDatabase::Instance();

    const auto* info = db.FindByAwipsName("TZL");
    assert(info != nullptr);
    assert(info->code == 186);
    assert(std::strcmp(info->storage_category, "digital_reflectivity_long") == 0);
    assert(db.GetProductInfo(186) == info);
    assert(db.SupportsPacketType(186, 16));
    // TZ0-TZ2 keep their super-res storage; TZL must not join it.
    assert(std::strcmp(db.FindByAwipsName("TZ0")->storage_category, "super_res_reflectivity") == 0);

    if (argc < 2) {
        std::cerr << "usage: test_tdwr_long_range <OKC_TZL file>" << std::endl;
        return 2;
    }
    Parser parser;
    assert(parser.LoadFile(argv[1]));
    const auto frame = parser.ExtractRadarFrame();
    assert(frame.product_code == 186);
    assert(frame.ray_count == 360);
    assert(frame.gate_count == 1390);
    assert(near(frame.gate_spacing, 0.3, 1e-6));
    // 1390 gates of 300 m: about 417 km (225 nm).
    assert(near(frame.gate_count * frame.gate_spacing, 417.0, 1.0));
    // Same threshold header as TZ0: -32.0 dBZ at level 2, 0.5 dBZ steps.
    assert(near(frame.qmin, -33.0, 1e-4));
    assert(near(frame.qmax, 94.5, 1e-4));

    size_t echoes = 0;
    for (auto v : frame.data) echoes += v > 1;
    assert(echoes > 0);

    std::cout << "TZL: " << frame.ray_count << " x " << frame.gate_count
              << " gates, elevation " << frame.elevation << ", " << echoes
              << " gates with echo" << std::endl;
    return 0;
}
