// A compressed Level III product whose message header claims fewer bytes than
// the bzip2 stream needs (corrupt header or truncated object) must be
// rejected, not spin: libbz2 answers a cut-short stream with BZ_OK and no
// progress on every call, which used to pin a fetch thread at 100% CPU
// forever. A watchdog alarm turns a regression into a failure, not a hang.
#include "sci/l3/LevelIII_Parser.h"

#include <bzlib.h>
#include <unistd.h>

#include <cassert>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

using sci::l3::Parser;

namespace {

void onAlarm(int) {
    const char msg[] = "test_parser_truncated_bzip2: timed out (bzip2 loop did not end)\n";
    (void)!write(2, msg, sizeof msg - 1);
    _exit(1);
}

void put16(std::vector<uint8_t>& v, size_t at, uint16_t x) {
    v[at] = static_cast<uint8_t>(x >> 8);
    v[at + 1] = static_cast<uint8_t>(x);
}

void put32(std::vector<uint8_t>& v, size_t at, uint32_t x) {
    put16(v, at, static_cast<uint16_t>(x >> 16));
    put16(v, at + 2, static_cast<uint16_t>(x));
}

std::vector<uint8_t> bz2(const std::vector<uint8_t>& in) {
    unsigned int len = static_cast<unsigned int>(in.size() + in.size() / 100 + 600);
    std::vector<uint8_t> out(len);
    const int ret = BZ2_bzBuffToBuffCompress(reinterpret_cast<char*>(out.data()), &len,
                                             const_cast<char*>(reinterpret_cast<const char*>(in.data())),
                                             static_cast<unsigned int>(in.size()), 9, 0, 0);
    assert(ret == BZ_OK);
    out.resize(len);
    return out;
}

// Message header (18 bytes) + PDB (102 bytes) of a compressed super-res
// reflectivity product (code 153, HW 51 = 1), followed by `stream`, with the
// header's message length claiming `claimed` bytes of compressed data.
// A WMO/AWIPS header comes first, as in the bucket objects.
std::vector<uint8_t> product(const std::vector<uint8_t>& stream, uint32_t claimed) {
    const std::string wmo = "\x01\r\r\n000 \r\r\nSDUS54 KOUN 270000\r\r\nN0BTLX\r\r\n";
    std::vector<uint8_t> msg(120, 0);
    put16(msg, 0, 153);              // message code
    put32(msg, 8, 120 + claimed);    // length of message
    put16(msg, 18, 0xFFFF);          // PDB block divider
    put16(msg, 18 + 12, 153);        // product code (HW 16)
    put16(msg, 18 + (51 - 10) * 2, 1);  // HW 51: compressed
    put32(msg, 18 + (55 - 10) * 2, 60);  // offset to symbology (halfwords)
    msg.insert(msg.end(), stream.begin(), stream.end());
    msg.insert(msg.begin(), wmo.begin(), wmo.end());
    return msg;
}

}  // namespace

int main() {
    std::signal(SIGALRM, onAlarm);
    alarm(30);

    std::vector<uint8_t> payload(200000);
    uint32_t x = 7;
    for (auto& b : payload) {
        x = x * 1664525u + 1013904223u;
        b = static_cast<uint8_t>((x >> 24) & 0x3f);
    }
    const std::vector<uint8_t> stream = bz2(payload);
    assert(stream.size() > 1000);

    // The header claims less than the stream needs: the decoder runs out of
    // input mid-stream. The point is that LoadData returns; the header and
    // PDB are valid, so it may report success, but no radial data comes out.
    for (uint32_t claimed : {uint32_t{1}, uint32_t{10}, uint32_t{100},
                             static_cast<uint32_t>(stream.size() / 2),
                             static_cast<uint32_t>(stream.size() - 1)}) {
        Parser parser;
        if (parser.LoadData(product(stream, claimed))) {
            assert(parser.ExtractRadarFrame().ray_count == 0);
        }
    }

    // The object itself is cut short and the header claims the full length:
    // the read fails and no radial data comes out.
    {
        std::vector<uint8_t> cut = product(stream, static_cast<uint32_t>(stream.size()));
        cut.resize(cut.size() - stream.size() / 3);
        Parser parser;
        if (parser.LoadData(cut)) {
            assert(parser.ExtractRadarFrame().ray_count == 0);
        }
    }

    std::cout << "test_parser_truncated_bzip2: OK" << std::endl;
    return 0;
}
