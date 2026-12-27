#include "sci/core/Retention.h"
#include "sci/core/DataRoot.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace sci::core {

namespace {

bool env_max_frame_age_hours(int* out) {
    const char* env = std::getenv("SC_MAX_FRAME_AGE_HOURS");
    if (env && *env) {
        char* end = nullptr;
        const long v = std::strtol(env, &end, 10);
        if (end && *end == '\0' && v >= 0 && v <= 24 * 365) {
            if (out) *out = static_cast<int>(v);
            return true;
        }
    }
    return false;
}

} // namespace

int max_frame_age_hours() {
    int hours = kDefaultMaxFrameAgeHours;
    env_max_frame_age_hours(&hours);
    return hours;
}

bool max_frame_age_hours_from_env() {
    return env_max_frame_age_hours(nullptr);
}

std::string age_cutoff_stamp(int hours) {
    if (hours <= 0) return {};
    const std::time_t t = std::time(nullptr) - static_cast<std::time_t>(hours) * 3600;
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04d%02d%02d_%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

bool is_frame_stamp(const std::string& name) {
    if (name.size() != 15 || name[8] != '_') return false;
    for (std::size_t i = 0; i < name.size(); ++i)
        if (i != 8 && !std::isdigit(static_cast<unsigned char>(name[i]))) return false;
    return true;
}

namespace {

void prune(const fs::path& dir, const std::string& cutoff, int depth, PruneResult& out) {
    std::error_code ec;
    std::vector<fs::path> children;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        std::error_code ec2;
        if (e.is_symlink(ec2) || !e.is_directory(ec2)) continue;
        children.push_back(e.path());
    }
    for (const fs::path& child : children) {
        if (depth > 1) {
            if (is_data_root(child)) continue;
            prune(child, cutoff, depth - 1, out);
            if (fs::is_empty(child, ec)) fs::remove(child, ec);
            continue;
        }
        const std::string name = child.filename().string();
        if (!is_frame_stamp(name) || name >= cutoff) continue;
        std::uintmax_t bytes = 0;
        for (const auto& f : fs::recursive_directory_iterator(child, ec)) {
            std::error_code ec2;
            if (f.is_regular_file(ec2)) bytes += f.file_size(ec2);
        }
        if (fs::remove_all(child, ec) != static_cast<std::uintmax_t>(-1) && !ec) {
            ++out.dirs;
            out.bytes += bytes;
        }
    }
}

} // namespace

PruneResult prune_stamp_dirs(const fs::path& dir, const std::string& cutoff, int depth) {
    PruneResult out;
    if (cutoff.empty() || depth < 1) return out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;
    prune(dir, cutoff, depth, out);
    return out;
}

} // namespace sci::core
