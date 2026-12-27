// Truncated bzip2 input must make the decompressor give up, not spin.
// libbz2 answers a cut-short stream with BZ_OK and no progress on every call,
// which used to hang auto_decompress (and the fetch thread) forever. A
// watchdog alarm turns a regression into a test failure instead of a hang.
#include <bzlib.h>
#include <unistd.h>

#include <cassert>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "sci/l2/DecompressionUtils.h"

using sci::l2::RadarDecompression::auto_decompress;

namespace {

void onAlarm(int) {
    const char msg[] = "test_truncated_bzip2: timed out (decompressor loop did not end)\n";
    (void)!write(2, msg, sizeof msg - 1);
    _exit(1);
}

// Deterministic, not very compressible payload so the stream has several
// bzip2 blocks' worth of work and truncation lands mid-data.
std::vector<uint8_t> payload(size_t n, uint32_t seed) {
    std::vector<uint8_t> out(n);
    uint32_t x = seed;
    for (auto& b : out) {
        x = x * 1664525u + 1013904223u;
        b = static_cast<uint8_t>((x >> 24) & 0x3f);
    }
    return out;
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

void appendRecord(std::vector<uint8_t>& file, const std::vector<uint8_t>& block, uint32_t claimedSize) {
    file.push_back(static_cast<uint8_t>(claimedSize >> 24));
    file.push_back(static_cast<uint8_t>(claimedSize >> 16));
    file.push_back(static_cast<uint8_t>(claimedSize >> 8));
    file.push_back(static_cast<uint8_t>(claimedSize));
    file.insert(file.end(), block.begin(), block.end());
}

std::vector<uint8_t> volumeHeader() {
    std::vector<uint8_t> h(sci::l2::RadarDecompression::VOLUME_HEADER_SIZE, 0);
    std::memcpy(h.data(), "AR2V0006.001", 12);
    std::memcpy(h.data() + 20, "KTLX", 4);
    return h;
}

void testPlainRoundTrip() {
    const auto raw = payload(200000, 1);
    std::vector<uint8_t> out;
    assert(auto_decompress(bz2(raw), out));
    assert(out == raw);
    std::puts("ok: complete .bz2 round trip");
}

void testPlainTruncated() {
    auto z = bz2(payload(200000, 2));
    for (size_t keep : {z.size() / 2, z.size() - 1, size_t{64}}) {
        std::vector<uint8_t> cut(z.begin(), z.begin() + static_cast<long>(keep));
        std::vector<uint8_t> out;
        assert(!auto_decompress(cut, out));
        assert(out.empty());
    }
    std::puts("ok: truncated .bz2 fails instead of hanging");
}

void testLdmTruncatedLastRecord() {
    const auto first = payload(150000, 3);
    const auto second = payload(150000, 4);
    const auto z1 = bz2(first);
    const auto z2 = bz2(second);

    // Complete file decodes both records.
    std::vector<uint8_t> file = volumeHeader();
    appendRecord(file, z1, static_cast<uint32_t>(z1.size()));
    appendRecord(file, z2, static_cast<uint32_t>(z2.size()));
    std::vector<uint8_t> out;
    assert(auto_decompress(file, out));
    assert(out.size() == volumeHeader().size() + first.size() + second.size());

    // The second record's control word promises the full block, but the file
    // stops halfway through it: keep the header and the first record.
    std::vector<uint8_t> cut = volumeHeader();
    appendRecord(cut, z1, static_cast<uint32_t>(z1.size()));
    std::vector<uint8_t> half(z2.begin(), z2.begin() + static_cast<long>(z2.size() / 2));
    appendRecord(cut, half, static_cast<uint32_t>(z2.size()));
    out.clear();
    assert(auto_decompress(cut, out));
    const auto header = volumeHeader();
    assert(out.size() == header.size() + first.size());
    assert(std::equal(first.begin(), first.end(), out.begin() + static_cast<long>(header.size())));
    std::puts("ok: truncated last LDM record dropped, earlier records kept");
}

void testLdmTruncatedOnlyRecord() {
    const auto z = bz2(payload(150000, 5));
    std::vector<uint8_t> cut = volumeHeader();
    std::vector<uint8_t> half(z.begin(), z.begin() + static_cast<long>(z.size() / 3));
    appendRecord(cut, half, static_cast<uint32_t>(z.size()));
    std::vector<uint8_t> out;
    assert(!auto_decompress(cut, out));
    std::puts("ok: file whose only LDM record is truncated fails");
}

}  // namespace

int main() {
    std::signal(SIGALRM, onAlarm);
    alarm(30);
    testPlainRoundTrip();
    testPlainTruncated();
    testLdmTruncatedLastRecord();
    testLdmTruncatedOnlyRecord();
    std::puts("All truncated bzip2 tests passed");
    return 0;
}
