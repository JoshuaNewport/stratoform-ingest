// A volume fed chunk by chunk through StreamingVolume (as stratoform-l2 reads
// unidata-nexrad-level2-chunks) must give the same RDA frames as the archive
// file through build_rda_grids, byte for byte, and must publish tilts before
// the volume ends.
//
// Usage: test_streaming_volume <archive_file> [chunk_dir]
// Without chunk_dir the archive file is cut into chunks at its LDM record
// boundaries: the real-time bucket's S chunk is the volume header plus the
// first record, every other chunk one record.
#include <cassert>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "sci/l2/DecompressionUtils.h"
#include "sci/l2/FrameEncoder.h"
#include "sci/l2/RadarParser.h"
#include "sci/l2/StreamingVolume.h"

using namespace sci::l2;

namespace {

std::vector<uint8_t> read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::vector<std::vector<uint8_t>> cut_into_chunks(const std::vector<uint8_t>& file) {
    std::vector<std::vector<uint8_t>> chunks;
    size_t off = 24;
    bool first = true;
    while (off + 4 < file.size()) {
        const int32_t cw = static_cast<int32_t>((uint32_t(file[off]) << 24) | (uint32_t(file[off + 1]) << 16) |
                                                (uint32_t(file[off + 2]) << 8) | uint32_t(file[off + 3]));
        const size_t len = static_cast<size_t>(cw < 0 ? -static_cast<int64_t>(cw) : cw);
        if (len == 0 || off + 4 + len > file.size()) break;
        std::vector<uint8_t> chunk;
        if (first) chunk.assign(file.begin(), file.begin() + 24);
        chunk.insert(chunk.end(), file.begin() + off, file.begin() + off + 4 + len);
        chunks.push_back(std::move(chunk));
        off += 4 + len;
        first = false;
    }
    return chunks;
}

const std::vector<std::string> kProducts = {"reflectivity", "velocity", "spectrum_width",
                                            "differential_reflectivity", "differential_phase",
                                            "correlation_coefficient"};

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: " << argv[0] << " <archive_file> [chunk_dir]\n";
        return 2;
    }
    const auto file = read_file(argv[1]);
    assert(!file.empty());
    const std::string station = "TEST";
    const std::string timestamp = "20260101_000000";

    std::vector<std::vector<uint8_t>> chunks;
    if (argc > 2) {
        std::vector<std::filesystem::path> paths;
        for (const auto& e : std::filesystem::directory_iterator(argv[2])) paths.push_back(e.path());
        std::sort(paths.begin(), paths.end());
        for (const auto& p : paths) chunks.push_back(read_file(p.string()));
        // The chunks are the archive file.
        std::vector<uint8_t> joined;
        for (const auto& c : chunks) joined.insert(joined.end(), c.begin(), c.end());
        assert(joined == file);
    } else {
        chunks = cut_into_chunks(file);
    }
    assert(chunks.size() > 2);

    // Archive path.
    std::map<std::string, std::vector<uint8_t>> expected;  // product/rescan time/name -> payload
    size_t rescans = 0;
    auto frames = parse_nexrad_level2_multi(file, station, timestamp, kProducts, nullptr, false);
    for (const auto& p : kProducts) {
        const RadarFrame& frame = *frames.at(p);
        RdaBuildOptions options;
        options.rescans = true;
        build_rda_grids(frame, p, true, true, [&](const RdaGrid& g) {
            if (!g.rescan_time.empty()) ++rescans;
            expected[p + "/" + g.rescan_time + "/" + (g.volume ? std::string("volumetric") : rda_tilt_name(g.tilt))] =
                encode_rda_payload(g, station, p, g.rescan_time.empty() ? timestamp : g.rescan_time, frame.dualpol_meta);
            return true;
        }, {}, options);
        // Writing the rescans leaves the volume frame as it was.
        for (const auto& f : encode_rda_frames(frame, station, p, timestamp, false, true)) {
            assert(expected.at(p + "//volumetric") == f.rda);
        }
    }

    // Each run with 1 and 3 decompression threads.
    for (unsigned threads : {1u, 3u}) {
        RadarDecompression::set_decompress_threads(threads);
        StreamingVolume vol(station, timestamp, kProducts, true, true);
        std::map<std::string, std::vector<uint8_t>> got;
        size_t early = 0;
        int first_tilt_chunk = -1;
        for (size_t i = 0; i < chunks.size(); ++i) {
            const bool last = i + 1 == chunks.size();
            const bool ok = vol.add_chunk(chunks[i].data(), chunks[i].size(), i == 0, last);
            assert(ok);
            for (auto& f : vol.take_frames()) {
                if (!last) {
                    ++early;
                    assert(!f.volume);
                    if (first_tilt_chunk < 0) first_tilt_chunk = static_cast<int>(i);
                }
                got[f.product + "/" + f.rescan_time + "/" + f.name] = std::move(f.payload);
            }
            for (const auto& f : vol.take_stale_tilts()) got.erase(f.product + "/" + f.rescan_time + "/" + f.name);
        }
        assert(vol.finished() && !vol.failed());
        assert(vol.memory_bytes() == 0);
        if (got.size() != expected.size()) {
            std::cerr << "frame count " << got.size() << " != " << expected.size() << "\n";
            return 1;
        }
        for (const auto& [k, v] : expected) {
            auto it = got.find(k);
            if (it == got.end() || it->second != v) {
                std::cerr << "frame differs: " << k << "\n";
                return 1;
            }
        }
        assert(early > 0);
        std::cout << "threads " << threads << ": " << expected.size() << " frames identical, " << rescans << " of rescans; " << early
                  << " tilt frames before the last of " << chunks.size() << " chunks (first after chunk "
                  << first_tilt_chunk + 1 << ")\n";
    }

    // A cut-short chunk is refused and the volume is marked failed.
    {
        StreamingVolume vol(station, timestamp, kProducts, true, true);
        assert(vol.add_chunk(chunks[0].data(), chunks[0].size(), true, false));
        std::vector<uint8_t> cut(chunks[1].begin(), chunks[1].begin() + chunks[1].size() / 2);
        assert(!vol.add_chunk(cut.data(), cut.size(), false, false));
        assert(vol.failed());
    }
    std::cout << "OK" << std::endl;
    return 0;
}
