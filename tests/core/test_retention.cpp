// Frame retention helpers (sci/core/Retention.h).
#include "sci/core/Retention.h"
#include "sci/core/DataRoot.h"

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;
using namespace sci::core;

static void touch(const fs::path& p) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << "x";
}

int main() {
    assert(is_frame_stamp("20261217_033000"));
    assert(!is_frame_stamp("20261217-033000"));
    assert(!is_frame_stamp("2026121_0330000"));
    assert(!is_frame_stamp("0.5"));

    assert(age_cutoff_stamp(0).empty());
    const std::string c24 = age_cutoff_stamp(24), c1 = age_cutoff_stamp(1);
    assert(is_frame_stamp(c24) && is_frame_stamp(c1) && c24 < c1);

    setenv("SC_MAX_FRAME_AGE_HOURS", "6", 1);
    assert(max_frame_age_hours() == 6);
    setenv("SC_MAX_FRAME_AGE_HOURS", "0", 1);
    assert(max_frame_age_hours() == 0);
    setenv("SC_MAX_FRAME_AGE_HOURS", "junk", 1);
    assert(max_frame_age_hours() == kDefaultMaxFrameAgeHours);
    unsetenv("SC_MAX_FRAME_AGE_HOURS");

    const fs::path root = fs::temp_directory_path() / "sci_test_retention";
    fs::remove_all(root);
    touch(root / "KTLX/reflectivity/20000101_000000/0.5.RDA");   // old
    touch(root / "KTLX/reflectivity/29990101_000000/0.5.RDA");   // new
    touch(root / "KOLD/velocity/20000101_000000/0.5.RDA");       // old, only frame
    touch(root / "KTLX/reflectivity/notastamp/keep.txt");        // not a frame dir
    touch(root / "other/.owner");                                // another daemon's root
    touch(root / "other/x/20000101_000000/0.0.RDA");
    fs::create_directory_symlink(root / "KTLX", root / "LINK");

    const PruneResult r = prune_stamp_dirs(root, age_cutoff_stamp(24), 3);
    assert(r.dirs == 2);
    assert(r.bytes == 2);
    assert(!fs::exists(root / "KTLX/reflectivity/20000101_000000"));
    assert(fs::exists(root / "KTLX/reflectivity/29990101_000000/0.5.RDA"));
    assert(fs::exists(root / "KTLX/reflectivity/notastamp/keep.txt"));
    assert(!fs::exists(root / "KOLD"));                            // emptied parents go
    assert(fs::exists(root / "other/x/20000101_000000/0.0.RDA"));  // other root untouched
    assert(fs::is_symlink(root / "LINK"));

    assert(prune_stamp_dirs(root, "", 3).dirs == 0);
    fs::remove_all(root);
    std::cout << "retention OK\n";
    return 0;
}
