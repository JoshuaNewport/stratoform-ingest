// VAD Wind Profile (NVW, product 48): registered as a feature product and
// its table decoded into the feature frame's "vad" payload array. Checked
// against two real products from the bucket: KDGX 2023-03-25 00:04 (44 rows,
// up to 35,000 ft) and KTLX 2026-12-24 17:17 (4 rows, one height twice).
#include "sci/l3/FrameEncoder.h"
#include "sci/l3/LevelIII_Types.h"
#include "sci/l3/ProductDatabase.h"
#include "sci/l3/VadTable.h"

#include <nlohmann/json.hpp>

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

using namespace sci::l3;
using json = nlohmann::json;

static bool near(double a, double b, double tol = 1e-4) { return std::fabs(a - b) < tol; }

static std::vector<uint8_t> readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    assert(in && "fixture missing");
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The payload JSON of an encoded feature frame.
static json payloadOf(const std::vector<uint8_t>& rda, json* metadata) {
    uint32_t meta_len = 0;
    std::memcpy(&meta_len, rda.data(), 4);
    *metadata = json::parse(rda.begin() + 4, rda.begin() + 4 + meta_len);
    uint32_t payload_len = 0;
    std::memcpy(&payload_len, rda.data() + 4 + meta_len, 4);
    const auto start = rda.begin() + 8 + meta_len;
    return json::parse(start, start + payload_len);
}

static void testTableParsing() {
    const std::vector<std::string> lines = {
        "ALT KFT ",
        "P                    VAD Algorithm Output  03/25/23  00:04                       ",
        "P    ALT      U       V       W    DIR   SPD   RMS     DIV     SRNG    ELEV      ",
        "P   100ft    m/s     m/s    cm/s   deg   kts   kts    E-3/s     nm      deg      ",
        "P    008    -1.9    12.6     NA    172   025   5.8      NA      5.67    0.3      ",
        "P    014     0.2    15.1    -0.7   181   029   3.2    0.0291   16.20    0.3      ",
        // A row with a direction out of range is dropped, not clamped.
        "P    015     0.2    15.1    -0.7   999   029   3.2    0.0291   16.20    0.3      ",
        // A row with a field that is not a number is dropped.
        "P    016     0.2    1x.1     NA    181   029   3.2      NA     16.20    0.3      ",
        "2   ADAPTABLE PARAMETERS - WIND PROFILE",
        // After the table pages: never read as a row even if it looks like one.
        "    020     1.0     1.0     NA    180   010   1.0      NA      1.00    1.0",
    };
    const auto rows = ParseVadTable(lines);
    assert(rows.size() == 2);
    assert(rows[0].altitude_ft == 800);
    assert(near(rows[0].u_ms, -1.9f) && near(rows[0].v_ms, 12.6f));
    assert(!rows[0].has_w && !rows[0].has_divergence);
    assert(rows[0].direction_deg == 172 && rows[0].speed_kt == 25);
    assert(near(rows[0].rms_kt, 5.8f));
    assert(near(rows[0].slant_range_nm, 5.67f) && near(rows[0].elevation_deg, 0.3f));
    assert(rows[1].altitude_ft == 1400);
    assert(rows[1].has_w && near(rows[1].w_cms, -0.7f));
    assert(rows[1].has_divergence && near(rows[1].divergence, 0.0291f));

    // Lines with no table header are ignored entirely.
    assert(ParseVadTable({"P    008    -1.9    12.6     NA    172   025   5.8      NA      5.67    0.3"}).empty());
}

static json encode(const std::string& path, const std::string& station, json* metadata) {
    EncodedFrame out;
    std::string error;
    const bool ok = EncodeLevel3Product(readFile(path), station, "NVW", "", 8, out, &error);
    if (!ok) std::cerr << "encode failed: " << error << std::endl;
    assert(ok);
    assert(out.feature);
    assert(out.category == "vad_wind_profile");
    assert(out.filename == "0.0.RDA");
    return payloadOf(out.rda, metadata);
}

int main(int argc, char** argv) {
    const auto& db = ProductDatabase::Instance();
    const auto* info = db.FindByAwipsName("NVW");
    assert(info != nullptr && info->code == kVadWindProfileCode);
    assert(std::strcmp(info->storage_category, "vad_wind_profile") == 0);
    assert(IsFeatureProduct(kVadWindProfileCode));

    testTableParsing();

    if (argc < 3) {
        std::cerr << "usage: test_vad_wind_profile <DGX_NVW file> <TLX_NVW file>" << std::endl;
        return 2;
    }

    {
        json meta;
        const json payload = encode(argv[1], "KDGX", &meta);
        assert(meta["f"] == "v");
        assert(meta["p"] == "vad_wind_profile");
        assert(meta["pc"] == 48);
        assert(meta["awips"] == "NVW");
        assert(meta["t"] == "20230325_000450");
        // The chart symbology is not turned into map features.
        assert(payload["features"].empty());
        const json& vad = payload["vad"];
        assert(vad.size() == 44);
        const json& first = vad.front();
        assert(first["h"] == 800 && first["dir"] == 172 && first["spd"] == 25);
        assert(first["w"].is_null() && first["div"].is_null());
        const json& last = vad.back();
        assert(last["h"] == 35000 && last["dir"] == 234 && last["spd"] == 86);
        assert(near(last["rms"].get<double>(), 3.6));
        // Rows stay in table order (ascending height; EVAD and VAD both kept).
        int previous = -1, at18000 = 0;
        for (const auto& row : vad) {
            assert(row["h"].get<int>() >= previous);
            previous = row["h"].get<int>();
            if (previous == 18000) ++at18000;
            // Speed and direction agree with u/v (the table rounds them).
            const double u = row["u"].get<double>(), v = row["v"].get<double>();
            const double kt = std::hypot(u, v) / 0.514444;
            assert(std::fabs(kt - row["spd"].get<double>()) < 1.5);
        }
        assert(at18000 == 2);
    }
    {
        json meta;
        const json payload = encode(argv[2], "KTLX", &meta);
        assert(meta["t"] == "20261224_171745");
        const json& vad = payload["vad"];
        assert(vad.size() == 4);
        assert(vad[0]["h"] == 1800 && vad[0]["dir"] == 238 && vad[0]["spd"] == 9);
        assert(vad[1]["h"] == 3000 && near(vad[1]["w"].get<double>(), 2.5));
        assert(vad[2]["h"] == 3000 && vad[2]["w"].is_null());
        assert(vad[3]["h"] == 4000 && vad[3]["spd"] == 18);
    }

    std::cout << "test_vad_wind_profile: OK" << std::endl;
    return 0;
}
