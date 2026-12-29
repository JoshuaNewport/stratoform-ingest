// Range-folded bins (level 1 of velocity / dual-pol products) are written to
// the optional range-fold mask after the values block, announced by the "rf"
// metadata key, by both Level III writers (RdaWriter::Write and
// FrameStorageManager::save_frame_bitmask). Frames without range folding, and
// products whose level 1 is not a range-fold flag, carry no key and no mask.
#include "sci/l3/FrameStorageManager.h"
#include "sci/l3/RangeFold.h"
#include "sci/l3/RdaWriter.h"

#include <nlohmann/json.hpp>
#include <zlib.h>

#include <cassert>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

std::vector<uint8_t> inflate_file(const fs::path& path) {
    gzFile f = gzopen(path.string().c_str(), "rb");
    assert(f != nullptr);
    std::vector<uint8_t> out;
    uint8_t buf[4096];
    int n;
    while ((n = gzread(f, buf, sizeof buf)) > 0) out.insert(out.end(), buf, buf + n);
    gzclose(f);
    return out;
}

struct Parsed {
    json meta;
    std::vector<uint8_t> mask;
    size_t values_bytes = 0;
    std::vector<uint8_t> rf;
};

Parsed parse(const std::vector<uint8_t>& raw, uint32_t total_bins) {
    Parsed p;
    uint32_t ms = 0;
    std::memcpy(&ms, raw.data(), 4);
    p.meta = json::parse(std::string(reinterpret_cast<const char*>(raw.data() + 4), ms));
    const size_t mask_bytes = (total_bins + 7) / 8;
    size_t off = 4 + ms;
    p.mask.assign(raw.begin() + off, raw.begin() + off + mask_bytes);
    off += mask_bytes;
    p.values_bytes = p.meta["v"].get<size_t>() * (p.meta["b"].get<int>() / 8);
    off += p.values_bytes;
    p.rf.assign(raw.begin() + off, raw.end());
    return p;
}

bool bit(const std::vector<uint8_t>& m, uint32_t i) { return (m[i >> 3] >> (7 - (i & 7))) & 1; }

sci::l3::RadarFrame make_frame(int16_t pc, const std::vector<uint16_t>& levels) {
    sci::l3::RadarFrame f;
    f.station_id = "KDGX";
    f.product_code = pc;
    f.level1_range_folded = sci::l3::ProductHasRangeFoldLevel(pc);
    f.timestamp = "20230325_234500";
    f.elevation = 0.5f;
    f.ray_count = 2;
    f.gate_count = 6;
    f.gate_spacing = 0.25f;
    f.first_gate_dist = 0.0f;
    f.qmin = -64.5f;
    f.qmax = 63.0f;
    f.data = levels;
    return f;
}

}  // namespace

int main() {
    const fs::path base = fs::temp_directory_path() / "sci_test_l3_rda_range_fold";
    fs::remove_all(base);
    fs::create_directories(base);
    const uint32_t total = 12;
    // Bins: 0 below threshold, 1 range folded, >1 data.
    const std::vector<uint16_t> levels = {0, 1, 1, 130, 0, 200, 1, 0, 0, 0, 90, 1};

    assert(sci::l3::ProductHasRangeFoldLevel(154));
    assert(sci::l3::ProductHasRangeFoldLevel(99));
    assert(!sci::l3::ProductHasRangeFoldLevel(153));  // reflectivity
    assert(!sci::l3::ProductHasRangeFoldLevel(165));  // HHC: 150 is its RF class
    assert(sci::l3::BuildRangeFoldMask({0, 2, 3}, 3).empty());

    // 1. RdaWriter, velocity with range folding.
    {
        const fs::path out = base / "vel.RDA";
        assert(sci::l3::RdaWriter::Write(out.string(), make_frame(154, levels)));
        const Parsed p = parse(inflate_file(out), total);
        assert(p.meta["v"] == 3);
        assert(p.meta.contains("rf") && p.meta["rf"] == 2);
        assert(p.rf.size() == 2);
        for (uint32_t i = 0; i < total; ++i) {
            assert(bit(p.mask, i) == (levels[i] > 1));
            assert(bit(p.rf, i) == (levels[i] == 1));
        }
    }

    // 2. RdaWriter, velocity without range folding: no key, no trailing bytes.
    {
        std::vector<uint16_t> clean = levels;
        for (auto& l : clean) if (l == 1) l = 0;
        const fs::path out = base / "vel_clean.RDA";
        assert(sci::l3::RdaWriter::Write(out.string(), make_frame(154, clean)));
        const Parsed p = parse(inflate_file(out), total);
        assert(!p.meta.contains("rf"));
        assert(p.rf.empty());
    }

    // 3. RdaWriter, reflectivity: level 1 is not a range-fold flag here.
    {
        const fs::path out = base / "ref.RDA";
        assert(sci::l3::RdaWriter::Write(out.string(), make_frame(153, levels)));
        const Parsed p = parse(inflate_file(out), total);
        assert(!p.meta.contains("rf"));
        assert(p.rf.empty());
    }

    // 4. FrameStorageManager (the live daemon's path).
    {
        sci::l3::FrameStorageManager storage(base.string(), 1);
        std::vector<uint8_t> mask((total + 7) / 8, 0);
        std::vector<uint16_t> values;
        for (uint32_t i = 0; i < total; ++i) {
            if (levels[i] > 1) {
                mask[i >> 3] |= static_cast<uint8_t>(0x80u >> (i & 7));
                values.push_back(levels[i]);
            }
        }
        const auto rf = sci::l3::BuildRangeFoldMask(levels, total);
        const std::string ts = "20230325_234500";
        assert(storage.save_frame_bitmask("KDGX", 154, "N0G", ts, 0.5f, 2, 6, 0.25f, 0.0f,
                                          mask, values, 8, true, -64.5f, 63.0f, nullptr,
                                          false, rf));
        const Parsed p = parse(inflate_file(base / "KDGX" / "super_res_velocity" / ts / "0.5.RDA"), total);
        assert(p.meta["rf"] == 2);
        for (uint32_t i = 0; i < total; ++i) assert(bit(p.rf, i) == (levels[i] == 1));

        // A mask of the wrong size is dropped, never written malformed.
        assert(storage.save_frame_bitmask("KDGX", 154, "N0G", "20230325_235000", 0.5f, 2, 6, 0.25f,
                                          0.0f, mask, values, 8, true, -64.5f, 63.0f, nullptr,
                                          false, std::vector<uint8_t>(5, 0xff)));
        const Parsed bad = parse(
            inflate_file(base / "KDGX" / "super_res_velocity" / "20230325_235000" / "0.5.RDA"), total);
        assert(!bad.meta.contains("rf"));
        assert(bad.rf.empty());
    }

    fs::remove_all(base);
    return 0;
}
