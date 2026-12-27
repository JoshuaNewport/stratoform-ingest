// Level III parser on tiny, truncated and garbage input: it must reject the
// data without reading out of bounds (decompressed data under 14 bytes used
// to make the anchor scan wrap around and crash the daemon).
#include "sci/l3/LevelIII_Parser.h"
#include "sci/core/ZlibUtils.h"

#include <zlib.h>

#include <cassert>
#include <cstdint>
#include <iostream>
#include <random>
#include <string>
#include <vector>

using sci::l3::Parser;

static std::vector<uint8_t> zlib_compress(const std::vector<uint8_t>& raw) {
    uLongf len = compressBound(static_cast<uLong>(raw.size()));
    std::vector<uint8_t> out(len);
    assert(compress(out.data(), &len, raw.data(), static_cast<uLong>(raw.size())) == Z_OK);
    out.resize(len);
    return out;
}

static std::vector<uint8_t> with_wmo_header(const std::vector<uint8_t>& body) {
    const std::string header = "\x01\r\r\n000 \r\r\nSDUS54 KOUN 270000\r\r\nN0BTLX\r\r\n";
    std::vector<uint8_t> out(header.begin(), header.end());
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

static void expect_rejected(const std::vector<uint8_t>& bytes, const char* what, size_t n) {
    Parser parser;
    if (parser.LoadData(bytes)) {
        std::cerr << "accepted " << what << " of size " << n << std::endl;
        assert(false);
    }
}

int main() {
    // Empty input.
    expect_rejected({}, "empty input", 0);

    std::mt19937 rng(12345);
    for (size_t n = 1; n < 120; ++n) {
        // Raw (uncompressed) bodies with and without a WMO header.
        for (uint8_t fill : {uint8_t{0x00}, uint8_t{0xFF}, uint8_t{0x41}}) {
            std::vector<uint8_t> raw(n, fill);
            expect_rejected(raw, "raw fill", n);
            expect_rejected(with_wmo_header(raw), "WMO + raw fill", n);
        }
        std::vector<uint8_t> random(n);
        for (auto& b : random) b = static_cast<uint8_t>(rng());
        // Keep random bytes from looking like a compression start: those
        // inputs take the zlib path, covered below.
        if (random[0] == 0x78 || random[0] == 0x1f) random[0] = 0x00;
        expect_rejected(random, "raw random", n);
        expect_rejected(with_wmo_header(random), "WMO + raw random", n);

        // A zlib member that inflates to n bytes (the crash in #12 for n < 14),
        // bare and after a WMO header; a divider in the middle too.
        std::vector<uint8_t> payload(n, 0x00);
        if (n > 4) { payload[n / 2] = 0xFF; payload[n / 2 + 1] = 0xFF; }
        expect_rejected(zlib_compress(payload), "zlib", n);
        expect_rejected(with_wmo_header(zlib_compress(payload)), "WMO + zlib", n);

        // gzip member of the same payload.
        auto gz = sci::core::ZlibUtils::gzip_compress(payload.data(), payload.size());
        assert(!gz.empty());
        expect_rejected(std::vector<uint8_t>(gz.begin(), gz.end()), "gzip", n);
    }

    // Truncated / corrupt zlib streams.
    std::vector<uint8_t> big(4096, 0x11);
    auto z = zlib_compress(big);
    for (size_t cut = 1; cut < z.size(); cut += 3) {
        expect_rejected(std::vector<uint8_t>(z.begin(), z.begin() + cut), "truncated zlib", cut);
    }
    std::vector<uint8_t> garbage_z = {0x78, 0x9c, 0xFF, 0xFF, 0x00, 0x01, 0x02};
    expect_rejected(garbage_z, "corrupt zlib", garbage_z.size());

    std::cout << "✅ Level III parser short-input tests passed" << std::endl;
    return 0;
}
