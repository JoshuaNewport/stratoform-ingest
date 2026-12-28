// The "p" header field of Level III frames is the product (storage category,
// as FILE_FORMAT.md documents and the client reads it), not the AWIPS id; the
// AWIPS id is kept in "awips". Generated precipitation-type frames say
// "precipitation_type", not "hydrometeor_classification".
#include "sci/l3/FrameStorageManager.h"
#include "sci/l3/RdaWriter.h"

#include <nlohmann/json.hpp>
#include <zlib.h>

#include <cassert>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

static json header(const fs::path& path) {
    gzFile f = gzopen(path.string().c_str(), "rb");
    assert(f != nullptr);
    uint32_t size = 0;
    assert(gzread(f, &size, 4) == 4);
    assert(size > 0 && size < 65536);
    std::string text(size, '\0');
    assert(gzread(f, text.data(), size) == static_cast<int>(size));
    gzclose(f);
    return json::parse(text);
}

int main() {
    const fs::path base = fs::temp_directory_path() / "sci_test_l3_rda_product_field";
    fs::remove_all(base);
    fs::create_directories(base);
    const std::string ts = "20261226_200435";
    {
        sci::l3::FrameStorageManager storage(base.string(), 1);

        // Super-res reflectivity tilt from N0B.
        const uint16_t rays = 4, gates = 8;
        std::vector<uint8_t> bitmask((rays * gates + 7) / 8, 0);
        bitmask[0] = 0x80;
        const std::vector<uint16_t> values = {200};
        assert(storage.save_frame_bitmask("KTLX", 153, "N0B", ts, 0.5f, rays, gates, 0.25f, 0.0f,
                                          bitmask, values, 8, true, -32.0f, 94.5f));
        json h = header(base / "KTLX" / "super_res_reflectivity" / ts / "0.5.RDA");
        assert(h["p"] == "super_res_reflectivity");
        assert(h["awips"] == "N0B");
        assert(h["pc"] == 153);

        // Feature frame from NMD.
        sci::l3::FeatureFrame feature;
        feature.station_id = "KTLX";
        feature.product_code = 141;
        feature.product_name = "NMD";
        feature.timestamp = ts;
        assert(storage.save_feature_frame(feature));
        h = header(base / "KTLX" / "mesocyclone" / ts / "0.0.RDA");
        assert(h["p"] == "mesocyclone");
        assert(h["awips"] == "NMD");

        // Generated precipitation type (HHC code 177 internally).
        sci::l3::RadarFrame type;
        type.station_id = "KTLX";
        type.product_code = 177;
        type.product_name = "precipitation_type";
        type.timestamp = ts;
        type.elevation = 0.5f;
        type.ray_count = rays;
        type.gate_count = gates;
        type.gate_spacing = 0.25f;
        type.first_gate_dist = 0.0f;
        type.qmin = 0.0f;
        type.qmax = 255.0f;
        type.storage_bits = 8;
        type.data.assign(rays * gates, 1);
        type.data[3] = 3;
        assert(storage.save_precipitation_type_frame(type));
        h = header(base / "KTLX" / "precipitation_type" / ts / "0.5.RDA");
        assert(h["p"] == "precipitation_type");

        // Typed from TDWR long-range reflectivity: its own product beside it.
        sci::l3::RadarFrame longType = type;
        longType.station_id = "TOKC";
        longType.product_name = "precipitation_type_long";
        assert(storage.save_precipitation_type_frame(longType));
        h = header(base / "TOKC" / "precipitation_type_long" / ts / "0.5.RDA");
        assert(h["p"] == "precipitation_type_long");
        assert(!fs::exists(base / "TOKC" / "precipitation_type"));

        // Without an override the writer still uses the code's category.
        const fs::path hhc = base / "hhc.RDA";
        assert(sci::l3::RdaWriter::Write(hhc.string(), type));
        assert(header(hhc)["p"] == "hydrometeor_classification");
    }
    fs::remove_all(base);
    std::cout << "test_rda_product_field: OK" << std::endl;
    return 0;
}
