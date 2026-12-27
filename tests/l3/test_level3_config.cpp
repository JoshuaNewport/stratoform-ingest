// level3_config.json handling: command line / environment win over the file
// and are never written to it, a broken file is refused and left untouched,
// and saves are atomic.
#include "sci/l3/BackgroundFrameFetcher.h"
#include "sci/aws/Sdk.h"

#include <unistd.h>

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;
using namespace sci::l3;

static std::string slurp(const fs::path& p) {
    std::ifstream f(p);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static void write(const fs::path& p, const std::string& text) {
    std::ofstream(p) << text;
}

static void test_apply() {
    const json file = json::parse(R"({
        "monitored_stations": ["KTLX", "KFDR", "TOKC"],
        "thread_pool_size": 16, "storage_bits": 8, "use_sqs": false,
        "sqs_queue_url": "", "aws_region": "us-west-2", "max_frame_age_hours": 6,
        "data_lookback_hours": 0, "catchup": true, "comment": "kept"
    })");

    // No overrides: the file fills everything it names.
    FrameFetcherConfig c;
    std::string err;
    assert(apply_config_json(file, c, &err));
    assert(c.monitored_stations.size() == 3 && c.monitored_stations.count("TOKC"));
    assert(c.thread_pool_size == 16 && c.aws_region == "us-west-2");
    assert(c.max_frame_age_hours == 6 && c.catchup);
    assert(c.data_lookback_hours == 1);  // clamped to >= 1

    // Overrides (CLI / env) win over the file.
    FrameFetcherConfig o;
    o.thread_pool_size = 4;
    o.storage_bits = 16;
    o.use_sqs = true;
    o.sqs_queue_url = "https://sqs.example/q";
    o.monitored_stations = {"KOUN"};
    o.max_frame_age_hours = 48;
    o.overridden_keys = {"thread_pool_size", "storage_bits", "use_sqs", "sqs_queue_url",
                         "monitored_stations", "max_frame_age_hours"};
    assert(apply_config_json(file, o, &err));
    assert(o.thread_pool_size == 4 && o.storage_bits == 16);
    assert(o.use_sqs && o.sqs_queue_url == "https://sqs.example/q");
    assert(o.monitored_stations == std::set<std::string>{"KOUN"});
    assert(o.max_frame_age_hours == 48);
    assert(o.aws_region == "us-west-2");  // not overridden: from the file

    // Saving keeps the file's values for overridden keys (or leaves them out)
    // and keeps keys it does not know.
    json saved = config_to_json(o, file);
    assert(saved["thread_pool_size"] == 16);
    assert(saved["storage_bits"] == 8);
    assert(saved["use_sqs"] == false && saved["sqs_queue_url"] == "");
    assert(saved["monitored_stations"].size() == 3);
    assert(saved["max_frame_age_hours"] == 6);
    assert(saved["comment"] == "kept");
    assert(saved["aws_region"] == "us-west-2");
    json fresh = config_to_json(o, json::object());
    assert(!fresh.contains("thread_pool_size") && !fresh.contains("sqs_queue_url"));
    assert(!fresh.contains("monitored_stations") && !fresh.contains("max_frame_age_hours"));
    assert(fresh.contains("aws_region") && fresh.contains("scan_interval_seconds"));

    // Wrong types are errors and leave the config unchanged (all or nothing).
    for (const char* bad : {R"({"thread_pool_size": 4, "scan_interval_seconds": "10"})",
                            R"({"use_sqs": 1})",
                            R"({"sqs_queue_url": 5})",
                            R"({"monitored_stations": "KTLX"})",
                            R"({"monitored_stations": ["KTLX", 3]})",
                            R"([1, 2])"}) {
        FrameFetcherConfig before;
        FrameFetcherConfig c2 = before;
        err.clear();
        assert(!apply_config_json(json::parse(bad), c2, &err));
        assert(!err.empty());
        assert(c2.thread_pool_size == before.thread_pool_size);
        assert(c2.monitored_stations == before.monitored_stations);
    }
}

