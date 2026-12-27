/**
 * test_atomic_file.cpp - sci::core AtomicFile behaviour
 */

#include "sci/core/AtomicFile.h"

#include <atomic>
#include <cassert>
#include <functional>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace sci::core;

static std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

static bool only_target_left(const fs::path& dir, const fs::path& target) {
    for (const auto& e : fs::directory_iterator(dir)) {
        if (e.path() != target) return false;
    }
    return true;
}

int main() {
    const fs::path dir = fs::temp_directory_path() /
                         ("sci_atomic_test_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path target = dir / "0.5.RDA";

    // 1. Fresh write publishes the bytes and leaves no temporary behind.
    const std::string first = "first payload";
    assert(atomic_write_file(target, first.data(), first.size()));
    assert(slurp(target) == first);
    assert(only_target_left(dir, target));

    // 2. Overwrite replaces the content in one step.
    const std::string second = "second, longer payload";
    assert(atomic_write_file(target, second.data(), second.size()));
    assert(slurp(target) == second);

    // 3. A failing writer leaves the previous file untouched and cleans up.
    std::string error;
    bool ok = atomic_publish(target, [](const fs::path& tmp) {
        std::ofstream(tmp) << "partial";
        return false;
    }, &error);
    assert(!ok);
    assert(!error.empty());
    assert(slurp(target) == second);
    assert(only_target_left(dir, target));

    // 4. A throwing writer behaves the same way.
    ok = atomic_publish(target, [](const fs::path&) -> bool {
        throw std::runtime_error("boom");
    }, &error);
    assert(!ok);
    assert(slurp(target) == second);

    // 4b. Temporary names are unique, next to the target, and end in ".tmp".
    const fs::path t1 = atomic_temp_path(target);
    const fs::path t2 = atomic_temp_path(target);
    assert(t1 != t2);
    assert(t1.parent_path() == target.parent_path());
    assert(t1.extension() == ".tmp");
    assert(t1.filename().string().rfind("0.5.RDA.", 0) == 0);

    // 4c. Concurrent writers of one file never share a temporary: the result
    // is always one writer's complete payload and nothing is left behind.
    {
        const std::string a(200000, 'a');
        const std::string b(300000, 'b');
        std::atomic<int> failures{0};
        auto writer = [&](const std::string& payload) {
            for (int i = 0; i < 200; ++i) {
                if (!atomic_write_file(target, payload.data(), payload.size())) ++failures;
            }
        };
        std::thread ta(writer, std::cref(a));
        std::thread tb(writer, std::cref(b));
        for (int i = 0; i < 400; ++i) {
            const std::string seen = slurp(target);
            assert(seen == a || seen == b || seen == second);
        }
        ta.join();
        tb.join();
        assert(failures == 0);
        const std::string last = slurp(target);
        assert(last == a || last == b);
        assert(only_target_left(dir, target));
    }

    // 5. A missing parent directory is reported, not thrown.
    const fs::path missing = dir / "no_such_dir" / "x.RDA";
    assert(!atomic_write_file(missing, first.data(), first.size(), &error));

    fs::remove_all(dir);
    std::cout << "✅ AtomicFile tests passed" << std::endl;
    return 0;
}
