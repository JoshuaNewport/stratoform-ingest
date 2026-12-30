#pragma once
/**
 * Inventory.h - the message lists published beside the GRIB2 files, giving each
 * field's byte range: NCEP's wgrib2 ".idx" and ECMWF's JSON-lines ".index".
 * Both become the same IdxLine, so the product tables need one vocabulary.
 */

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace sci::models {

struct IdxLine {
    long long start = 0;
    long long end = -1;   // inclusive, -1 = to end of file
    std::string var, level, when;
    int field = 0;        // which field of a message that holds several, from 1; 0: it holds one
    std::string qual;     // what follows the time: "ens std dev", "10% level", "prob >0.254:..."
};

inline std::vector<IdxLine> parseIdx(const std::string& text) {
    std::vector<IdxLine> lines;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> f;
        std::string part;
        std::istringstream ls(line);
        while (std::getline(ls, part, ':')) f.push_back(part);
        if (f.size() < 6) continue;
        IdxLine l;
        try { l.start = std::stoll(f[1]); } catch (...) { continue; }
        l.var = f[3];
        l.level = f[4];
        l.when = f[5];
        for (size_t i = 6; i < f.size(); ++i) l.qual += (i > 6 ? ":" : "") + f[i];
        lines.push_back(l);
    }
    // Fields packed into one message share an offset (GribFields.h): the end
    // is the next larger one.
    for (size_t i = 0; i < lines.size(); ++i) {
        const bool first = i == 0 || lines[i - 1].start != lines[i].start;
        const bool more = i + 1 < lines.size() && lines[i + 1].start == lines[i].start;
        if (!first) lines[i].field = lines[i - 1].field + 1;
        else if (more) lines[i].field = 1;
    }
    for (size_t i = 0; i < lines.size(); ++i)
        for (size_t k = i + 1; k < lines.size(); ++k)
            if (lines[k].start > lines[i].start) { lines[i].end = lines[k].start - 1; break; }
    return lines;
}

// Whether a message's qualifiers are the ones a table entry asks for.
// nullptr: any (the first match is taken); "": none, the plain forecast;
// otherwise the text the qualifiers start with.
inline bool matchesQualifier(const std::string& qual, const char* want) {
    if (!want) return true;
    if (!*want) return qual.empty();
    const size_t n = std::strlen(want);
    return qual.compare(0, n, want) == 0 && (qual.size() == n || qual[n] == ':');
}

// One value of a flat JSON object line, without quotes ("" when absent).
inline std::string jsonValue(const std::string& line, const char* key) {
    const std::string k = std::string("\"") + key + "\"";
    size_t p = line.find(k);
    if (p == std::string::npos) return {};
    p = line.find(':', p + k.size());
    if (p == std::string::npos) return {};
    p = line.find_first_not_of(" \t", p + 1);
    if (p == std::string::npos) return {};
    if (line[p] == '"') {
        const size_t e = line.find('"', p + 1);
        return e == std::string::npos ? std::string() : line.substr(p + 1, e - p - 1);
    }
    const size_t e = line.find_first_of(",} \t", p);
    return line.substr(p, e == std::string::npos ? std::string::npos : e - p);
}

// ECMWF open data: {"step": "24", "levtype": "pl", "levelist": "500",
// "param": "gh", "_offset": 0, "_length": 220795}. Levels are named as wgrib2
// does ("500 mb"; surface fields "sfc"), and tp and sf, totals since the run
// started, get the time "0-24 hour acc fcst".
inline std::vector<IdxLine> parseEcmwfIndex(const std::string& text) {
    std::vector<IdxLine> lines;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const std::string param = jsonValue(line, "param"), levtype = jsonValue(line, "levtype"),
                          step = jsonValue(line, "step"), off = jsonValue(line, "_offset"),
                          len = jsonValue(line, "_length");
        if (param.empty() || off.empty() || len.empty() || (levtype != "sfc" && levtype != "pl")) continue;
        IdxLine l;
        l.start = std::atoll(off.c_str());
        l.end = l.start + std::atoll(len.c_str()) - 1;
        if (l.start < 0 || l.end < l.start) continue;
        l.var = param;
        l.level = levtype == "pl" ? jsonValue(line, "levelist") + " mb" : std::string("sfc");
        l.when = param == "tp" || param == "sf" ? "0-" + step + " hour acc fcst" : step + " hour fcst";
        lines.push_back(l);
    }
    return lines;
}

}  // namespace sci::models
