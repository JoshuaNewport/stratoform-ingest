// FrameEncoder: parsed frame -> RDA bytes, shared by the daemon
// (FrameStorageManager::save_frame_bitmask) and the app's archive playback.
// Checks the layout and that save_frame_bitmask stores exactly these bytes.
#include "sci/l3/FrameEncoder.h"
#include "sci/l3/FrameStorageManager.h"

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
using namespace sci::l3;

namespace {

std::vector<uint8_t> inflate_file(const fs::path& path) {
    gzFile f = gzopen(path.string().c_str(), "rb");
    assert(f != nullptr);
    std::vector<uint8_t> out;
    uint8_t buf[4096];
    int n;
    while ((n = gzread(f, buf, sizeof(buf))) > 0) out.insert(out.end(), buf, buf + n);
    gzclose(f);
    return out;
}

json metadata_of(const std::vector<uint8_t>& rda, uint32_t* size_out = nullptr) {
    uint32_t size;
    std::memcpy(&size, rda.data(), 4);
    if (size_out) *size_out = size;
    return json::parse(std::string(rda.begin() + 4, rda.begin() + 4 + size));
}

// 2 rays x 8 gates of super-res velocity (154): levels 0 and 1 are flags.
RadarFrame velocity_frame() {
    RadarFrame f;
    f.product_code = 154;
    f.ray_count = 2;
    f.gate_count = 8;
    f.elevation = 0.5f;
    f.gate_spacing = 0.25f;
    f.first_gate_dist = 0.0f;
    f.qmin = -64.5f;
    f.qmax = 63.0f;
    f.data = {0, 1, 2, 130, 255, 0, 0, 1,
              1, 1, 0, 0, 0, 0, 7, 0};
    f.level1_range_folded = true;
    return f;
}

void payload_packs_values_and_flags() {
    const SweepPayload p = BuildSweepPayload(velocity_frame(), 8);
    assert(p.storage_bits == 8 && !p.native16);
    assert(p.bitmask.size() == 2);
    assert(p.bitmask[0] == 0x38);  // bins 2, 3, 4
    assert(p.bitmask[1] == 0x02);  // bin 14
    assert((p.values == std::vector<uint16_t>{2, 130, 255, 7}));
    assert(p.rf_bitmask.size() == 2);
    assert(p.rf_bitmask[0] == 0x41);  // bins 1, 7
    assert(p.rf_bitmask[1] == 0xC0);  // bins 8, 9

    RadarFrame native = velocity_frame();
    native.storage_bits = 16;
    const SweepPayload p16 = BuildSweepPayload(native, 8);
    assert(p16.storage_bits == 16 && p16.native16);

    // Configured depth applies to ordinary products.
    assert(BuildSweepPayload(velocity_frame(), 16).storage_bits == 16);
}

void encode_layout() {
    const RadarFrame f = velocity_frame();
    SweepHeader h;
    h.station = "KDGX";
    h.product_code = f.product_code;
    h.awips = "N0G";
    h.timestamp = "20230325_010039";
    h.elevation = f.elevation;
    h.num_rays = f.ray_count;
    h.num_gates = f.gate_count;
    h.gate_spacing = f.gate_spacing;
    h.first_gate = f.first_gate_dist;
    h.qmin = f.qmin;
    h.qmax = f.qmax;
    const SweepPayload p = BuildSweepPayload(f, 8);
    const std::vector<uint8_t> rda = EncodeSweepRda(h, p);

    uint32_t meta_size;
    const json m = metadata_of(rda, &meta_size);
    assert(m["s"] == "KDGX" && m["awips"] == "N0G" && m["p"] == "super_res_velocity");
    assert(m["v"] == 4 && m["b"] == 8 && m["r"] == 2 && m["g"] == 8 && m["rf"] == 2);
    assert(rda.size() == 4 + meta_size + 2 + 4 + 2);
    const uint8_t* body = rda.data() + 4 + meta_size;
    assert(body[0] == 0x38 && body[1] == 0x02);
    assert(body[2] == 2 && body[3] == 130 && body[4] == 255 && body[5] == 7);
    assert(body[6] == 0x41 && body[7] == 0xC0);

    // 16-bit storage of 8-bit levels widens by 257; native 16-bit does not.
    SweepPayload wide = p;
    wide.storage_bits = 16;
    std::vector<uint8_t> w = EncodeSweepRda(h, wide);
    uint32_t wsize;
    metadata_of(w, &wsize);
    uint16_t first;
    std::memcpy(&first, w.data() + 4 + wsize + 2, 2);
    assert(first == 2 * 257);
    wide.native16 = true;
    w = EncodeSweepRda(h, wide);
    metadata_of(w, &wsize);
    std::memcpy(&first, w.data() + 4 + wsize + 2, 2);
    assert(first == 2);

    // A mask of the wrong size is dropped, not written malformed.
    SweepPayload bad = p;
    bad.rf_bitmask.push_back(0);
    const std::vector<uint8_t> nr = EncodeSweepRda(h, bad);
    assert(!metadata_of(nr).contains("rf"));
}

void daemon_stores_the_same_bytes() {
    const fs::path dir = fs::temp_directory_path() / "sci_frame_encoder_test";
    fs::remove_all(dir);
    {
        FrameStorageManager storage(dir.string(), 1);
        const RadarFrame f = velocity_frame();
        const SweepPayload p = BuildSweepPayload(f, 8);
        assert(storage.save_frame_bitmask("KDGX", f.product_code, "N0G", "20230325_010039", f.elevation,
                                          f.ray_count, f.gate_count, f.gate_spacing, f.first_gate_dist,
                                          p.bitmask, p.values, p.storage_bits, false, f.qmin, f.qmax,
                                          nullptr, p.native16, p.rf_bitmask));
        SweepHeader h;
        h.station = "KDGX";
        h.product_code = f.product_code;
        h.awips = "N0G";
        h.timestamp = "20230325_010039";
        h.elevation = f.elevation;
        h.num_rays = f.ray_count;
        h.num_gates = f.gate_count;
        h.gate_spacing = f.gate_spacing;
        h.first_gate = f.first_gate_dist;
        h.qmin = f.qmin;
        h.qmax = f.qmax;
        const fs::path stored = dir / "KDGX" / "super_res_velocity" / "20230325_010039" / "0.5.RDA";
        assert(inflate_file(stored) == EncodeSweepRda(h, p));
    }
    fs::remove_all(dir);
}

void names_and_elevations() {
    assert(SweepFileName(0.5f) == "0.5.RDA");
    assert(SweepFileName(0.0f) == "0.0.RDA");
    assert(SweepFileName(19.5f) == "19.5.RDA");
    assert(StoredElevation(134, 0.5f) == 0.0f);  // VIL/DVL: no tilt
    assert(StoredElevation(154, 0.5f) == 0.5f);
}

void rejects_garbage() {
    EncodedFrame out;
    std::string error;
    assert(!EncodeLevel3Product({}, "KDGX", "N0G", "20230325_010039", 8, out, &error));
    assert(!error.empty());
    std::vector<uint8_t> junk(4096, 0xAB);
    assert(!EncodeLevel3Product(junk, "KDGX", "N0G", "20230325_010039", 8, out, &error));
    ProductHeader header;
    assert(!PeekLevel3Product({}, header));
    assert(!PeekLevel3Product(junk, header));
}

} // namespace

int main() {
    payload_packs_values_and_flags();
    encode_layout();
    daemon_stores_the_same_bytes();
    names_and_elevations();
    rejects_garbage();
    return 0;
}
