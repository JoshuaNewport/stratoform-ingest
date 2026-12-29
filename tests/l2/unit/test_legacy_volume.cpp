// Volumes from before Build 10 (2008) use Message 1, and the archive bucket
// stores many volumes as whole-file gzip with uncompressed records inside.
// Build a small Message 1 volume in memory (two split cuts at 0.5 deg and a
// batch cut at 1.5 deg), then check that it parses raw and gzipped, with the
// right tilts, ranges, values and Nyquist, and that sci_l2_decode alone
// encodes its RDA frames. Links sci_l2_decode only, which also checks that
// the library is self-contained.
#include <sys/resource.h>
#include <zlib.h>

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "sci/l2/FrameEncoder.h"
#include "sci/l2/RadarParser.h"

using namespace sci::l2;

namespace {

constexpr size_t kRecord = 2432;

void be16(std::vector<uint8_t>& b, size_t at, uint16_t v) {
    b[at] = uint8_t(v >> 8);
    b[at + 1] = uint8_t(v);
}

uint16_t angle(float deg) { return uint16_t(std::lround(deg * 32768.0f / 180.0f)); }

struct Cut {
    float elevation;
    uint16_t number;
    bool ref, doppler;
};

// REF 30 dBZ at gates 10..20, VEL -10 m/s at Doppler gates 40..60, SW 3 m/s.
// hugeSteps: Doppler radials after the first 10 claim 65 km gates, as a
// corrupt volume can; the frame keeps the first radial's 250 m.
std::vector<uint8_t> buildVolume(bool hugeSteps = false) {
    std::vector<uint8_t> v(24, 0);
    std::memcpy(v.data(), "AR2V0001.050", 12);
    const Cut cuts[] = {{0.5f, 1, true, false}, {0.5f, 2, false, true}, {1.5f, 3, true, true}};
    uint16_t seq = 0;
    for (const Cut& c : cuts) {
        for (int r = 0; r < 360; ++r) {
            std::vector<uint8_t> rec(kRecord, 0);
            const size_t h = 12;  // after the CTM bytes
            be16(rec, h + 0, 1208);  // message size in halfwords
            rec[h + 3] = 1;          // message type 1
            be16(rec, h + 4, seq++);
            be16(rec, h + 6, 13000);
            be16(rec, h + 12, 1);  // one segment
            be16(rec, h + 14, 1);
            const size_t p = h + 16;  // data header
            be16(rec, p + 6, c.doppler ? 1480 : 4660);
            be16(rec, p + 8, angle(r + 0.5f));
            be16(rec, p + 12, r == 0 ? (c.number == 1 ? 3 : 0) : 1);
            be16(rec, p + 14, angle(c.elevation));
            be16(rec, p + 16, c.number);
            be16(rec, p + 18, 0);
            be16(rec, p + 20, uint16_t(int16_t(-375)));
            be16(rec, p + 22, 1000);
            be16(rec, p + 24, hugeSteps && c.doppler && r >= 10 ? 65535 : 250);
            be16(rec, p + 26, c.ref ? 460 : 0);
            be16(rec, p + 28, c.doppler ? 920 : 0);
            uint16_t at = 100;
            if (c.ref) {
                be16(rec, p + 36, at);
                for (int g = 10; g <= 20; ++g) rec[p + at + g] = 66 + 2 * 30;
                at += 460;
            }
            if (c.doppler) {
                be16(rec, p + 38, at);
                for (int g = 40; g <= 60; ++g) rec[p + at + g] = 129 - 2 * 10;
                // Far gates on the corrupt radials: ~60 000 km out.
                if (hugeSteps && r >= 10)
                    for (int g = 900; g < 920; ++g) rec[p + at + g] = 129 - 2 * 10;
                at += 920;
                be16(rec, p + 40, at);
                for (int g = 40; g <= 60; ++g) rec[p + at + g] = 129 + 2 * 3;
                be16(rec, p + 42, 2);
                be16(rec, p + 60, 2610);
            }
            v.insert(v.end(), rec.begin(), rec.end());
        }
    }
    return v;
}

std::vector<uint8_t> gzip(const std::vector<uint8_t>& in) {
    z_stream zs{};
    assert(deflateInit2(&zs, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    std::vector<uint8_t> out(deflateBound(&zs, uLong(in.size())));
    zs.next_in = const_cast<Bytef*>(in.data());
    zs.avail_in = uInt(in.size());
    zs.next_out = out.data();
    zs.avail_out = uInt(out.size());
    assert(deflate(&zs, Z_FINISH) == Z_STREAM_END);
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

void check(const std::vector<uint8_t>& data, const char* what) {
    auto frames = parse_nexrad_level2_multi(data, "KTLX", "20050510_230507",
                                            {"reflectivity", "velocity", "spectrum_width"}, nullptr, false);
    assert(frames.size() == 3);
    const RadarFrame& ref = *frames.at("reflectivity");
    const RadarFrame& vel = *frames.at("velocity");
    const RadarFrame& sw = *frames.at("spectrum_width");

    assert(ref.available_tilts.size() == 2);
    assert(std::fabs(ref.available_tilts[0] - 0.5f) < 0.02f && std::fabs(ref.available_tilts[1] - 1.5f) < 0.02f);
    assert(ref.gate_spacing_meters == 1000.0f && ref.first_gate_meters == 0.0f);
    assert(vel.gate_spacing_meters == 250.0f && vel.first_gate_meters == -375.0f);

    // Surveillance cut: 360 radials x 11 gates of 30 dBZ, nothing else.
    assert(ref.sweeps.size() == 3 && ref.sweeps[0].bins.size() == 360 * 11 * 3);
    assert(ref.sweeps[0].bins[2] == 30.0f && ref.sweeps[0].bins[1] == 10000.0f);
    assert(ref.sweeps[1].bins.empty());

    // Doppler cut: VEL and SW, with the cut's Nyquist velocity.
    assert(vel.sweeps[0].bins.empty() && vel.sweeps[1].bins.size() == 360 * 21 * 3);
    assert(vel.sweeps[1].bins[2] == -10.0f && vel.sweeps[1].bins[1] == -375.0f + 40 * 250.0f);
    assert(std::fabs(vel.sweeps[1].nyquist_velocity - 26.1f) < 0.01f);
    assert(sw.sweeps[1].bins[2] == 3.0f);

    // RDA frames from the decode library alone: one tilt frame per angle,
    // velocity taken from the Doppler cut.
    auto rda = encode_rda_frames(vel, "KTLX", "velocity", "20050510_230507", true, false);
    assert(rda.size() == 2);
    uint32_t meta = 0;
    std::memcpy(&meta, rda[0].rda.data(), 4);
    const std::string json(reinterpret_cast<const char*>(rda[0].rda.data() + 4), meta);
    assert(json.find("\"p\":\"velocity\"") != std::string::npos && json.find("\"gs\":250.0") != std::string::npos);
    std::printf("ok: %s\n", what);
}

}  // namespace

int main() {
    const std::vector<uint8_t> raw = buildVolume();
    check(raw, "uncompressed Message 1 volume");
    check(gzip(raw), "gzipped Message 1 volume");

    // A gzip stream cut short must fail, not parse a partial volume.
    std::vector<uint8_t> cut = gzip(raw);
    cut.resize(cut.size() / 2);
    auto frames = parse_nexrad_level2_multi(cut, "KTLX", "t", {"reflectivity"}, nullptr, false);
    assert(frames.empty() || frames.begin()->second->sweeps.empty());
    std::printf("ok: truncated gzip rejected\n");

    // Corrupt gate geometry must not make the dealiaser allocate a grid of
    // hundreds of millions of cells (found by fuzzing: 24 GB). Run it under
    // a 512 MB address-space limit.
    {
        struct rlimit lim{size_t(512) << 20, size_t(512) << 20};
        setrlimit(RLIMIT_AS, &lim);
        auto bad = parse_nexrad_level2_multi(buildVolume(true), "KTLX", "t", {"velocity"}, nullptr, false);
        assert(bad.size() == 1);
        auto rda = encode_rda_frames(*bad.at("velocity"), "KTLX", "velocity", "t", true, false);
        assert(!rda.empty());
        std::printf("ok: corrupt gate spacing does not blow up the dealiaser\n");
    }
    return 0;
}
