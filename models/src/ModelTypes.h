#pragma once
/**
 * ModelTypes.h - what a model and its products are (private to sci_models).
 * ModelsProcessor.cpp holds the engine and the HRRR, GFS, RRFS and GEFS
 * tables; ModelSuite.cpp the tables of every other model.
 */

#include "sci/core/DataRoot.h"

#include <cstdint>
#include <ctime>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace sci::models {

constexpr double kKnots = 1.943844;
constexpr double kInPerMm = 1.0 / 25.4;
constexpr double kInPerM = 39.3701;
constexpr const char* kColumn = "entire atmosphere (considered as a single layer)";
constexpr double kKft = 0.00328084;           // m -> thousands of feet
constexpr double kInPerHour = 3600.0 / 25.4;  // kg/m^2/s -> in/h

// One GRIB message, named the way the inventory names it. `when`
// picks among messages of the same variable and level:
//   nullptr   the instantaneous one ("anl" / "N hour fcst")
//   "acc1"    the accumulation over the last output step ("N-1-N hour acc"
//             for HRRR, "N-6-N hour acc" for GFS)
//   "accrun"  the accumulation since the run started ("0-N hour acc", or
//             GFS's "0-D day acc" on whole days)
//   "max"     the maximum over the last step ("... max fcst")
//   "min"     the minimum over the last step ("... min fcst")
//   "ave"     the average over the last step ("0-6 hour ave fcst")
// For GFS and GEFS the step is 6 h: these products exist only on 6-hour marks
// (the GFS 3-hourly files in between hold 3-hour buckets; see IdxPeriod.h).
// Products with an accumulated, maximum, minimum or average field have no F00.
struct Field {
    const char* var;     // e.g. "CAPE"; for one-file-per-field models the file's field name
    const char* level;   // e.g. "90-0 mb above ground"
    const char* when = nullptr;
    int src = 0;         // 0: the model's files; 1: its ensemble spread files
    const char* qual = nullptr;  // qualifiers wanted (Inventory.h, matchesQualifier)
    int period = 0;      // hours the statistic covers; 0: the model's accStep
    int validHour = -1;  // UTC hour the period must end at, instead of a multiple of it
    int back = 0;        // read from the file this many hours earlier (Combine::Delta)
};

enum class Combine {
    None,    // the field itself
    Hypot,   // vector magnitude of two components
    Minus,   // first minus second (height above ground)
    Stp,     // fixed-layer significant tornado parameter
    PType,   // categorical rain / snow / sleet / freezing rain flags -> 1..4
    VecDiff, // magnitude of (u1, v1) - (u0, v0): fields u0, v0, u1, v1
    Lapse,   // lapse rate, C/km: fields T lower, T upper, Z lower, Z upper
    FeelsLike,  // deg F from T (K), RH (%), u, v (m/s): wind chill / heat index
    Wdir,       // meteorological wind direction (degrees from) from U/V
    Mask,       // first times the second clamped to 0..1 (precipitation x the
                // share of the step a categorical type such as CSNOW held)
    Delta,      // first minus second, never negative: a running total now and
                // `back` hours ago. At that hour itself the first alone.
    TypeProb,   // chances of rain, snow, sleet, freezing rain -> the likeliest, 1..4
    WmoType,    // WMO code table 4.201 -> 1..4
    RhFromDew,  // RH (%) from T and dew point (K)
};

struct ProductSpec {
    const char* id;
    int16_t code;
    std::vector<Field> fields;
    Combine combine;
    double scale;       // native -> stored unit
    double offset;
    float qmin;         // stored value range (16-bit quantization)
    float qmax;
    double emptyBelow;  // cells below this (stored unit) are left empty
    bool nearest = false;  // nearest source cell: codes and directions do not average
};

struct Options {
    std::filesystem::path dataDir = sci::core::resolve_data_dir("models");
    bool dataDirFromCli = false;
    bool once = false;
    std::set<std::string> models;   // empty: the core models
    int intervalSeconds = 180;
    int maxForecastHour = 48;   // HRRR: hourly runs stop at 18; 00/06/12/18z go to 48
    int keepRuns = 3;           // HRRR: newest hourly runs, plus the newest 00/06/12/18z run
    double gridStepDeg = 0.04;  // HRRR output grid: ~3.3-4.4 km, about its 3 km
    int gfsMaxForecastHour = 384;
    int gfsStep = 3;            // hours between GFS frames: 3 or 6 (--gfs-step)
    int downloadThreads = 8;
    int parallelHours = 4;      // forecast hours worked on at once, over all models
    int limitForecastHour = 0;  // 0: none; else no model goes past it (testing)
    bool nomadsOnly = false;
    std::set<std::string> products;   // empty: every product (--products limits, for testing)
};

struct OutputGrid {
    double latMax = 53.0, latMin = 21.0, lonMin = -134.5, lonMax = -60.5, step = 0.04;
    uint16_t nlat = 0, nlon = 0;
};

// One model: where its files are, its grid, runs and products.
struct ModelDef {
    const char* id = "";          // "hrrr"
    const char* station = "";     // "HRRR": index station and directory
    const char* bucket = nullptr;       // S3 bucket, or nullptr
    const char* nomadsBase = nullptr;   // NOMADS fallback, or nullptr
    const std::vector<ProductSpec>* products = nullptr;
    OutputGrid grid;              // the area and step written
    int cycleEvery = 6;           // hours between runs
    int accStep = 1;              // hours of an "acc1" accumulation
    std::string (*fileName)(const std::tm& cycle, int fh) = nullptr;
    // Optional secondary GRIB (e.g. HRRR wrfprsf pressure levels alongside wrfsfcf).
    std::string (*fileName2)(const std::tm& cycle, int fh) = nullptr;
    int (*lastHour)(const Options& o, const std::tm& cycle) = nullptr;
    int (*hourStep)(const Options& o, int fh) = nullptr;
    int keepRuns = 2;             // newest runs kept (HRRR adds its newest 00/06/12/18z run)
    int fileDigits = 3;           // f00 / f000
    // Ensemble spread (std dev) files, read for fields with src 1; the second
    // one fills fields the first lacks (like fileName2 for the mean).
    std::string (*spreadFile)(const std::tm& cycle, int fh) = nullptr;
    std::string (*spreadFile2)(const std::tm& cycle, int fh) = nullptr;
    int firstHour = 0;            // first forecast hour published
    int cycleOffset = 0;          // UTC hour of the day's first run used
    std::vector<const char*> mirrors;   // web servers with the same files, in order of preference
    bool ecmwfIndex = false;      // ".index" JSON lines instead of ".idx"
    // Models published as one GRIB file per field, without an inventory: the
    // URL of one field's file.
    std::string (*fieldUrl)(const std::tm& cycle, int fh, const char* field) = nullptr;
    int priority = 2;             // 0 first when hours wait for a slot
    int maxThreads = 0;           // downloads at once, when lower than --threads
    const char* summary = "";     // one line for --list-models
};

// Every model besides HRRR, GFS, RRFS and GEFS. The RAP and the Alaska HRRR
// and RRFS carry the same fields as the models whose tables are passed in.
const std::vector<const ModelDef*>& suiteModels(const std::vector<ProductSpec>& hrrr,
                                                const std::vector<ProductSpec>& rrfs);

}  // namespace sci::models
