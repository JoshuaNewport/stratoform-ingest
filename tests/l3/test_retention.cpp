// Level III cleanup: count limit, age limit and unindexed frame directories.
#include "sci/l3/FrameStorageManager.h"
#include "sci/core/Retention.h"

#include <sqlite3.h>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

static void frame(sqlite3* db, const fs::path& base, const std::string& st, const std::string& prod,
                  const std::string& ts, bool indexed = true) {
    fs::create_directories(base / st / prod / ts);
    std::ofstream(base / st / prod / ts / "0.5.RDA") << "x";
    if (!indexed) return;
    const std::string sql = "INSERT INTO frames VALUES ('" + st + "', 1, '" + prod + "', '" + ts + "', '0.5.RDA');";
    assert(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
}

static int rows(sqlite3* db, const std::string& where) {
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db, ("SELECT COUNT(*) FROM frames WHERE " + where).c_str(), -1, &s, nullptr);
    sqlite3_step(s);
    const int n = sqlite3_column_int(s, 0);
    sqlite3_finalize(s);
    return n;
}

int main() {
    const fs::path base = fs::temp_directory_path() / "sci_test_l3_retention";
    fs::remove_all(base);
    fs::create_directories(base);
    {
        sci::l3::FrameStorageManager storage(base.string(), 1);  // creates index.db
    }
    sqlite3* db = nullptr;
    assert(sqlite3_open((base / "index.db").string().c_str(), &db) == SQLITE_OK);

    // 5 recent frames of a fast product, 2 day-old frames of a slow one,
    // one frame of a station nobody monitors any more, one unindexed leftover.
    const std::string recent = sci::core::age_cutoff_stamp(1);   // an hour ago
    for (int i = 0; i < 5; ++i) {
        std::string ts = recent;
        ts[14] = static_cast<char>('0' + i);
        frame(db, base, "KTLX", "reflectivity", ts);
    }
    frame(db, base, "KTLX", "three_hour_rainfall", sci::core::age_cutoff_stamp(48));
    frame(db, base, "KTLX", "three_hour_rainfall", sci::core::age_cutoff_stamp(30));
    frame(db, base, "KOLD", "reflectivity", sci::core::age_cutoff_stamp(50));
    frame(db, base, "KTLX", "velocity", sci::core::age_cutoff_stamp(40), false);
    sqlite3_close(db);

    {
        sci::l3::FrameStorageManager storage(base.string(), 1);
        storage.cleanup_old_frames(3, 24);
    }
    assert(sqlite3_open((base / "index.db").string().c_str(), &db) == SQLITE_OK);
    assert(rows(db, "product_name = 'reflectivity' AND station = 'KTLX'") == 3);
    assert(rows(db, "product_name = 'three_hour_rainfall'") == 0);
    assert(rows(db, "station = 'KOLD'") == 0);
    sqlite3_close(db);
    int left = 0;
    for (const auto& e : fs::directory_iterator(base / "KTLX/reflectivity")) { (void)e; ++left; }
    assert(left == 3);
    assert(!fs::exists(base / "KTLX/three_hour_rainfall") || fs::is_empty(base / "KTLX/three_hour_rainfall"));
    assert(!fs::exists(base / "KOLD/reflectivity") || fs::is_empty(base / "KOLD/reflectivity"));
    assert(!fs::exists(base / "KTLX/velocity"));   // unindexed and old: swept

    fs::remove_all(base);
    std::cout << "l3 retention OK\n";
    return 0;
}