static void test_fetcher_file(const fs::path& dir) {
    const fs::path cfg = dir / "level3_config.json";
    // The fetcher builds (but never uses) S3 clients; skip the EC2 metadata
    // lookups so the test does not wait on them off EC2.
    ::setenv("AWS_EC2_METADATA_DISABLED", "true", 0);
    sci::aws::SdkGuard sdk;

    // A malformed file is refused and left byte-for-byte as it was.
    const std::string broken = "{\n  \"monitored_stations\": [\"KTLX\", \"KFDR\",]\n}\n";
    write(cfg, broken);
    bool threw = false;
    try {
        BackgroundFrameFetcher f(nullptr, FrameFetcherConfig{});
    } catch (const std::runtime_error& e) {
        threw = true;
        std::cout << "  refused as expected: " << e.what() << std::endl;
    }
    assert(threw);
    assert(slurp(cfg) == broken);

    // A type error is refused the same way.
    const std::string typo = R"({"monitored_stations": ["KTLX"], "scan_interval_seconds": "10"})";
    write(cfg, typo);
    threw = false;
    try {
        BackgroundFrameFetcher f(nullptr, FrameFetcherConfig{});
    } catch (const std::runtime_error&) {
        threw = true;
    }
    assert(threw);
    assert(slurp(cfg) == typo);

    // A good file with overrides: the file's station list is replaced in
    // memory by the override, but an unrelated admin change keeps the file's
    // list and threads on disk.
    write(cfg, R"({"monitored_stations": ["KTLX", "KFDR"], "thread_pool_size": 16, "scan_interval_seconds": 10})");
    FrameFetcherConfig o;
    o.thread_pool_size = 3;
    o.monitored_stations = {"KOUN"};
    o.overridden_keys = {"thread_pool_size", "monitored_stations"};
    {
        BackgroundFrameFetcher f(nullptr, o);
        FrameFetcherConfig live = f.get_config();
        assert(live.thread_pool_size == 3);
        assert(live.monitored_stations == std::set<std::string>{"KOUN"});

        live.scan_interval_seconds = 20;
        f.set_config(live);
        json on_disk = json::parse(slurp(cfg));
        assert(on_disk["scan_interval_seconds"] == 20);
        assert(on_disk["thread_pool_size"] == 16);
        assert(on_disk["monitored_stations"] == json::array({"KTLX", "KFDR"}));  // file untouched
        assert(f.get_config().thread_pool_size == 3);

        // Changing an overridden key through the admin API saves it.
        f.set_monitored_stations({"KOUN", "KINX"});
        on_disk = json::parse(slurp(cfg));
        assert(on_disk["monitored_stations"] == json::array({"KINX", "KOUN"}));
        live = f.get_config();
        live.thread_pool_size = 5;
        f.set_config(live);
        on_disk = json::parse(slurp(cfg));
        assert(on_disk["thread_pool_size"] == 5);
    }
    // No temporary files are left behind.
    for (const auto& e : fs::directory_iterator(dir)) {
        assert(e.path().filename() == "level3_config.json");
    }

    // A missing file is created without the overridden values.
    fs::remove(cfg);
    {
        BackgroundFrameFetcher f(nullptr, o);
        json on_disk = json::parse(slurp(cfg));
        assert(!on_disk.contains("thread_pool_size"));
        assert(!on_disk.contains("monitored_stations"));
        assert(on_disk.contains("scan_interval_seconds"));
    }
}

int main() {
    test_apply();

    const fs::path dir = fs::temp_directory_path() / ("l3_config_test_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path old_cwd = fs::current_path();
    fs::current_path(dir);  // level3_config.json lives in the working directory
    test_fetcher_file(dir);
    fs::current_path(old_cwd);
    fs::remove_all(dir);

    std::cout << "✅ level3_config tests passed" << std::endl;
    return 0;
}
