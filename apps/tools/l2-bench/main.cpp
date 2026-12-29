// l2-bench - time each stage of the stratoform-l2 pipeline on one Level II
// volume: bzip2 decompression, message parsing, velocity dealiasing, RDA
// gridding/packing and gzip. Nothing is written to disk.
//
//   l2-bench <level2_file> [--products a,b,..] [--repeat N] [--3d]
#include <sys/resource.h>

#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "sci/core/ZlibUtils.h"
#include "sci/l2/Dealias.h"
#include "sci/l2/DecompressionUtils.h"
#include "sci/l2/FrameEncoder.h"
#include "sci/l2/RadarParser.h"

using namespace sci::l2;
using Clock = std::chrono::steady_clock;

namespace {

double cpu_seconds() {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
}

long peak_rss_kb() {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_maxrss;
}

struct Stage {
    double wall = 0, cpu = 0;
};

class Timer {
public:
    explicit Timer(Stage& s) : s_(s), w0_(Clock::now()), c0_(cpu_seconds()) {}
    ~Timer() {
        s_.wall += std::chrono::duration<double>(Clock::now() - w0_).count();
        s_.cpu += cpu_seconds() - c0_;
    }
private:
    Stage& s_;
    Clock::time_point w0_;
    double c0_;
};

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    for (std::string item; std::getline(ss, item, ',');) if (!item.empty()) out.push_back(item);
    return out;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <level2_file> [--products a,b] [--repeat N] [--3d]\n";
        return 1;
    }
    std::vector<std::string> products = {"reflectivity", "velocity", "spectrum_width",
                                         "differential_reflectivity", "differential_phase",
                                         "correlation_coefficient"};
    int repeat = 1;
    bool gen3d = false;
    bool levels = false;
    std::map<int, size_t> level_bytes;
    size_t raw_bytes = 0;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--products" && i + 1 < argc) products = split(argv[++i]);
        else if (a == "--repeat" && i + 1 < argc) repeat = std::stoi(argv[++i]);
        else if (a == "--3d") gen3d = true;
        else if (a == "--levels") levels = true;
    }
    std::ifstream f(argv[1], std::ios::binary);
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (raw.empty()) { std::cerr << "cannot read " << argv[1] << "\n"; return 1; }

    std::map<std::string, Stage> st;
    size_t out_bytes = 0, frames_out = 0;
    for (int r = 0; r < repeat; ++r) {
        std::vector<uint8_t> dec;
        { Timer t(st["1 decompress"]); RadarDecompression::auto_decompress(raw, dec); }
        std::unordered_map<std::string, std::unique_ptr<RadarFrame>> frames;
        { Timer t(st[gen3d ? "2 parse (+3d)" : "2 parse"]);
          frames = parse_nexrad_level2_multi(dec, "X", "20260101_000000", products, nullptr, gen3d); }
        if (r == 0) {
            size_t bin_bytes = 0, sweeps_n = 0;
            for (auto& [k, fr] : frames) for (auto& sw : fr->sweeps) { bin_bytes += sw.bins.capacity() * 4; ++sweeps_n; }
            std::cout << "  parsed bins " << bin_bytes / 1e6 << " MB in " << sweeps_n << " sweeps; decompressed " << dec.size() / 1e6 << " MB\n";
        }
        for (const auto& p : products) {
            auto it = frames.find(p);
            if (it == frames.end() || !it->second) continue;
            const RadarFrame& fr = *it->second;
            if (p == "velocity") {
                Timer t(st["3 dealias (velocity, all sweeps)"]);
                for (const auto& sw : fr.sweeps) {
                    RadarFrame::Sweep copy = sw;
                    dealias_sweep(copy, fr.gate_spacing_meters, fr.first_gate_meters);
                }
            }
            std::vector<std::vector<uint8_t>> payloads;
            { Timer t(st["4 grid+pack+encode (incl. chosen-sweep dealias)"]);
              build_rda_grids(fr, p, true, true, [&](const RdaGrid& g) {
                  payloads.push_back(encode_rda_payload(g, "X", p, "20260101_000000", fr.dualpol_meta));
                  return true;
              }); }
            { Timer t(st["5 gzip level 9"]);
              for (auto& pl : payloads) {
                  auto z = sci::core::ZlibUtils::gzip_compress(pl.data(), pl.size(), sci::core::ZlibUtils::kGzipBestCompression);
                  out_bytes += z.size(); ++frames_out;
              } }
            if (levels) {
                for (int lv : {1, 3, 4, 5, 6, 9}) {
                    for (size_t i = 0; i < payloads.size(); ++i) {
                        const bool vol = i + 1 == payloads.size();
                        auto& s = st["6 gzip L" + std::to_string(lv) + (vol ? " volume" : " tilts")];
                        Timer t(s);
                        level_bytes[lv * 2 + vol] += sci::core::ZlibUtils::gzip_compress(payloads[i].data(), payloads[i].size(), lv).size();
                    }
                }
                for (auto& pl : payloads) raw_bytes += pl.size();
            }
        }
    }
    std::cout << std::fixed << std::setprecision(3);
    std::cout << argv[1] << " (" << raw.size() / 1e6 << " MB), " << products.size() << " products, "
              << frames_out / repeat << " frames, " << out_bytes / repeat / 1e6 << " MB gz\n";
    for (auto& [k, s] : st)
        std::cout << "  " << std::left << std::setw(48) << k << " wall " << s.wall / repeat << " s  cpu " << s.cpu / repeat << " s\n";
    if (levels) {
        std::cout << "  uncompressed RDA " << raw_bytes / repeat / 1e6 << " MB\n";
        for (auto& [k, b] : level_bytes)
            std::cout << "  L" << k / 2 << (k % 2 ? " volume " : " tilts  ") << b / repeat / 1e6 << " MB\n";
    }
    std::cout << "  peak RSS " << peak_rss_kb() / 1024 << " MB\n";
}
