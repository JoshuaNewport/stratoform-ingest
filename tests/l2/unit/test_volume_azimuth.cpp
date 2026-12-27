// 1-degree sweeps must land on the right rays of the 0.5-degree volume grid.
// Radial azimuths are beam centres: a 1-degree radial at k + 0.5 covers
// [k, k+1) and must fill volume rays 2k and 2k+1 (it used to fill 2k+1 and
// 2k+2, half a degree off). Super-res radials at k + 0.25 / k + 0.75 fill
// rays 2k / 2k+1. Azimuth fractions are the ones seen in real KTLX data.
#include "sci/l2/FrameStorageManager.h"
#include "sci/l2/FrameWriter.h"

#include <nlohmann/json.hpp>
#include <zlib.h>

#include <cassert>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static std::vector<uint8_t> gunzip(const fs::path& path) {
    gzFile f = gzopen(path.string().c_str(), "rb");
    assert(f != nullptr);
    std::vector<uint8_t> out;
    uint8_t buf[65536];
    int n;
    while ((n = gzread(f, buf, sizeof buf)) > 0) out.insert(out.end(), buf, buf + n);
    gzclose(f);
    return out;
}

int main() {
    using sci::l2::RadarFrame;
    const fs::path base = fs::temp_directory_path() / "sci_test_l2_volume_azimuth";
    fs::remove_all(base);

    RadarFrame frame;
    frame.ngates = 1;
    frame.gate_spacing_meters = 250.0f;
    frame.first_gate_meters = 2125.0f;
    frame.available_tilts = {0.5f, 1.8f};

    // Value of a radial: increases with azimuth, distinct per ray.
    auto dbz = [](int ray, int rays) { return -20.0f + 90.0f * ray / rays; };

    RadarFrame::Sweep superRes;
    superRes.elevation_deg = 0.5f;
    superRes.ray_count = 720;
    for (int r = 0; r < 720; ++r) {
        // k + 0.24 / k + 0.74 (just below the quarter, as in real data)
        const float az = 0.5f * r + 0.24f;
        superRes.bins.insert(superRes.bins.end(), {az, frame.first_gate_meters, dbz(r, 720)});
    }
    RadarFrame::Sweep oneDeg;
    oneDeg.elevation_deg = 1.8f;
    oneDeg.ray_count = 360;
    for (int k = 0; k < 360; ++k) {
        // Centre jitter on both sides of k + 0.5.
        const float az = k + (k % 2 ? 0.53f : 0.49f);
        oneDeg.bins.insert(oneDeg.bins.end(), {az, frame.first_gate_meters, dbz(k, 360)});
    }
    frame.sweeps = {superRes, oneDeg};

    {
        sci::l2::FrameStorageManager storage(base.string());
        const auto result = sci::l2::write_rda_frames(storage, frame, "KTST", "reflectivity",
                                                      "20260209_162244", false, true);
        assert(result.volume);
    }

    const auto data = gunzip(base / "KTST" / "reflectivity" / "20260209_162244" / "volumetric.RDA");
    uint32_t metaSize = 0;
    std::memcpy(&metaSize, data.data(), 4);
    const auto meta = nlohmann::json::parse(data.begin() + 4, data.begin() + 4 + metaSize);
    assert(meta["r"] == 720 && meta["g"] == 1 && meta["b"] == 16);
    const size_t cells = 2 * 720;
    const uint8_t* bitmask = data.data() + 4 + metaSize;
    const uint8_t* values = bitmask + (cells + 7) / 8;
    std::vector<int> grid(cells, -1);
    size_t v = 0;
    for (size_t c = 0; c < cells; ++c) {
        if (bitmask[c / 8] & (1u << (7 - c % 8))) {
            grid[c] = values[2 * v] | (values[2 * v + 1] << 8);
            ++v;
        }
    }

    // Every cell of both tilts is filled.
    for (size_t c = 0; c < cells; ++c) assert(grid[c] >= 0);
    // Super-res: ray i holds radial i (strictly increasing values).
    for (int i = 1; i < 720; ++i) assert(grid[i] > grid[i - 1]);
    // 1-degree: rays 2k and 2k+1 hold radial k; ray 0 is radial 0 (the old
    // mapping put radial 359 there).
    const int* t1 = grid.data() + 720;
    for (int k = 0; k < 360; ++k) {
        assert(t1[2 * k] == t1[2 * k + 1]);
        if (k > 0) assert(t1[2 * k] > t1[2 * k - 1]);
    }

    fs::remove_all(base);
    std::cout << "test_volume_azimuth: OK" << std::endl;
    return 0;
}
