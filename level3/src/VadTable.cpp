#include "sci/l3/VadTable.h"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <sstream>

namespace sci::l3 {

namespace {

bool parseNumber(const std::string& token, double lo, double hi, double& out) {
    if (token.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const double value = std::strtod(token.c_str(), &end);
    if (errno != 0 || end != token.c_str() + token.size()) return false;
    if (!std::isfinite(value) || value < lo || value > hi) return false;
    out = value;
    return true;
}

bool parseInteger(const std::string& token, int lo, int hi, int& out) {
    for (char c : token) {
        if (c < '0' || c > '9') return false;
    }
    double value = 0.0;
    if (!parseNumber(token, lo, hi, value)) return false;
    out = static_cast<int>(value);
    return true;
}

// "NA" (not available) or a number in range.
bool parseOptional(const std::string& token, double lo, double hi, bool& present, float& out) {
    if (token == "NA") {
        present = false;
        out = 0.0f;
        return true;
    }
    double value = 0.0;
    if (!parseNumber(token, lo, hi, value)) return false;
    present = true;
    out = static_cast<float>(value);
    return true;
}

bool parseRow(const std::vector<std::string>& t, VadLevel& row) {
    double value = 0.0;
    int alt_hft = 0;
    if (!parseInteger(t[0], 0, 999, alt_hft)) return false;
    row.altitude_ft = alt_hft * 100;
    if (!parseNumber(t[1], -150.0, 150.0, value)) return false;
    row.u_ms = static_cast<float>(value);
    if (!parseNumber(t[2], -150.0, 150.0, value)) return false;
    row.v_ms = static_cast<float>(value);
    if (!parseOptional(t[3], -5000.0, 5000.0, row.has_w, row.w_cms)) return false;
    if (!parseInteger(t[4], 0, 360, row.direction_deg)) return false;
    if (!parseInteger(t[5], 0, 300, row.speed_kt)) return false;
    if (!parseNumber(t[6], 0.0, 100.0, value)) return false;
    row.rms_kt = static_cast<float>(value);
    if (!parseOptional(t[7], -100.0, 100.0, row.has_divergence, row.divergence)) return false;
    if (!parseNumber(t[8], 0.0, 300.0, value)) return false;
    row.slant_range_nm = static_cast<float>(value);
    if (!parseNumber(t[9], -1.0, 90.0, value)) return false;
    row.elevation_deg = static_cast<float>(value);
    return true;
}

} // namespace

std::vector<VadLevel> ParseVadTable(const std::vector<std::string>& lines) {
    std::vector<VadLevel> rows;
    bool in_table = false;
    for (const auto& line : lines) {
        if (line.find("VAD Algorithm Output") != std::string::npos) {
            in_table = true;
            continue;
        }
        // The adaptation-data pages follow the table pages.
        if (line.find("ADAPTABLE") != std::string::npos) {
            in_table = false;
            continue;
        }
        if (!in_table) continue;

        std::istringstream in(line);
        std::vector<std::string> tokens;
        for (std::string token; in >> token;) tokens.push_back(token);
        // Each line of the tabular block follows its 16-bit character count;
        // the text collector keeps the count's low byte when it is printable
        // (80 characters reads as a leading "P"). Drop it.
        if (tokens.size() == 11 && tokens[0].size() == 1) tokens.erase(tokens.begin());
        if (tokens.size() != 10) continue;

        VadLevel row;
        if (parseRow(tokens, row)) rows.push_back(row);
    }
    return rows;
}

} // namespace sci::l3
