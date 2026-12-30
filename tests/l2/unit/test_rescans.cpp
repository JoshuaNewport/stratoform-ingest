// Low rescans (SAILS, MESO-SAILS, MRLE): which sweeps are one, and how long
// their frames are kept.
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "sci/l2/FrameEncoder.h"
#include "sci/l2/FrameStorageManager.h"

using namespace sci::l2;
namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (ok) return;
    std::cerr << "FAILED: " << what << "\n";
    ++failures;
}

// "0.5@0" is the scan's own tilt from sweep 0; "0.5@4r" a rescan.
std::string picks(const std::vector<float>& angles, const std::vector<size_t>& gates) {
    std::string out;
    for (const TiltPick& p : pick_tilts(angles, [&](size_t i) { return gates[i]; })) {
        out += (out.empty() ? "" : " ") + rda_tilt_name(p.tilt) + "@" + std::to_string(p.sweep) +
               (p.rescan_start >= 0 ? "r" : "");
    }
    return out;
}

void test_picks() {
    // Split cuts, one rescan. Reflectivity: most gates in the first half.
    const std::vector<float> sails = {0.48f, 0.48f, 0.88f, 0.88f, 1.32f, 0.44f, 0.48f, 1.8f};
    check(picks(sails, {100, 60, 100, 60, 100, 100, 60, 100}) == "0.5@0 0.9@2 1.3@4 1.8@7 0.4@5r", "SAILS");
    // Velocity: only in the second half.
    check(picks(sails, {0, 100, 0, 100, 100, 0, 100, 100}) == "0.5@1 0.9@3 1.3@4 1.8@7 0.4@6r", "SAILS velocity");
    // A rescan with more gates does not take the scan's own tilt.
    check(picks({0.5f, 0.9f, 0.5f}, {100, 100, 200}) == "0.5@0 0.9@1 0.5@2r", "a fuller rescan");
    // Several cuts repeated, and the last sweep of the volume.
    check(picks({0.5f, 0.9f, 1.3f, 3.1f, 0.5f, 0.9f, 1.3f, 4.0f, 0.5f}, std::vector<size_t>(9, 10)) ==
              "0.5@0 0.9@1 1.3@2 3.1@3 4.0@7 0.5@4r 0.9@5r 1.3@6r 0.5@8r", "MRLE");
    // Low sites: 0.0 and 0.3 are different cuts.
    check(picks({0.0f, 0.3f, 0.5f, 0.9f, 0.02f}, std::vector<size_t>(5, 10)) ==
              "0.0@0 0.3@1 0.5@2 0.9@3 0.0@4r", "low site");
    // Coming down to an angle not scanned before is not a rescan.
    check(picks({0.5f, 2.4f, 1.3f}, {10, 10, 10}) == "0.5@0 1.3@2 2.4@1", "a new angle");
    check(picks({0.5f, 0.9f, 0.5f}, {10, 10, 0}) == "0.5@0 0.9@1", "a rescan without this moment");
    check(picks({}, {}).empty(), "no sweeps");
}

void test_retention() {
    const fs::path root = fs::temp_directory_path() / "l2_unit_rescans";
    fs::remove_all(root);
    {
        FrameStorageManager storage(root.string());
        const std::vector<uint8_t> payload(64, 1);
        auto have = [&](const std::string& ts) { return storage.has_frame_file("KTST", "reflectivity", ts, "0.5"); };
        for (const char* hour : {"10", "11", "12"}) {
            const std::string scan = std::string("20260101_") + hour + "0000";
            storage.save_encoded_frame("KTST", "reflectivity", scan, "0.5", payload);
            for (const char* minute : {"02", "04"}) {
                storage.save_encoded_frame("KTST", "reflectivity", std::string("20260101_") + hour + minute + "00",
                                           "0.5", payload, scan);
            }
        }
        check(storage.has_timestamp_product("KTST", "reflectivity", "20260101_120000"), "a scan is indexed");
        check(!storage.has_timestamp_product("KTST", "reflectivity", "20260101_120200"),
              "a rescan is not listed as a scan");
        check(storage.get_frame_count() == 9, "nine frames");
        storage.cleanup_old_frames(2);
        check(!have("20260101_100000") && !have("20260101_100200") && !have("20260101_100400"),
              "the oldest scan goes with its rescans");
        check(have("20260101_110000") && have("20260101_110200") && have("20260101_110400") &&
                  have("20260101_120000") && have("20260101_120400"), "rescans do not use up the scans kept");
        check(storage.get_frame_count() == 6, "six frames left");
        check(storage.remove_frame_file("KTST", "reflectivity", "20260101_120400", "0.5"), "remove a rescan");
        storage.cleanup_old_frames(1);
        check(!have("20260101_110200") && have("20260101_120000") && have("20260101_120200"), "one scan left");
    }
    fs::remove_all(root);
}

} // namespace

int main() {
    test_picks();
    test_retention();
    if (failures == 0) std::cout << "OK\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
