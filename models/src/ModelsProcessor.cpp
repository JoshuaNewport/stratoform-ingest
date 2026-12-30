// NWP model -> .RDA grid processor (stratoform-models): the engine, and the
// tables of the HRRR, GFS, RRFS and GEFS. ModelSuite.cpp has the other models.
//
// For every forecast hour of the newest runs this reads only the GRIB2
// messages it needs (byte ranges found through the published inventory) from
// the model's public bucket, with NOMADS as fallback, or from a public web
// server, derives the display products, maps them from the model's own grid
// onto a regular latitude/longitude grid
// and writes one Cartesian ("f":"g") .RDA frame per product and hour with
// the Level III RDA writer, exactly as stratoform-mrms writes its grids.
// Nothing else is kept on disk. Each model runs in its own thread; the hours
// they work on at the same time are limited (HourGate).
//
// Layout under the data directory (default <data root>/models):
//
//   index.db                                frames table, as l3/ and mrms/
//   HRRR/<product>/<run YYYYMMDD_HH0000>/fFF.RDA
//   GFS/<product>/<run>/fFFF.RDA
//   RRFS/<product>/<run>/fFFF.RDA
//   GEFS/<product>/<run>/fFFF.RDA        and so on for each model
//
// One index row per frame: station = model ("HRRR", "GFS", "NBM", ...),
// product_name = product id, timestamp = run time, filename = fFF.RDA. The
// frame's own "t" is the valid time. Values are stored 8- or 16-bit in
// display units (see the product tables).

#include "ModelTypes.h"

#include "sci/models/ModelsProcessor.h"
#include "sci/models/GribFields.h"
#include "sci/models/Inventory.h"
#include "sci/models/Projection.h"
#include "sci/models/WindRotation.h"
#include "sci/models/IdxPeriod.h"
#include "sci/models/LatLonWrap.h"
#include "sci/core/DataRoot.h"
#include "sci/core/Retention.h"
#include "sci/l3/LevelIII_Types.h"
#include "sci/l3/RdaWriter.h"
#include "sci/aws/S3.h"
#include "sci/aws/Sdk.h"

#include <curl/curl.h>
#include <eccodes.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace sci::models {

using sci::l3::ModelFrame;
using sci::l3::RdaWriter;

namespace {

// ------------------------------------------------------------------ logging

std::string logPrefix() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    std::ostringstream ss;
    ss << std::put_time(&tm, "[%Y-%m-%d %H:%M:%S] ");
    return ss.str();
}

std::mutex g_logMutex;

void logInfo(const std::string& message) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    std::cout << logPrefix() << message << std::endl;
}

void logError(const std::string& message) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    std::cerr << logPrefix() << "ERROR: " << message << std::endl;
}

// ----------------------------------------------------------------- products

bool hasF00(const ProductSpec& p) {
    for (const auto& f : p.fields)
        if (f.when) return false;
    return true;
}

// Fixed-layer STP (SPC): inputs CAPE sfc, CIN sfc, LCL height, surface
// height, 0-1 km SRH, 0-6 km shear u, v (all SI).
double stp(const double* v) {
    const double cape = v[0], cin = v[1], lcl = v[2] - v[3], srh = v[4];
    double bwd = std::hypot(v[5], v[6]);
    const double capeT = cape / 1500.0;
    const double lclT = lcl < 1000 ? 1.0 : lcl > 2000 ? 0.0 : (2000.0 - lcl) / 1000.0;
    const double srhT = srh / 150.0;
    const double bwdT = bwd < 12.5 ? 0.0 : std::min(bwd, 30.0) / 20.0;
    const double cinT = cin > -50 ? 1.0 : cin < -200 ? 0.0 : (200.0 + cin) / 150.0;
    return std::max(0.0, capeT * lclT * srhT * bwdT * cinT);
}

// NWS apparent temperature: wind chill at or below 50 F with wind over
// 3 mph, heat index at or above 80 F, else the air temperature.
double feelsLike(const double* v) {
    const double t = v[0] * 1.8 - 459.67;
    const double rh = std::clamp(v[1], 0.0, 100.0);
    const double mph = std::hypot(v[2], v[3]) * 2.236936;
    if (t <= 50.0 && mph > 3.0) {
        const double w = std::pow(mph, 0.16);
        return 35.74 + 0.6215 * t - 35.75 * w + 0.4275 * t * w;
    }
    if (t >= 80.0) {
        double hi = 0.5 * (t + 61.0 + (t - 68.0) * 1.2 + rh * 0.094);
        if (hi >= 80.0) {
            hi = -42.379 + 2.04901523 * t + 10.14333127 * rh - 0.22475541 * t * rh -
                 0.00683783 * t * t - 0.05481717 * rh * rh + 0.00122874 * t * t * rh +
                 0.00085282 * t * rh * rh - 0.00000199 * t * t * rh * rh;
            if (rh < 13.0 && t <= 112.0)
                hi -= (13.0 - rh) / 4.0 * std::sqrt((17.0 - std::abs(t - 95.0)) / 17.0);
            else if (rh > 85.0 && t <= 87.0)
                hi += (rh - 85.0) / 10.0 * (87.0 - t) / 5.0;
        }
        return hi;
    }
    return t;
}

double combine(const ProductSpec& p, const double* v) {
    switch (p.combine) {
    case Combine::None: return v[0];
    case Combine::Hypot: return std::hypot(v[0], v[1]);
    case Combine::Minus: return v[0] - v[1];
    case Combine::Stp: return stp(v);
    case Combine::PType:
        // Fields: CRAIN, CSNOW, CICEP, CFRZR. The most hazardous type wins.
        if (v[3] >= 0.5) return 4;
        if (v[2] >= 0.5) return 3;
        if (v[1] >= 0.5) return 2;
        if (v[0] >= 0.5) return 1;
        return std::nan("");
    case Combine::VecDiff: return std::hypot(v[2] - v[0], v[3] - v[1]);
    case Combine::Lapse: {
        const double dz = (v[3] - v[2]) / 1000.0;
        return dz > 0.1 ? (v[0] - v[1]) / dz : std::nan("");
    }
    case Combine::FeelsLike: return feelsLike(v);
    case Combine::Mask: return v[0] * std::clamp(v[1], 0.0, 1.0);
    case Combine::Delta: return std::max(0.0, v[0] - v[1]);
    case Combine::TypeProb: {
        // Chances (%) of rain, snow, sleet and freezing rain at this hour. A
        // type is named where precipitation of any kind is at least 20% likely.
        if (v[0] + v[1] + v[2] + v[3] < 20.0) return std::nan("");
        return 1 + static_cast<int>(std::max_element(v, v + 4) - v);
    }
    case Combine::WmoType:
        switch (static_cast<int>(std::lround(v[0]))) {
        case 1: case 2: case 11: return 1;           // rain, thunderstorm, drizzle
        case 5: case 6: case 7: return 2;            // snow, wet snow, rain and snow
        case 4: case 8: case 9: case 10: return 3;   // mixed ice, ice pellets, graupel, hail
        case 3: case 12: return 4;                   // freezing rain, freezing drizzle
        default: return std::nan("");
        }
    case Combine::RhFromDew: {
        // Magnus formula over water
        const auto e = [](double k) { return std::exp(17.625 * (k - 273.15) / (k - 273.15 + 243.04)); };
        return std::clamp(100.0 * e(v[1]) / e(v[0]), 0.0, 100.0);
    }
    case Combine::Wdir: {
        // Meteorological "from" direction (degrees) from U/V components.
        const double spd = std::hypot(v[0], v[1]);
        if (spd < 0.01) return std::nan(""); // calm/undefined
        double deg = std::atan2(-v[0], -v[1]) * 180.0 / M_PI;
        if (deg < 0) deg += 360.0;
        return deg;
    }
    }
    return v[0];
}

// HRRR products (wrfsfc file). Codes 3001..
const std::vector<ProductSpec>& hrrrProducts() {
    static const std::vector<ProductSpec> kProducts = {
        // --- severe
        {"sbcape", 3001, {{"CAPE", "surface"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, -1e9},
        {"mlcape", 3002, {{"CAPE", "90-0 mb above ground"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, -1e9},
        {"mucape", 3003, {{"CAPE", "255-0 mb above ground"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, -1e9},
        {"cape03", 3015, {{"CAPE", "0-3000 m above ground"}}, Combine::None, 1.0, 0.0, 0.0f, 3000.0f, -1e9},
        // CIN is negative in the GRIB; stored as its magnitude.
        {"sbcin", 3014, {{"CIN", "surface"}}, Combine::None, -1.0, 0.0, 0.0f, 1500.0f, -1e9},
        {"mlcin", 3004, {{"CIN", "90-0 mb above ground"}}, Combine::None, -1.0, 0.0, 0.0f, 1500.0f, -1e9},
        {"lftx", 3017, {{"LFTX", "500-1000 mb"}}, Combine::None, 1.0, 0.0, -30.0f, 40.0f, -1e9},
        // LCL is a geopotential height: minus the ground height, m AGL.
        {"lcl", 3016, {{"HGT", "level of adiabatic condensation from sfc"}, {"HGT", "surface"}},
         Combine::Minus, 1.0, 0.0, 0.0f, 8000.0f, -1e9},
        // VUCSH/VVCSH hold the bulk wind difference in m/s, although the
        // GRIB table calls the unit 1/s.
        {"shear01", 3018, {{"VUCSH", "0-1000 m above ground"}, {"VVCSH", "0-1000 m above ground"}},
         Combine::Hypot, kKnots, 0.0, 0.0f, 150.0f, -1e9},
        {"shear06", 3005, {{"VUCSH", "0-6000 m above ground"}, {"VVCSH", "0-6000 m above ground"}},
         Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"srh01", 3006, {{"HLCY", "1000-0 m above ground"}}, Combine::None, 1.0, 0.0, -500.0f, 2500.0f, -1e9},
        {"srh03", 3007, {{"HLCY", "3000-0 m above ground"}}, Combine::None, 1.0, 0.0, -500.0f, 3000.0f, -1e9},
        {"stp", 3019,
         {{"CAPE", "surface"}, {"CIN", "surface"}, {"HGT", "level of adiabatic condensation from sfc"},
          {"HGT", "surface"}, {"HLCY", "1000-0 m above ground"}, {"VUCSH", "0-6000 m above ground"},
          {"VVCSH", "0-6000 m above ground"}},
         Combine::Stp, 1.0, 0.0, 0.0f, 40.0f, -1e9},
        {"uh25", 3020, {{"MXUPHL", "5000-2000 m above ground", "max"}}, Combine::None, 1.0, 0.0, 0.0f, 2000.0f, -1e9},
        {"uh03", 3021, {{"MXUPHL", "3000-0 m above ground", "max"}}, Combine::None, 1.0, 0.0, 0.0f, 1000.0f, -1e9},
        {"updraft", 3023, {{"MAXUVV", "100-1000 mb above ground", "max"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        // m -> inches
        {"hail", 3022, {{"HAIL", "entire atmosphere", "max"}}, Combine::None, kInPerM, 0.0, 0.0f, 8.0f, -1e9},
        // flashes / km^2 / 5 min
        {"ltng", 3024, {{"LTNG", "entire atmosphere"}}, Combine::None, 1.0, 0.0, 0.0f, 50.0f, -1e9},
        {"mucin", 3046, {{"CIN", "255-0 mb above ground"}}, Combine::None, -1.0, 0.0, 0.0f, 1500.0f, -1e9},
        // Best (most unstable) lifted index
        {"bestli", 3047, {{"4LFTX", "180-0 mb above ground"}}, Combine::None, 1.0, 0.0, -30.0f, 40.0f, -1e9},
        // LFC, m AGL
        {"lfc", 3048, {{"HGT", "level of free convection"}, {"HGT", "surface"}},
         Combine::Minus, 1.0, 0.0, 0.0f, 16000.0f, -1e9},
        // Equilibrium level, kft MSL
        {"el", 3049, {{"HGT", "equilibrium level"}}, Combine::None, kKft, 0.0, 0.0f, 70.0f, -1e9},
        // 700-500 mb lapse rate, C/km
        {"lapse75", 3050, {{"TMP", "700 mb"}, {"TMP", "500 mb"}, {"HGT", "700 mb"}, {"HGT", "500 mb"}},
         Combine::Lapse, 1.0, 0.0, -5.0f, 15.0f, -1e9},
        // Bunkers right-mover storm motion, kt
        {"stmotion", 3051, {{"USTM", "0-6000 m above ground"}, {"VSTM", "0-6000 m above ground"}},
         Combine::Hypot, kKnots, 0.0, 0.0f, 150.0f, -1e9},
        // Vertically integrated liquid, kg/m^2
        {"vil", 3052, {{"VIL", "entire atmosphere"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        // Hourly max downdraft, m/s (stored as a positive speed)
        {"downdraft", 3053, {{"MAXDVV", "100-1000 mb above ground", "max"}}, Combine::None, -1.0, 0.0, 0.0f, 60.0f, -1e9},
        // Hourly max 0-1 km relative vorticity, 1/s -> 10^-3 /s
        {"vort01", 3054, {{"RELV", "1000-0 m above ground", "max"}}, Combine::None, 1000.0, 0.0, 0.0f, 50.0f, -1e9},
        // --- surface (K -> deg F)
        {"t2m", 3008, {{"TMP", "2 m above ground"}}, Combine::None, 1.8, -459.67, -80.0f, 140.0f, -1e9},
        {"td2m", 3009, {{"DPT", "2 m above ground"}}, Combine::None, 1.8, -459.67, -80.0f, 100.0f, -1e9},
        {"rh2m", 3027, {{"RH", "2 m above ground"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind10", 3025, {{"UGRD", "10 m above ground"}, {"VGRD", "10 m above ground"}},
         Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"gust", 3010, {{"GUST", "surface"}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        // Pa -> mb (MAPS reduction, smoother than PRMSL over terrain)
        {"mslp", 3026, {{"MSLMA", "mean sea level"}}, Combine::None, 0.01, 0.0, 900.0f, 1100.0f, -1e9},
        {"feelslike", 3055, {{"TMP", "2 m above ground"}, {"RH", "2 m above ground"},
                             {"UGRD", "10 m above ground"}, {"VGRD", "10 m above ground"}},
         Combine::FeelsLike, 1.0, 0.0, -100.0f, 160.0f, -1e9},
        {"windmax10", 3056, {{"WIND", "10 m above ground", "max"}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"wind80", 3057, {{"UGRD", "80 m above ground"}, {"VGRD", "80 m above ground"}},
         Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"hpbl", 3058, {{"HPBL", "surface"}}, Combine::None, 1.0, 0.0, 0.0f, 8000.0f, -1e9},  // m
        {"tskin", 3059, {{"TMP", "surface"}}, Combine::None, 1.8, -459.67, -80.0f, 180.0f, -1e9},
        // --- upper air
        {"h500", 3031, {{"HGT", "500 mb"}}, Combine::None, 0.1, 0.0, 400.0f, 650.0f, -1e9},  // dam
        {"wind250", 3033, {{"UGRD", "250 mb"}, {"VGRD", "250 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wind500", 3032, {{"UGRD", "500 mb"}, {"VGRD", "500 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 250.0f, -1e9},
        {"wind850", 3035, {{"UGRD", "850 mb"}, {"VGRD", "850 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"t850", 3034, {{"TMP", "850 mb"}}, Combine::None, 1.0, -273.15, -60.0f, 50.0f, -1e9},  // deg C
        {"h700", 3060, {{"HGT", "700 mb"}}, Combine::None, 0.1, 0.0, 200.0f, 350.0f, -1e9},  // dam
        {"h850", 3061, {{"HGT", "850 mb"}}, Combine::None, 0.1, 0.0, 80.0f, 200.0f, -1e9},  // dam
        {"wind300", 3062, {{"UGRD", "300 mb"}, {"VGRD", "300 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wind700", 3063, {{"UGRD", "700 mb"}, {"VGRD", "700 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"wind925", 3064, {{"UGRD", "925 mb"}, {"VGRD", "925 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"t500", 3065, {{"TMP", "500 mb"}}, Combine::None, 1.0, -273.15, -70.0f, 20.0f, -1e9},
        {"t700", 3066, {{"TMP", "700 mb"}}, Combine::None, 1.0, -273.15, -60.0f, 40.0f, -1e9},
        {"t925", 3067, {{"TMP", "925 mb"}}, Combine::None, 1.0, -273.15, -60.0f, 50.0f, -1e9},
        {"td850", 3068, {{"DPT", "850 mb"}}, Combine::None, 1.0, -273.15, -70.0f, 40.0f, -1e9},
        {"td700", 3069, {{"DPT", "700 mb"}}, Combine::None, 1.0, -273.15, -70.0f, 30.0f, -1e9},
        // --- sounding (Skew-T / hodograph): extra temps, dewpoints, RH, wind dir
        {"t250", 3084, {{"TMP", "250 mb"}}, Combine::None, 1.0, -273.15, -90.0f, -10.0f, -1e9},
        {"t300", 3085, {{"TMP", "300 mb"}}, Combine::None, 1.0, -273.15, -90.0f, 0.0f, -1e9},
        {"t400", 3086, {{"TMP", "400 mb"}}, Combine::None, 1.0, -273.15, -80.0f, 10.0f, -1e9},
        {"t1000", 3087, {{"TMP", "1000 mb"}}, Combine::None, 1.0, -273.15, -60.0f, 60.0f, -1e9},
        {"td925", 3088, {{"DPT", "925 mb"}}, Combine::None, 1.0, -273.15, -80.0f, 40.0f, -1e9},
        {"td500", 3089, {{"DPT", "500 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 10.0f, -1e9},
        {"td400", 3090, {{"DPT", "400 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 0.0f, -1e9},
        {"td300", 3091, {{"DPT", "300 mb"}}, Combine::None, 1.0, -273.15, -120.0f, -10.0f, -1e9},
        {"td250", 3092, {{"DPT", "250 mb"}}, Combine::None, 1.0, -273.15, -120.0f, -10.0f, -1e9},
        {"rh925", 3093, {{"RH", "925 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh850", 3094, {{"RH", "850 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh700", 3095, {{"RH", "700 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh500", 3096, {{"RH", "500 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh400", 3097, {{"RH", "400 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh300", 3098, {{"RH", "300 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wdir10", 3099, {{"UGRD", "10 m above ground"}, {"VGRD", "10 m above ground"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir925", 3201, {{"UGRD", "925 mb"}, {"VGRD", "925 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir850", 3202, {{"UGRD", "850 mb"}, {"VGRD", "850 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir700", 3203, {{"UGRD", "700 mb"}, {"VGRD", "700 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir500", 3204, {{"UGRD", "500 mb"}, {"VGRD", "500 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir400", 3205, {{"UGRD", "400 mb"}, {"VGRD", "400 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir300", 3206, {{"UGRD", "300 mb"}, {"VGRD", "300 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir250", 3207, {{"UGRD", "250 mb"}, {"VGRD", "250 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wind400", 3208, {{"UGRD", "400 mb"}, {"VGRD", "400 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 250.0f, -1e9},
        {"t200", 3209, {{"TMP", "200 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 0.0f, -1e9},
        {"t150", 3210, {{"TMP", "150 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 0.0f, -1e9},
        {"t100", 3211, {{"TMP", "100 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 0.0f, -1e9},
        {"td200", 3212, {{"DPT", "200 mb"}}, Combine::None, 1.0, -273.15, -130.0f, -10.0f, -1e9},
        {"td150", 3213, {{"DPT", "150 mb"}}, Combine::None, 1.0, -273.15, -130.0f, -10.0f, -1e9},
        {"td100", 3214, {{"DPT", "100 mb"}}, Combine::None, 1.0, -273.15, -140.0f, -20.0f, -1e9},
        {"rh200", 3215, {{"RH", "200 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh100", 3216, {{"RH", "100 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind200", 3217, {{"UGRD", "200 mb"}, {"VGRD", "200 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wind100", 3218, {{"UGRD", "100 mb"}, {"VGRD", "100 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir200", 3219, {{"UGRD", "200 mb"}, {"VGRD", "200 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir100", 3220, {{"UGRD", "100 mb"}, {"VGRD", "100 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        // --- extra pressure levels (full sounding resolution, from wrfprsf)
        {"t975", 3300, {{"TMP", "975 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td975", 3301, {{"DPT", "975 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh975", 3302, {{"RH", "975 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind975", 3303, {{"UGRD", "975 mb"}, {"VGRD", "975 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir975", 3304, {{"UGRD", "975 mb"}, {"VGRD", "975 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t950", 3310, {{"TMP", "950 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td950", 3311, {{"DPT", "950 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh950", 3312, {{"RH", "950 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind950", 3313, {{"UGRD", "950 mb"}, {"VGRD", "950 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir950", 3314, {{"UGRD", "950 mb"}, {"VGRD", "950 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t900", 3320, {{"TMP", "900 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td900", 3321, {{"DPT", "900 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh900", 3322, {{"RH", "900 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind900", 3323, {{"UGRD", "900 mb"}, {"VGRD", "900 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir900", 3324, {{"UGRD", "900 mb"}, {"VGRD", "900 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t875", 3330, {{"TMP", "875 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td875", 3331, {{"DPT", "875 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh875", 3332, {{"RH", "875 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind875", 3333, {{"UGRD", "875 mb"}, {"VGRD", "875 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir875", 3334, {{"UGRD", "875 mb"}, {"VGRD", "875 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t825", 3340, {{"TMP", "825 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td825", 3341, {{"DPT", "825 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh825", 3342, {{"RH", "825 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind825", 3343, {{"UGRD", "825 mb"}, {"VGRD", "825 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir825", 3344, {{"UGRD", "825 mb"}, {"VGRD", "825 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t800", 3350, {{"TMP", "800 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td800", 3351, {{"DPT", "800 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh800", 3352, {{"RH", "800 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind800", 3353, {{"UGRD", "800 mb"}, {"VGRD", "800 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir800", 3354, {{"UGRD", "800 mb"}, {"VGRD", "800 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t775", 3360, {{"TMP", "775 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td775", 3361, {{"DPT", "775 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh775", 3362, {{"RH", "775 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind775", 3363, {{"UGRD", "775 mb"}, {"VGRD", "775 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir775", 3364, {{"UGRD", "775 mb"}, {"VGRD", "775 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t750", 3370, {{"TMP", "750 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td750", 3371, {{"DPT", "750 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh750", 3372, {{"RH", "750 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind750", 3373, {{"UGRD", "750 mb"}, {"VGRD", "750 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir750", 3374, {{"UGRD", "750 mb"}, {"VGRD", "750 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t725", 3380, {{"TMP", "725 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td725", 3381, {{"DPT", "725 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh725", 3382, {{"RH", "725 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind725", 3383, {{"UGRD", "725 mb"}, {"VGRD", "725 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir725", 3384, {{"UGRD", "725 mb"}, {"VGRD", "725 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t650", 3390, {{"TMP", "650 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td650", 3391, {{"DPT", "650 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh650", 3392, {{"RH", "650 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind650", 3393, {{"UGRD", "650 mb"}, {"VGRD", "650 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir650", 3394, {{"UGRD", "650 mb"}, {"VGRD", "650 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t600", 3400, {{"TMP", "600 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td600", 3401, {{"DPT", "600 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh600", 3402, {{"RH", "600 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind600", 3403, {{"UGRD", "600 mb"}, {"VGRD", "600 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir600", 3404, {{"UGRD", "600 mb"}, {"VGRD", "600 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t550", 3410, {{"TMP", "550 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td550", 3411, {{"DPT", "550 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh550", 3412, {{"RH", "550 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind550", 3413, {{"UGRD", "550 mb"}, {"VGRD", "550 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir550", 3414, {{"UGRD", "550 mb"}, {"VGRD", "550 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t450", 3420, {{"TMP", "450 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td450", 3421, {{"DPT", "450 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh450", 3422, {{"RH", "450 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind450", 3423, {{"UGRD", "450 mb"}, {"VGRD", "450 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir450", 3424, {{"UGRD", "450 mb"}, {"VGRD", "450 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t350", 3430, {{"TMP", "350 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td350", 3431, {{"DPT", "350 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh350", 3432, {{"RH", "350 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind350", 3433, {{"UGRD", "350 mb"}, {"VGRD", "350 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir350", 3434, {{"UGRD", "350 mb"}, {"VGRD", "350 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t225", 3440, {{"TMP", "225 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td225", 3441, {{"DPT", "225 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh225", 3442, {{"RH", "225 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind225", 3443, {{"UGRD", "225 mb"}, {"VGRD", "225 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir225", 3444, {{"UGRD", "225 mb"}, {"VGRD", "225 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t175", 3450, {{"TMP", "175 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td175", 3451, {{"DPT", "175 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh175", 3452, {{"RH", "175 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind175", 3453, {{"UGRD", "175 mb"}, {"VGRD", "175 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir175", 3454, {{"UGRD", "175 mb"}, {"VGRD", "175 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t125", 3460, {{"TMP", "125 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 60.0f, -1e9},
        {"td125", 3461, {{"DPT", "125 mb"}}, Combine::None, 1.0, -273.15, -130.0f, 40.0f, -1e9},
        {"rh125", 3462, {{"RH", "125 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind125", 3463, {{"UGRD", "125 mb"}, {"VGRD", "125 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir125", 3464, {{"UGRD", "125 mb"}, {"VGRD", "125 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        // 700 mb vertical velocity, m/s -> cm/s (up positive)
        {"vv700", 3070, {{"DZDT", "700 mb"}}, Combine::None, 100.0, 0.0, -300.0f, 300.0f, -1e9},
        // Freezing level, kft MSL
        {"frzlvl", 3071, {{"HGT", "0C isotherm"}}, Combine::None, kKft, 0.0, 0.0f, 25.0f, -1e9},
        // --- precipitation
        {"refc", 3011, {{"REFC", "entire atmosphere"}}, Combine::None, 1.0, 0.0, -20.0f, 80.0f, 0.0},
        {"refd1km", 3040, {{"REFD", "1000 m above ground"}}, Combine::None, 1.0, 0.0, -20.0f, 80.0f, 0.0},
        {"maxref", 3042, {{"MAXREF", "1000 m above ground", "max"}}, Combine::None, 1.0, 0.0, -20.0f, 80.0f, 0.0},
        // m -> kft; no echo is stored as a negative height
        {"retop", 3041, {{"RETOP", "cloud top"}}, Combine::None, 0.00328084, 0.0, 0.0f, 80.0f, 0.1},
        // kg/m^2 (mm) -> inches
        {"qpf01", 3012, {{"APCP", "surface", "acc1"}}, Combine::None, kInPerMm, 0.0, 0.0f, 12.0f, -1e9},
        {"qpftot", 3036, {{"APCP", "surface", "accrun"}}, Combine::None, kInPerMm, 0.0, 0.0f, 40.0f, -1e9},
        {"pwat", 3030, {{"PWAT", kColumn}}, Combine::None, kInPerMm, 0.0, 0.0f, 4.0f, -1e9},
        {"prate", 3072, {{"PRATE", "surface"}}, Combine::None, kInPerHour, 0.0, 0.0f, 10.0f, -1e9},
        // --- winter
        {"ptype", 3039, {{"CRAIN", "surface"}, {"CSNOW", "surface"}, {"CICEP", "surface"}, {"CFRZR", "surface"}},
         Combine::PType, 1.0, 0.0, 0.0f, 5.0f, 0.5},
        {"snowtot", 3037, {{"ASNOW", "surface", "accrun"}}, Combine::None, kInPerM, 0.0, 0.0f, 150.0f, -1e9},
        {"frzrtot", 3038, {{"FRZR", "surface", "accrun"}}, Combine::None, kInPerMm, 0.0, 0.0f, 6.0f, -1e9},
        // Last hour's new snow water equivalent at 10:1, inches of snow
        {"snow01", 3073, {{"WEASD", "surface", "acc1"}}, Combine::None, kInPerMm * 10.0, 0.0, 0.0f, 20.0f, -1e9},
        {"snod", 3074, {{"SNOD", "surface"}}, Combine::None, kInPerM, 0.0, 0.0f, 200.0f, -1e9},  // in
        // Percent of the precipitation that falls frozen
        {"cpofp", 3075, {{"CPOFP", "surface"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        // --- clouds and visibility
        {"cloud", 3029, {{"TCDC", "entire atmosphere"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"vis", 3028, {{"VIS", "surface"}}, Combine::None, 1.0 / 1609.344, 0.0, 0.0f, 40.0f, -1e9},  // mi
        {"lcdc", 3076, {{"LCDC", "low cloud layer"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"mcdc", 3077, {{"MCDC", "middle cloud layer"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"hcdc", 3078, {{"HCDC", "high cloud layer"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        // Ceiling, cloud base and cloud top, kft (ceiling AGL, base/top MSL);
        // "no ceiling" is a huge height in the GRIB and lands at the top.
        {"ceiling", 3079, {{"HGT", "cloud ceiling"}}, Combine::None, kKft, 0.0, 0.0f, 60.0f, -1e9},
        {"cloudbase", 3080, {{"HGT", "cloud base"}}, Combine::None, kKft, 0.0, 0.0f, 60.0f, -1e9},
        {"cloudtop", 3081, {{"HGT", "cloud top"}}, Combine::None, kKft, 0.0, 0.0f, 70.0f, -1e9},
        // Simulated GOES brightness temperatures, K -> deg C: SBT124 is the
        // 10.7 um infrared window, SBT123 the 6.7 um water vapor band.
        {"irsat", 3043, {{"SBT124", "top of atmosphere"}}, Combine::None, 1.0, -273.15, -110.0f, 70.0f, -1e9},
        {"wvsat", 3045, {{"SBT123", "top of atmosphere"}}, Combine::None, 1.0, -273.15, -110.0f, 70.0f, -1e9},
        // --- air quality: kg/m^3 -> ug/m^3, kg/m^2 -> mg/m^2
        {"smoke", 3013, {{"MASSDEN", "8 m above ground"}}, Combine::None, 1.0e9, 0.0, 0.0f, 1500.0f, -1e9},
        {"smokecol", 3044, {{"COLMD", kColumn}}, Combine::None, 1.0e6, 0.0, 0.0f, 5000.0f, -1e9},
        // Aerosol optical thickness (smoke and dust), unitless
        {"aod", 3082, {{"AOTK", kColumn}}, Combine::None, 1.0, 0.0, 0.0f, 5.0f, -1e9},
    };
    return kProducts;
}

// GFS products (pgrb2.0p25 file). Codes 3101..; ids match the HRRR ones
// where the product is the same, so the app can share palettes. pgrb2.0p25
// has no dewpoint on pressure levels (the app derives it from RH) and none
// of the 875/825/775/725/225/175/125 mb levels.
const std::vector<ProductSpec>& gfsProducts() {
    static const std::vector<ProductSpec> kProducts = {
        // --- severe
        {"sbcape", 3101, {{"CAPE", "surface"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, -1e9},
        {"mlcape", 3102, {{"CAPE", "90-0 mb above ground"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, -1e9},
        {"mucape", 3103, {{"CAPE", "255-0 mb above ground"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, -1e9},
        {"sbcin", 3104, {{"CIN", "surface"}}, Combine::None, -1.0, 0.0, 0.0f, 1500.0f, -1e9},
        {"mlcin", 3105, {{"CIN", "90-0 mb above ground"}}, Combine::None, -1.0, 0.0, 0.0f, 1500.0f, -1e9},
        {"lftx", 3106, {{"LFTX", "surface"}}, Combine::None, 1.0, 0.0, -30.0f, 40.0f, -1e9},
        {"bestli", 3107, {{"4LFTX", "surface"}}, Combine::None, 1.0, 0.0, -30.0f, 40.0f, -1e9},
        {"srh03", 3108, {{"HLCY", "3000-0 m above ground"}}, Combine::None, 1.0, 0.0, -500.0f, 3000.0f, -1e9},
        // Surface to 500 mb bulk shear (the GFS has no 0-6 km shear field)
        {"shear500", 3109, {{"UGRD", "10 m above ground"}, {"VGRD", "10 m above ground"},
                            {"UGRD", "500 mb"}, {"VGRD", "500 mb"}},
         Combine::VecDiff, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"lapse75", 3110, {{"TMP", "700 mb"}, {"TMP", "500 mb"}, {"HGT", "700 mb"}, {"HGT", "500 mb"}},
         Combine::Lapse, 1.0, 0.0, -5.0f, 15.0f, -1e9},
        {"stmotion", 3111, {{"USTM", "6000-0 m above ground"}, {"VSTM", "6000-0 m above ground"}},
         Combine::Hypot, kKnots, 0.0, 0.0f, 150.0f, -1e9},
        // --- surface
        {"t2m", 3112, {{"TMP", "2 m above ground"}}, Combine::None, 1.8, -459.67, -80.0f, 140.0f, -1e9},
        {"td2m", 3113, {{"DPT", "2 m above ground"}}, Combine::None, 1.8, -459.67, -80.0f, 100.0f, -1e9},
        {"rh2m", 3114, {{"RH", "2 m above ground"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        // The GFS's own apparent temperature, K -> deg F
        {"feelslike", 3115, {{"APTMP", "2 m above ground"}}, Combine::None, 1.8, -459.67, -100.0f, 160.0f, -1e9},
        {"tmax", 3116, {{"TMAX", "2 m above ground", "max"}}, Combine::None, 1.8, -459.67, -80.0f, 140.0f, -1e9},
        {"tmin", 3117, {{"TMIN", "2 m above ground", "min"}}, Combine::None, 1.8, -459.67, -80.0f, 140.0f, -1e9},
        {"wind10", 3118, {{"UGRD", "10 m above ground"}, {"VGRD", "10 m above ground"}},
         Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"gust", 3119, {{"GUST", "surface"}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"mslp", 3120, {{"PRMSL", "mean sea level"}}, Combine::None, 0.01, 0.0, 900.0f, 1100.0f, -1e9},
        {"hpbl", 3121, {{"HPBL", "surface"}}, Combine::None, 1.0, 0.0, 0.0f, 8000.0f, -1e9},
        // --- upper air
        {"h500", 3122, {{"HGT", "500 mb"}}, Combine::None, 0.1, 0.0, 400.0f, 650.0f, -1e9},
        {"h700", 3123, {{"HGT", "700 mb"}}, Combine::None, 0.1, 0.0, 200.0f, 350.0f, -1e9},
        {"h850", 3124, {{"HGT", "850 mb"}}, Combine::None, 0.1, 0.0, 80.0f, 200.0f, -1e9},
        {"wind250", 3125, {{"UGRD", "250 mb"}, {"VGRD", "250 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wind300", 3166, {{"UGRD", "300 mb"}, {"VGRD", "300 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wind400", 3167, {{"UGRD", "400 mb"}, {"VGRD", "400 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 250.0f, -1e9},
        {"wind500", 3126, {{"UGRD", "500 mb"}, {"VGRD", "500 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 250.0f, -1e9},
        {"wind700", 3127, {{"UGRD", "700 mb"}, {"VGRD", "700 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"wind850", 3128, {{"UGRD", "850 mb"}, {"VGRD", "850 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"wind925", 3168, {{"UGRD", "925 mb"}, {"VGRD", "925 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"wind200", 3177, {{"UGRD", "200 mb"}, {"VGRD", "200 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wind100", 3178, {{"UGRD", "100 mb"}, {"VGRD", "100 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir10", 3169, {{"UGRD", "10 m above ground"}, {"VGRD", "10 m above ground"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir925", 3170, {{"UGRD", "925 mb"}, {"VGRD", "925 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir850", 3171, {{"UGRD", "850 mb"}, {"VGRD", "850 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir700", 3172, {{"UGRD", "700 mb"}, {"VGRD", "700 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir500", 3173, {{"UGRD", "500 mb"}, {"VGRD", "500 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir400", 3174, {{"UGRD", "400 mb"}, {"VGRD", "400 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir300", 3175, {{"UGRD", "300 mb"}, {"VGRD", "300 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir250", 3176, {{"UGRD", "250 mb"}, {"VGRD", "250 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir200", 3179, {{"UGRD", "200 mb"}, {"VGRD", "200 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wdir100", 3180, {{"UGRD", "100 mb"}, {"VGRD", "100 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t500", 3129, {{"TMP", "500 mb"}}, Combine::None, 1.0, -273.15, -70.0f, 20.0f, -1e9},
        {"t700", 3130, {{"TMP", "700 mb"}}, Combine::None, 1.0, -273.15, -60.0f, 40.0f, -1e9},
        {"t850", 3131, {{"TMP", "850 mb"}}, Combine::None, 1.0, -273.15, -60.0f, 50.0f, -1e9},
        {"t925", 3149, {{"TMP", "925 mb"}}, Combine::None, 1.0, -273.15, -60.0f, 50.0f, -1e9},
        {"t300", 3150, {{"TMP", "300 mb"}}, Combine::None, 1.0, -273.15, -90.0f, 0.0f, -1e9},
        {"t250", 3151, {{"TMP", "250 mb"}}, Combine::None, 1.0, -273.15, -90.0f, -10.0f, -1e9},
        {"t200", 3181, {{"TMP", "200 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 0.0f, -1e9},
        {"t150", 3182, {{"TMP", "150 mb"}}, Combine::None, 1.0, -273.15, -100.0f, 0.0f, -1e9},
        {"t100", 3183, {{"TMP", "100 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 0.0f, -1e9},
        {"t400", 3152, {{"TMP", "400 mb"}}, Combine::None, 1.0, -273.15, -80.0f, 10.0f, -1e9},
        {"t1000", 3153, {{"TMP", "1000 mb"}}, Combine::None, 1.0, -273.15, -60.0f, 60.0f, -1e9},
        {"rh700", 3132, {{"RH", "700 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh925", 3154, {{"RH", "925 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh850", 3155, {{"RH", "850 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh500", 3156, {{"RH", "500 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh400", 3157, {{"RH", "400 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh300", 3158, {{"RH", "300 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh200", 3186, {{"RH", "200 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"rh100", 3187, {{"RH", "100 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        // --- extra pressure levels (full sounding resolution)
        {"t975", 3400, {{"TMP", "975 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh975", 3402, {{"RH", "975 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind975", 3403, {{"UGRD", "975 mb"}, {"VGRD", "975 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir975", 3404, {{"UGRD", "975 mb"}, {"VGRD", "975 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t950", 3410, {{"TMP", "950 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh950", 3412, {{"RH", "950 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind950", 3413, {{"UGRD", "950 mb"}, {"VGRD", "950 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir950", 3414, {{"UGRD", "950 mb"}, {"VGRD", "950 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t900", 3420, {{"TMP", "900 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh900", 3422, {{"RH", "900 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind900", 3423, {{"UGRD", "900 mb"}, {"VGRD", "900 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir900", 3424, {{"UGRD", "900 mb"}, {"VGRD", "900 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t800", 3450, {{"TMP", "800 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh800", 3452, {{"RH", "800 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind800", 3453, {{"UGRD", "800 mb"}, {"VGRD", "800 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir800", 3454, {{"UGRD", "800 mb"}, {"VGRD", "800 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t750", 3470, {{"TMP", "750 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh750", 3472, {{"RH", "750 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind750", 3473, {{"UGRD", "750 mb"}, {"VGRD", "750 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir750", 3474, {{"UGRD", "750 mb"}, {"VGRD", "750 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t650", 3490, {{"TMP", "650 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh650", 3492, {{"RH", "650 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind650", 3493, {{"UGRD", "650 mb"}, {"VGRD", "650 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir650", 3494, {{"UGRD", "650 mb"}, {"VGRD", "650 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t600", 3500, {{"TMP", "600 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh600", 3502, {{"RH", "600 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind600", 3503, {{"UGRD", "600 mb"}, {"VGRD", "600 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir600", 3504, {{"UGRD", "600 mb"}, {"VGRD", "600 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t550", 3510, {{"TMP", "550 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh550", 3512, {{"RH", "550 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind550", 3513, {{"UGRD", "550 mb"}, {"VGRD", "550 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir550", 3514, {{"UGRD", "550 mb"}, {"VGRD", "550 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t450", 3520, {{"TMP", "450 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh450", 3522, {{"RH", "450 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind450", 3523, {{"UGRD", "450 mb"}, {"VGRD", "450 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir450", 3524, {{"UGRD", "450 mb"}, {"VGRD", "450 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t350", 3530, {{"TMP", "350 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh350", 3532, {{"RH", "350 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind350", 3533, {{"UGRD", "350 mb"}, {"VGRD", "350 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir350", 3534, {{"UGRD", "350 mb"}, {"VGRD", "350 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t70", 3570, {{"TMP", "70 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh70", 3572, {{"RH", "70 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind70", 3573, {{"UGRD", "70 mb"}, {"VGRD", "70 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir70", 3574, {{"UGRD", "70 mb"}, {"VGRD", "70 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t50", 3580, {{"TMP", "50 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh50", 3582, {{"RH", "50 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind50", 3583, {{"UGRD", "50 mb"}, {"VGRD", "50 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir50", 3584, {{"UGRD", "50 mb"}, {"VGRD", "50 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t30", 3590, {{"TMP", "30 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh30", 3592, {{"RH", "30 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind30", 3593, {{"UGRD", "30 mb"}, {"VGRD", "30 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir30", 3594, {{"UGRD", "30 mb"}, {"VGRD", "30 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t20", 3600, {{"TMP", "20 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh20", 3602, {{"RH", "20 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind20", 3603, {{"UGRD", "20 mb"}, {"VGRD", "20 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir20", 3604, {{"UGRD", "20 mb"}, {"VGRD", "20 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        // No wind at 10 mb: "wind10"/"wdir10" are the 10 m wind above.
        {"t10", 3610, {{"TMP", "10 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh10", 3612, {{"RH", "10 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        // 500 mb absolute vorticity, 1/s -> 10^-5 /s
        {"vort500", 3133, {{"ABSV", "500 mb"}}, Combine::None, 1.0e5, 0.0, -40.0f, 80.0f, -1e9},
        {"frzlvl", 3134, {{"HGT", "0C isotherm"}}, Combine::None, kKft, 0.0, 0.0f, 25.0f, -1e9},
        // --- precipitation
        {"refc", 3135, {{"REFC", "entire atmosphere"}}, Combine::None, 1.0, 0.0, -20.0f, 80.0f, 0.0},
        // The last 6 hours, and since the run started (kg/m^2 -> in)
        {"qpf06", 3136, {{"APCP", "surface", "acc1"}}, Combine::None, kInPerMm, 0.0, 0.0f, 20.0f, -1e9},
        {"qpftot", 3137, {{"APCP", "surface", "accrun"}}, Combine::None, kInPerMm, 0.0, 0.0f, 60.0f, -1e9},
        {"pwat", 3138, {{"PWAT", kColumn}}, Combine::None, kInPerMm, 0.0, 0.0f, 4.0f, -1e9},
        {"prate", 3139, {{"PRATE", "surface"}}, Combine::None, kInPerHour, 0.0, 0.0f, 10.0f, -1e9},
        // --- winter
        {"ptype", 3140, {{"CRAIN", "surface"}, {"CSNOW", "surface"}, {"CICEP", "surface"}, {"CFRZR", "surface"}},
         Combine::PType, 1.0, 0.0, 0.0f, 5.0f, 0.5},
        {"snod", 3141, {{"SNOD", "surface"}}, Combine::None, kInPerM, 0.0, 0.0f, 200.0f, -1e9},
        // The GFS files carry no snowfall or ice accumulation: the last 6 h of
        // precipitation times the share of those hours the categorical type
        // held (CSNOW / CFRZR averaged over the step). Snow at 10:1, inches;
        // freezing rain as inches of liquid, the upper bound of ice accrual.
        {"snow06", 3190, {{"APCP", "surface", "acc1"}, {"CSNOW", "surface", "ave"}}, Combine::Mask, kInPerMm * 10.0, 0.0, 0.0f, 60.0f, -1e9},
        {"frzr06", 3191, {{"APCP", "surface", "acc1"}, {"CFRZR", "surface", "ave"}}, Combine::Mask, kInPerMm, 0.0, 0.0f, 4.0f, -1e9},
        {"cpofp", 3142, {{"CPOFP", "surface"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        // --- clouds
        {"cloud", 3143, {{"TCDC", "entire atmosphere"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"lcdc", 3144, {{"LCDC", "low cloud layer"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"mcdc", 3145, {{"MCDC", "middle cloud layer"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"hcdc", 3146, {{"HCDC", "high cloud layer"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"vis", 3147, {{"VIS", "surface"}}, Combine::None, 1.0 / 1609.344, 0.0, 0.0f, 40.0f, -1e9},
        {"ceiling", 3148, {{"HGT", "cloud ceiling"}}, Combine::None, kKft, 0.0, 0.0f, 60.0f, -1e9},
    };
    return kProducts;
}


const std::vector<ProductSpec>& rrfsProducts() {
    static const std::vector<ProductSpec> kProducts = {
        {"refc", 4001, {{"REFC", kColumn}}, Combine::None, 1.0, 0.0, -20.0f, 80.0f, 0.0},
        {"t2m", 4002, {{"TMP", "2 m above ground"}}, Combine::None, 1.8, -459.67, -80.0f, 140.0f, -1e9},
        {"td2m", 4003, {{"DPT", "2 m above ground"}}, Combine::None, 1.8, -459.67, -80.0f, 100.0f, -1e9},
        {"rh2m", 4004, {{"RH", "2 m above ground"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind10", 4005, {{"UGRD", "10 m above ground"}, {"VGRD", "10 m above ground"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"wdir10", 4006, {{"UGRD", "10 m above ground"}, {"VGRD", "10 m above ground"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"gust", 4007, {{"GUST", "surface"}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"mslp", 4008, {{"MSLET", "mean sea level"}}, Combine::None, 0.01, 0.0, 900.0f, 1100.0f, -1e9},
        {"sbcape", 4009, {{"CAPE", "surface"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, -1e9},
        {"mlcape", 4010, {{"CAPE", "90-0 mb above ground"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, -1e9},
        {"sbcin", 4011, {{"CIN", "surface"}}, Combine::None, -1.0, 0.0, 0.0f, 1500.0f, -1e9},
        {"pwat", 4012, {{"PWAT", kColumn}}, Combine::None, kInPerMm, 0.0, 0.0f, 4.0f, -1e9},
        {"qpf01", 4013, {{"APCP", "surface", "acc1"}}, Combine::None, kInPerMm, 0.0, 0.0f, 12.0f, -1e9},
        {"ptype", 4014, {{"CRAIN", "surface"}, {"CSNOW", "surface"}, {"CICEP", "surface"}, {"CFRZR", "surface"}}, Combine::PType, 1.0, 0.0, 0.0f, 5.0f, 0.5},
        // Snowfall since the run started (variable density), inches
        {"snowtot", 4016, {{"ASNOW", "surface", "accrun"}}, Combine::None, kInPerM, 0.0, 0.0f, 150.0f, -1e9},
        {"cloud", 4015, {{"TCDC", kColumn}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"t1000", 4100, {{"TMP", "1000 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td1000", 4101, {{"DPT", "1000 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh1000", 4102, {{"RH", "1000 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind1000", 4103, {{"UGRD", "1000 mb"}, {"VGRD", "1000 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir1000", 4104, {{"UGRD", "1000 mb"}, {"VGRD", "1000 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t925", 4110, {{"TMP", "925 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td925", 4111, {{"DPT", "925 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh925", 4112, {{"RH", "925 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind925", 4113, {{"UGRD", "925 mb"}, {"VGRD", "925 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir925", 4114, {{"UGRD", "925 mb"}, {"VGRD", "925 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t850", 4120, {{"TMP", "850 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td850", 4121, {{"DPT", "850 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh850", 4122, {{"RH", "850 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind850", 4123, {{"UGRD", "850 mb"}, {"VGRD", "850 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir850", 4124, {{"UGRD", "850 mb"}, {"VGRD", "850 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t700", 4130, {{"TMP", "700 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td700", 4131, {{"DPT", "700 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh700", 4132, {{"RH", "700 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind700", 4133, {{"UGRD", "700 mb"}, {"VGRD", "700 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir700", 4134, {{"UGRD", "700 mb"}, {"VGRD", "700 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t500", 4140, {{"TMP", "500 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td500", 4141, {{"DPT", "500 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh500", 4142, {{"RH", "500 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind500", 4143, {{"UGRD", "500 mb"}, {"VGRD", "500 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir500", 4144, {{"UGRD", "500 mb"}, {"VGRD", "500 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t400", 4150, {{"TMP", "400 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td400", 4151, {{"DPT", "400 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh400", 4152, {{"RH", "400 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind400", 4153, {{"UGRD", "400 mb"}, {"VGRD", "400 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir400", 4154, {{"UGRD", "400 mb"}, {"VGRD", "400 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t300", 4160, {{"TMP", "300 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td300", 4161, {{"DPT", "300 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh300", 4162, {{"RH", "300 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind300", 4163, {{"UGRD", "300 mb"}, {"VGRD", "300 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir300", 4164, {{"UGRD", "300 mb"}, {"VGRD", "300 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t250", 4170, {{"TMP", "250 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td250", 4171, {{"DPT", "250 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh250", 4172, {{"RH", "250 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind250", 4173, {{"UGRD", "250 mb"}, {"VGRD", "250 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir250", 4174, {{"UGRD", "250 mb"}, {"VGRD", "250 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t200", 4180, {{"TMP", "200 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td200", 4181, {{"DPT", "200 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh200", 4182, {{"RH", "200 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind200", 4183, {{"UGRD", "200 mb"}, {"VGRD", "200 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir200", 4184, {{"UGRD", "200 mb"}, {"VGRD", "200 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t100", 4190, {{"TMP", "100 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td100", 4191, {{"DPT", "100 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh100", 4192, {{"RH", "100 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind100", 4193, {{"UGRD", "100 mb"}, {"VGRD", "100 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir100", 4194, {{"UGRD", "100 mb"}, {"VGRD", "100 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t975", 4200, {{"TMP", "975 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td975", 4201, {{"DPT", "975 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh975", 4202, {{"RH", "975 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind975", 4203, {{"UGRD", "975 mb"}, {"VGRD", "975 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir975", 4204, {{"UGRD", "975 mb"}, {"VGRD", "975 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t950", 4210, {{"TMP", "950 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td950", 4211, {{"DPT", "950 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh950", 4212, {{"RH", "950 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind950", 4213, {{"UGRD", "950 mb"}, {"VGRD", "950 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir950", 4214, {{"UGRD", "950 mb"}, {"VGRD", "950 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t900", 4220, {{"TMP", "900 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td900", 4221, {{"DPT", "900 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh900", 4222, {{"RH", "900 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind900", 4223, {{"UGRD", "900 mb"}, {"VGRD", "900 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir900", 4224, {{"UGRD", "900 mb"}, {"VGRD", "900 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t875", 4230, {{"TMP", "875 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td875", 4231, {{"DPT", "875 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh875", 4232, {{"RH", "875 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind875", 4233, {{"UGRD", "875 mb"}, {"VGRD", "875 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir875", 4234, {{"UGRD", "875 mb"}, {"VGRD", "875 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t825", 4240, {{"TMP", "825 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td825", 4241, {{"DPT", "825 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh825", 4242, {{"RH", "825 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind825", 4243, {{"UGRD", "825 mb"}, {"VGRD", "825 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir825", 4244, {{"UGRD", "825 mb"}, {"VGRD", "825 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t800", 4250, {{"TMP", "800 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td800", 4251, {{"DPT", "800 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh800", 4252, {{"RH", "800 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind800", 4253, {{"UGRD", "800 mb"}, {"VGRD", "800 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir800", 4254, {{"UGRD", "800 mb"}, {"VGRD", "800 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t775", 4260, {{"TMP", "775 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td775", 4261, {{"DPT", "775 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh775", 4262, {{"RH", "775 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind775", 4263, {{"UGRD", "775 mb"}, {"VGRD", "775 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir775", 4264, {{"UGRD", "775 mb"}, {"VGRD", "775 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t750", 4270, {{"TMP", "750 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td750", 4271, {{"DPT", "750 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh750", 4272, {{"RH", "750 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind750", 4273, {{"UGRD", "750 mb"}, {"VGRD", "750 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir750", 4274, {{"UGRD", "750 mb"}, {"VGRD", "750 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t725", 4280, {{"TMP", "725 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td725", 4281, {{"DPT", "725 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh725", 4282, {{"RH", "725 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind725", 4283, {{"UGRD", "725 mb"}, {"VGRD", "725 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir725", 4284, {{"UGRD", "725 mb"}, {"VGRD", "725 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t650", 4290, {{"TMP", "650 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td650", 4291, {{"DPT", "650 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh650", 4292, {{"RH", "650 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind650", 4293, {{"UGRD", "650 mb"}, {"VGRD", "650 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir650", 4294, {{"UGRD", "650 mb"}, {"VGRD", "650 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t600", 4300, {{"TMP", "600 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td600", 4301, {{"DPT", "600 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh600", 4302, {{"RH", "600 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind600", 4303, {{"UGRD", "600 mb"}, {"VGRD", "600 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir600", 4304, {{"UGRD", "600 mb"}, {"VGRD", "600 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t550", 4310, {{"TMP", "550 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td550", 4311, {{"DPT", "550 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh550", 4312, {{"RH", "550 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind550", 4313, {{"UGRD", "550 mb"}, {"VGRD", "550 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir550", 4314, {{"UGRD", "550 mb"}, {"VGRD", "550 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t450", 4320, {{"TMP", "450 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td450", 4321, {{"DPT", "450 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh450", 4322, {{"RH", "450 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind450", 4323, {{"UGRD", "450 mb"}, {"VGRD", "450 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir450", 4324, {{"UGRD", "450 mb"}, {"VGRD", "450 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t350", 4330, {{"TMP", "350 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td350", 4331, {{"DPT", "350 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh350", 4332, {{"RH", "350 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind350", 4333, {{"UGRD", "350 mb"}, {"VGRD", "350 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir350", 4334, {{"UGRD", "350 mb"}, {"VGRD", "350 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t225", 4340, {{"TMP", "225 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td225", 4341, {{"DPT", "225 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh225", 4342, {{"RH", "225 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind225", 4343, {{"UGRD", "225 mb"}, {"VGRD", "225 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir225", 4344, {{"UGRD", "225 mb"}, {"VGRD", "225 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t175", 4350, {{"TMP", "175 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td175", 4351, {{"DPT", "175 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh175", 4352, {{"RH", "175 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind175", 4353, {{"UGRD", "175 mb"}, {"VGRD", "175 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir175", 4354, {{"UGRD", "175 mb"}, {"VGRD", "175 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t150", 4360, {{"TMP", "150 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td150", 4361, {{"DPT", "150 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh150", 4362, {{"RH", "150 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind150", 4363, {{"UGRD", "150 mb"}, {"VGRD", "150 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir150", 4364, {{"UGRD", "150 mb"}, {"VGRD", "150 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t125", 4370, {{"TMP", "125 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"td125", 4371, {{"DPT", "125 mb"}}, Combine::None, 1.0, -273.15, -140.0f, 40.0f, -1e9},
        {"rh125", 4372, {{"RH", "125 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind125", 4373, {{"UGRD", "125 mb"}, {"VGRD", "125 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir125", 4374, {{"UGRD", "125 mb"}, {"VGRD", "125 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
    };
    return kProducts;
}

// GEFS mean products (pgrb2s 0.25 degree, then pgrb2a 0.5 degree) and
// spread products (src 1). Isobaric levels: 1000/925/850/700/500/250/200/100/
// 50/10 mb, no dewpoint aloft; total cloud only as a 6-hour average.
const std::vector<ProductSpec>& gefsMeanProducts() {
    static const std::vector<ProductSpec> kProducts = {
        // Ensemble spread: the members' standard deviation, in the mean's units
        // (a temperature difference has no offset).
        {"t2m_spread", 5300, {{"TMP", "2 m above ground", nullptr, 1}}, Combine::None, 1.8, 0.0, 0.0f, 40.0f, -1e9},
        {"td2m_spread", 5301, {{"DPT", "2 m above ground", nullptr, 1}}, Combine::None, 1.8, 0.0, 0.0f, 40.0f, -1e9},
        {"gust_spread", 5302, {{"GUST", "surface", nullptr, 1}}, Combine::None, kKnots, 0.0, 0.0f, 60.0f, -1e9},
        {"mslp_spread", 5303, {{"PRMSL", "mean sea level", nullptr, 1}}, Combine::None, 0.01, 0.0, 0.0f, 30.0f, -1e9},
        {"qpf06_spread", 5304, {{"APCP", "surface", "acc1", 1}}, Combine::None, kInPerMm, 0.0, 0.0f, 4.0f, -1e9},
        {"t850_spread", 5305, {{"TMP", "850 mb", nullptr, 1}}, Combine::None, 1.0, 0.0, 0.0f, 20.0f, -1e9},
        {"t2m", 5001, {{"TMP", "2 m above ground"}}, Combine::None, 1.8, -459.67, -80.0f, 140.0f, -1e9},
        {"td2m", 5002, {{"DPT", "2 m above ground"}}, Combine::None, 1.8, -459.67, -80.0f, 100.0f, -1e9},
        {"rh2m", 5003, {{"RH", "2 m above ground"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind10", 5004, {{"UGRD", "10 m above ground"}, {"VGRD", "10 m above ground"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"wdir10", 5005, {{"UGRD", "10 m above ground"}, {"VGRD", "10 m above ground"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"gust", 5006, {{"GUST", "surface"}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, -1e9},
        {"mslp", 5007, {{"PRMSL", "mean sea level"}}, Combine::None, 0.01, 0.0, 900.0f, 1100.0f, -1e9},
        {"sbcape", 5008, {{"CAPE", "surface"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, -1e9},
        {"pwat", 5009, {{"PWAT", kColumn}}, Combine::None, kInPerMm, 0.0, 0.0f, 4.0f, -1e9},
        {"qpf06", 5010, {{"APCP", "surface", "acc1"}}, Combine::None, kInPerMm, 0.0, 0.0f, 20.0f, -1e9},
        // As the GFS: mean precipitation times the mean share of the step that
        // was snow / freezing rain (an approximation of the members' mean).
        {"snow06", 5012, {{"APCP", "surface", "acc1"}, {"CSNOW", "surface", "ave"}}, Combine::Mask, kInPerMm * 10.0, 0.0, 0.0f, 60.0f, -1e9},
        {"frzr06", 5013, {{"APCP", "surface", "acc1"}, {"CFRZR", "surface", "ave"}}, Combine::Mask, kInPerMm, 0.0, 0.0f, 4.0f, -1e9},
        {"cloud", 5011, {{"TCDC", "entire atmosphere", "ave"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"t1000", 5100, {{"TMP", "1000 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh1000", 5102, {{"RH", "1000 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind1000", 5103, {{"UGRD", "1000 mb"}, {"VGRD", "1000 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir1000", 5104, {{"UGRD", "1000 mb"}, {"VGRD", "1000 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t925", 5110, {{"TMP", "925 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh925", 5112, {{"RH", "925 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind925", 5113, {{"UGRD", "925 mb"}, {"VGRD", "925 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir925", 5114, {{"UGRD", "925 mb"}, {"VGRD", "925 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t850", 5120, {{"TMP", "850 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh850", 5122, {{"RH", "850 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind850", 5123, {{"UGRD", "850 mb"}, {"VGRD", "850 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir850", 5124, {{"UGRD", "850 mb"}, {"VGRD", "850 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t700", 5130, {{"TMP", "700 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh700", 5132, {{"RH", "700 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind700", 5133, {{"UGRD", "700 mb"}, {"VGRD", "700 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir700", 5134, {{"UGRD", "700 mb"}, {"VGRD", "700 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t500", 5140, {{"TMP", "500 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh500", 5142, {{"RH", "500 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind500", 5143, {{"UGRD", "500 mb"}, {"VGRD", "500 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir500", 5144, {{"UGRD", "500 mb"}, {"VGRD", "500 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wind400", 5153, {{"UGRD", "400 mb"}, {"VGRD", "400 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir400", 5154, {{"UGRD", "400 mb"}, {"VGRD", "400 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"wind300", 5163, {{"UGRD", "300 mb"}, {"VGRD", "300 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir300", 5164, {{"UGRD", "300 mb"}, {"VGRD", "300 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t250", 5170, {{"TMP", "250 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh250", 5172, {{"RH", "250 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind250", 5173, {{"UGRD", "250 mb"}, {"VGRD", "250 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir250", 5174, {{"UGRD", "250 mb"}, {"VGRD", "250 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t200", 5180, {{"TMP", "200 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh200", 5182, {{"RH", "200 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind200", 5183, {{"UGRD", "200 mb"}, {"VGRD", "200 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir200", 5184, {{"UGRD", "200 mb"}, {"VGRD", "200 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
        {"t100", 5190, {{"TMP", "100 mb"}}, Combine::None, 1.0, -273.15, -110.0f, 60.0f, -1e9},
        {"rh100", 5192, {{"RH", "100 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, -1e9},
        {"wind100", 5193, {{"UGRD", "100 mb"}, {"VGRD", "100 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, -1e9},
        {"wdir100", 5194, {{"UGRD", "100 mb"}, {"VGRD", "100 mb"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, -1e9},
    };
    return kProducts;
}

// ------------------------------------------------------------------ models

std::string hrrrFile(const std::tm& cycle, int fh) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "hrrr.%04d%02d%02d/conus/hrrr.t%02dz.wrfsfcf%02d.grib2",
                  cycle.tm_year + 1900, cycle.tm_mon + 1, cycle.tm_mday, cycle.tm_hour, fh);
    return buf;
}
// HRRR pressure-level file (wrfprsf): full isobaric stack for soundings.
std::string hrrrPrsFile(const std::tm& cycle, int fh) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "hrrr.%04d%02d%02d/conus/hrrr.t%02dz.wrfprsf%02d.grib2",
                  cycle.tm_year + 1900, cycle.tm_mon + 1, cycle.tm_mday, cycle.tm_hour, fh);
    return buf;
}

std::string gfsFile(const std::tm& cycle, int fh) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "gfs.%04d%02d%02d/%02d/atmos/gfs.t%02dz.pgrb2.0p25.f%03d",
                  cycle.tm_year + 1900, cycle.tm_mon + 1, cycle.tm_mday, cycle.tm_hour, cycle.tm_hour, fh);
    return buf;
}

// RRFS (deterministic, CONUS, 3km) - pressure level file (primary) + 2dfld (secondary).
// Operational RRFS on AWS/NOMADS: rrfs.YYYYMMDD/HH/rrfs.tHHz.prslev.3km.fFFF.conus.grib2
std::string rrfsFile(const std::tm& cycle, int fh) {
    char buf[160];
    std::snprintf(buf, sizeof buf,
                  "rrfs.%04d%02d%02d/%02d/rrfs.t%02dz.prslev.3km.f%03d.conus.grib2",
                  cycle.tm_year + 1900, cycle.tm_mon + 1, cycle.tm_mday, cycle.tm_hour, cycle.tm_hour, fh);
    return buf;
}
// RRFS 2D fields (rrfs.tHHz.2dfld.3km.fFFF.conus.grib2): every surface and
// column product (2 m, 10 m, REFC, CAPE/CIN, PWAT, APCP, ptype, clouds, MSLET).
// prslev carries only the isobaric levels.
std::string rrfs2dFile(const std::tm& cycle, int fh) {
    char buf[160];
    std::snprintf(buf, sizeof buf,
                  "rrfs.%04d%02d%02d/%02d/rrfs.t%02dz.2dfld.3km.f%03d.conus.grib2",
                  cycle.tm_year + 1900, cycle.tm_mon + 1, cycle.tm_mday, cycle.tm_hour, cycle.tm_hour, fh);
    return buf;
}
// GEFS mean (0.25 deg) - pgrb2s contains common isobaric/surface fields.
std::string gefsMeanFile(const std::tm& cycle, int fh) {
    char buf[160];
    std::snprintf(buf, sizeof buf,
                  "gefs.%04d%02d%02d/%02d/atmos/pgrb2sp25/geavg.t%02dz.pgrb2s.0p25.f%03d",
                  cycle.tm_year + 1900, cycle.tm_mon + 1, cycle.tm_mday, cycle.tm_hour, cycle.tm_hour, fh);
    return buf;
}

// GEFS 0.5 degree "a" files: the pressure levels the 0.25 degree "s" files lack.
std::string gefsMeanFileA(const std::tm& cycle, int fh) {
    char buf[160];
    std::snprintf(buf, sizeof buf,
                  "gefs.%04d%02d%02d/%02d/atmos/pgrb2ap5/geavg.t%02dz.pgrb2a.0p50.f%03d",
                  cycle.tm_year + 1900, cycle.tm_mon + 1, cycle.tm_mday, cycle.tm_hour, cycle.tm_hour, fh);
    return buf;
}
// GEFS ensemble spread (standard deviation of the 31 members).
std::string gefsSpreadFile(const std::tm& cycle, int fh) {
    char buf[160];
    std::snprintf(buf, sizeof buf,
                  "gefs.%04d%02d%02d/%02d/atmos/pgrb2sp25/gespr.t%02dz.pgrb2s.0p25.f%03d",
                  cycle.tm_year + 1900, cycle.tm_mon + 1, cycle.tm_mday, cycle.tm_hour, cycle.tm_hour, fh);
    return buf;
}
std::string gefsSpreadFileA(const std::tm& cycle, int fh) {
    char buf[160];
    std::snprintf(buf, sizeof buf,
                  "gefs.%04d%02d%02d/%02d/atmos/pgrb2ap5/gespr.t%02dz.pgrb2a.0p50.f%03d",
                  cycle.tm_year + 1900, cycle.tm_mon + 1, cycle.tm_mday, cycle.tm_hour, cycle.tm_hour, fh);
    return buf;
}

bool isExtendedCycle(const std::tm& cycle) { return cycle.tm_hour % 6 == 0; }

int hrrrLastHour(const Options& o, const std::tm& cycle) {
    return std::min(o.maxForecastHour, isExtendedCycle(cycle) ? 48 : 18);
}
int gfsLastHour(const Options& o, const std::tm&) { return o.gfsMaxForecastHour; }
int hrrrStep(const Options&, int) { return 1; }
int gfsStepFn(const Options& o, int) { return o.gfsStep; }

const ModelDef& hrrrModel() {
    static const ModelDef kModel = [] {
        ModelDef m{"hrrr", "HRRR", sci::aws::kHrrrBucket,
                            "https://nomads.ncep.noaa.gov/pub/data/nccf/com/hrrr/prod/",
                            &hrrrProducts(), OutputGrid{}, 1, 1, hrrrFile, hrrrPrsFile, hrrrLastHour, hrrrStep, 3, 2};
        m.priority = 0;
        m.summary = "High-Resolution Rapid Refresh, CONUS 3 km, hourly; to 48 h at 00/06/12/18z";
        return m;
    }();
    return kModel;
}

// GFS: global 0.25 degree grid.
const ModelDef& gfsModel() {
    static const ModelDef kModel = [] {
        ModelDef m{"gfs", "GFS", sci::aws::kGfsBucket,
                            "https://nomads.ncep.noaa.gov/pub/data/nccf/com/gfs/prod/",
                            &gfsProducts(), OutputGrid{90.0, -90.0, -180.0, 180.0, 0.25}, 6, 6,
                            gfsFile, nullptr, gfsLastHour, gfsStepFn, 2, 3};
        m.priority = 1;
        m.summary = "Global Forecast System, 0.25 deg, to 384 h";
        return m;
    }();
    return kModel;
}

int rrfsLastHour(const Options& /*o*/, const std::tm& cycle) {
    // RRFS: long runs (60h) at 00/06/12/18z, short (18h) otherwise.
    return (cycle.tm_hour % 6 == 0) ? 60 : 18;
}
int rrfsStep(const Options& /*o*/, int /*fh*/) { return 1; }

const ModelDef& rrfsModel() {
    // CONUS 3km on Lambert grid (remapped to lat/lon by the existing mapper).
    static const ModelDef kModel = [] {
        ModelDef m{"rrfs", "RRFS", "noaa-rrfs-ops-pds",
                            "https://nomads.ncep.noaa.gov/pub/data/nccf/com/rrfs/prod/",
                            &rrfsProducts(),
                            OutputGrid{}, 1, 1, rrfsFile, rrfs2dFile, rrfsLastHour, rrfsStep, 2, 3};
        m.priority = 1;
        m.summary = "Rapid Refresh Forecast System, CONUS 3 km, to 60 h";
        return m;
    }();
    return kModel;
}

int gefsLastHourFn(const Options& /*o*/, const std::tm& /*cycle*/) { return 240; }
int gefsStep(const Options& /*o*/, int fh) { return fh < 240 ? 6 : 6; }

const ModelDef& gefsMeanModel() {
    // GEFS mean, global 0.25 degree grid.
    static const ModelDef kModel = [] {
        ModelDef m{"gefs", "GEFS", "noaa-gefs-pds",
                            "https://nomads.ncep.noaa.gov/pub/data/nccf/com/gens/prod/",
                            &gefsMeanProducts(),
                            OutputGrid{90.0, -90.0, -180.0, 180.0, 0.25},
                            6, 6, gefsMeanFile, gefsMeanFileA, gefsLastHourFn, gefsStep, 2, 3,
                            gefsSpreadFile, gefsSpreadFileA};
        m.priority = 1;
        m.summary = "GEFS ensemble mean and spread, global, to 240 h";
        return m;
    }();
    return kModel;
}

// Every model, the core ones first.
const std::vector<const ModelDef*>& allModels() {
    static const std::vector<const ModelDef*> kAll = [] {
        std::vector<const ModelDef*> v{&hrrrModel(), &gfsModel(), &rrfsModel(), &gefsMeanModel()};
        const auto& suite = suiteModels(hrrrProducts(), rrfsProducts());
        v.insert(v.end(), suite.begin(), suite.end());
        return v;
    }();
    return kAll;
}

// What runs without --models: the models the app's Forecast page reads.
const std::set<std::string>& coreModels() {
    static const std::set<std::string> kCore{"hrrr", "gfs", "rrfs", "gefs", "nbm"};
    return kCore;
}

// "hrrr,nbm", "core", "all" or a mix. False, with the offending name logged,
// on a model that does not exist.
bool parseModelList(const std::string& text, std::set<std::string>& out) {
    std::set<std::string> list;
    std::stringstream ss(text);
    for (std::string name; std::getline(ss, name, ',');) {
        name.erase(std::remove_if(name.begin(), name.end(), [](unsigned char c) { return std::isspace(c); }), name.end());
        if (name.empty()) continue;
        if (name == "core") { list.insert(coreModels().begin(), coreModels().end()); continue; }
        bool known = name == "all";
        for (const ModelDef* m : allModels())
            if (name == "all" || name == m->id) { list.insert(m->id); known = true; }
        if (!known) {
            logError("Unknown model \"" + name + "\" (--list-models shows them)");
            return false;
        }
    }
    if (list.empty()) { logError("No models given (--list-models shows them)"); return false; }
    out = std::move(list);
    return true;
}

void printModels() {
    for (const ModelDef* m : allModels())
        std::cout << (coreModels().count(m->id) ? "* " : "  ") << std::left << std::setw(8) << m->id
                  << std::setw(4) << m->products->size() << " products  " << m->summary << "\n";
    std::cout << "* = core: runs without --models\n";
}

void printUsage(const char* argv0) {
    std::cout
        << "Usage: " << argv0 << " [options]\n"
        << "  --data-dir DIR        Output directory (default: <data root>/models)\n"
        << "  --once                One pass, then exit\n"
        << "  --models LIST         Models to process, e.g. hrrr,nbm,ifs; \"core\" (default:\n"
        << "                        hrrr,gfs,rrfs,gefs,nbm) or \"all\"\n"
        << "  --list-models         Show every model, then exit\n"
        << "  --interval N          Seconds between passes (default: 180)\n"
        << "  --max-fh N            Last forecast hour (default: 48; hourly runs stop at 18,\n"
        << "                        the 00/06/12/18z runs go to 48)\n"
        << "  --keep-runs N         Newest runs kept (default: 3), plus the newest 00/06/12/18z\n"
        << "                        run (and the one before it until the new one is complete)\n"
        << "  --grid-step DEG       HRRR output grid step in degrees (default: 0.04)\n"
        << "  --gfs-max-fh N        Last GFS forecast hour (default: 384)\n"
        << "  --gfs-step N          Hours between GFS frames, 3 or 6 (default: 3; 6-hour\n"
        << "                        precipitation is only written on 6-hour steps)\n"
        << "  --threads N           Parallel byte-range downloads (default: 8)\n"
        << "  --parallel N          Forecast hours worked on at once, over all models\n"
        << "                        (default: 4)\n"
        << "  --nomads-only         Skip the AWS bucket\n"
        << "  --products LIST       Only these product ids, e.g. snow06,frzr06 (testing)\n"
        << "  --limit-fh N          No model goes past this forecast hour (testing)\n";
}

bool parseOptions(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&](std::string& out) {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        std::string v;
        try {
            if (arg == "--help" || arg == "-h") { printUsage(argv[0]); return false; }
            else if (arg == "--once") o.once = true;
            else if (arg == "--nomads-only") o.nomadsOnly = true;
            else if (arg == "--data-dir" && next(v)) {
                o.dataDir = sci::core::resolve_data_dir("models", v);
                o.dataDirFromCli = true;
            }
            else if (arg == "--interval" && next(v)) o.intervalSeconds = std::max(30, std::stoi(v));
            else if (arg == "--max-fh" && next(v)) o.maxForecastHour = std::clamp(std::stoi(v), 0, 48);
            else if (arg == "--keep-runs" && next(v)) o.keepRuns = std::clamp(std::stoi(v), 1, 48);
            else if (arg == "--grid-step" && next(v)) o.gridStepDeg = std::clamp(std::stod(v), 0.01, 0.5);
            else if (arg == "--gfs-max-fh" && next(v)) o.gfsMaxForecastHour = std::clamp(std::stoi(v), 0, 384);
            else if (arg == "--gfs-step" && next(v)) o.gfsStep = std::stoi(v) == 3 ? 3 : 6;
            else if (arg == "--list-models") { printModels(); return false; }
            else if (arg == "--models" && next(v)) {
                if (!parseModelList(v, o.models)) return false;
            }
            else if (arg == "--parallel" && next(v)) o.parallelHours = std::clamp(std::stoi(v), 1, 16);
            else if (arg == "--limit-fh" && next(v)) o.limitForecastHour = std::max(0, std::stoi(v));
            else if (arg == "--products" && next(v)) {
                std::stringstream ss(v);
                for (std::string pr; std::getline(ss, pr, ',');)
                    if (!pr.empty()) o.products.insert(pr);
            }
            else if (arg == "--threads" && next(v)) o.downloadThreads = std::clamp(std::stoi(v), 1, 32);
            else {
                logError("Unknown or incomplete option: " + arg);
                printUsage(argv[0]);
                return false;
            }
        } catch (const std::exception&) {
            logError("Bad value for " + arg);
            return false;
        }
    }
    if (const char* env = std::getenv("SC_MODELS_NOMADS_ONLY"); env && *env && std::strcmp(env, "0") != 0)
        o.nomadsOnly = true;
    if (const char* env = std::getenv("SC_MODELS_LIST"); env && *env)
        if (!parseModelList(env, o.models)) return false;
    if (o.models.empty()) o.models = coreModels();
    return true;
}

// ------------------------------------------------------------- downloading

std::shared_ptr<Aws::S3::S3Client> g_s3;

size_t curlWrite(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

// GET (optionally a byte range "a-b"). Returns the HTTP status (0 on a
// transport error); `out` holds the body.
long httpGet(const std::string& url, const std::string& range, std::string& out) {
    CURL* curl = curl_easy_init();
    if (!curl) return 0;
    out.clear();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "stratoform-models");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
    if (!range.empty()) curl_easy_setopt(curl, CURLOPT_RANGE, range.c_str());
    long status = 0;
    if (curl_easy_perform(curl) == CURLE_OK)
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    return status;
}

// Whether a file exists, without fetching it.
bool httpExists(const std::string& url) {
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "stratoform-models");
    curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    long status = 0;
    if (curl_easy_perform(curl) == CURLE_OK)
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    return status == 200;
}

// Where one forecast hour's file lives: the AWS bucket or a web server.
struct Source {
    bool s3 = true;
    std::string key;   // bucket key, or the URL
    std::string bucket;
};

// Whole object (the .idx) or a byte range [first, last] (last < 0 = to end).
// `notFound`, when given, tells a file that is not there from a failed download.
bool fetch(const Source& src, long long first, long long last, std::string& out, bool* notFound = nullptr) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt) std::this_thread::sleep_for(std::chrono::seconds(1 + attempt));
        if (src.s3) {
            sci::aws::GetOptions opts;
            if (first >= 0) opts.range = std::make_pair(static_cast<std::uint64_t>(first),
                                                        static_cast<std::uint64_t>(last));
            std::string error;
            if (sci::aws::get_object(*g_s3, src.bucket, src.key, out, &error, opts))
                return true;
        } else {
            std::string range;
            if (first >= 0) range = std::to_string(first) + "-" + (last >= 0 ? std::to_string(last) : "");
            const long status = httpGet(src.key, range, out);
            if (status == 200 || status == 206) return true;
            if (status == 404) {
                if (notFound) *notFound = true;
                return false;
            }
        }
    }
    return false;
}

// Size of a bucket object, needed when the last wanted message is the last
// one in the file (S3 ranges must be closed).
long long objectSize(const Source& src) {
    if (!src.s3) return -1;
    sci::aws::ListOptions lo;
    lo.max_pages = 1;
    const auto listing = sci::aws::list_objects(*g_s3, src.bucket, src.key, lo);
    if (!listing.ok) return -1;
    for (const auto& obj : listing.objects)
        if (obj.key == src.key) return obj.size;
    return -1;
}

// ------------------------------------------------------------------ GRIB

enum class GridKind { Lambert, LatLon, PolarStereographic, Mercator, RotatedLatLon };

// The source grid. Angles in degrees, dx and dy in metres.
struct SourceGrid {
    GridKind kind = GridKind::Lambert;
    bool latlon = false;   // kind is LatLon
    long nx = 0, ny = 0;
    double lat1 = 0, lon1 = 0;
    // Lambert; polar stereographic (lov, lad); Mercator (lad)
    double lad = 0;
    double lov = 0, latin1 = 0, latin2 = 0, dx = 0, dy = 0;
    double radius = 6371229.0;
    // lat/lon: increments in degrees (j runs south when jScansPositively = 0)
    double di = 0, dj = 0;
    // Rotated lat/lon: the southern pole and the rotation about it
    double poleLat = 0, poleLon = 0, angle = 0;
    long scanning = 64;    // 0: rows run north to south, 64: south to north
    bool operator==(const SourceGrid& o) const {
        return kind == o.kind && lad == o.lad && poleLat == o.poleLat && poleLon == o.poleLon &&
               angle == o.angle && nx == o.nx && ny == o.ny && lat1 == o.lat1 && lon1 == o.lon1 &&
               lov == o.lov && latin1 == o.latin1 && latin2 == o.latin2 && dx == o.dx && dy == o.dy &&
               di == o.di && dj == o.dj && scanning == o.scanning;
    }
};

struct Message {
    SourceGrid grid;
    // NaN where missing. float: a decoded HRRR field is 1.9 M points, and an
    // hour needs a few hundred of them (#29); the output is 8/16-bit anyway.
    std::vector<float> values;
    // U/V along the grid axes rather than east/north (HRRR, RRFS).
    bool uvGridRelative = false;
};

bool decodeMessage(const std::string& bytes, Message& out) {
    codes_handle* h = codes_handle_new_from_message(nullptr, bytes.data(), bytes.size());
    if (!h) return false;
    bool ok = true;
    auto getl = [&](const char* k, long& v) { if (codes_get_long(h, k, &v)) ok = false; };
    auto getd = [&](const char* k, double& v) { if (codes_get_double(h, k, &v)) ok = false; };
    char gridType[64] = {0};
    size_t len = sizeof gridType;
    codes_get_string(h, "gridType", gridType, &len);
    getl("scanningMode", out.grid.scanning);
    const bool alternate = out.grid.scanning & sci::models::kAlternateRows;
    out.grid.scanning &= ~sci::models::kAlternateRows;
    auto readUv = [&]() {
        // Flag table 3.3, bit 5. The flags themselves: ecCodes names the bit
        // (uvRelativeToGrid) for Lambert grids but not for polar ones.
        long flags = 0;
        if (codes_get_long(h, "resolutionAndComponentFlags", &flags) == 0) out.uvGridRelative = flags & 8;
    };
    auto readRadius = [&]() {
        double radius = 0;
        if (codes_get_double(h, "radius", &radius) == 0 && radius > 6.0e6) out.grid.radius = radius;
    };
    // Rows north to south or south to north; columns always run east.
    ok = ok && (out.grid.scanning == 64 || out.grid.scanning == 0);
    if (std::strcmp(gridType, "lambert") == 0) {
        getl("Nx", out.grid.nx);
        getl("Ny", out.grid.ny);
        getd("latitudeOfFirstGridPointInDegrees", out.grid.lat1);
        getd("longitudeOfFirstGridPointInDegrees", out.grid.lon1);
        getd("LoVInDegrees", out.grid.lov);
        getd("Latin1InDegrees", out.grid.latin1);
        getd("Latin2InDegrees", out.grid.latin2);
        getd("DxInMetres", out.grid.dx);
        getd("DyInMetres", out.grid.dy);
        readRadius();
        readUv();
    } else if (std::strcmp(gridType, "polar_stereographic") == 0) {
        out.grid.kind = GridKind::PolarStereographic;
        getl("Nx", out.grid.nx);
        getl("Ny", out.grid.ny);
        getd("latitudeOfFirstGridPointInDegrees", out.grid.lat1);
        getd("longitudeOfFirstGridPointInDegrees", out.grid.lon1);
        getd("orientationOfTheGridInDegrees", out.grid.lov);
        getd("LaDInDegrees", out.grid.lad);
        getd("DxInMetres", out.grid.dx);
        getd("DyInMetres", out.grid.dy);
        long south = 0;
        codes_get_long(h, "projectionCentreFlag", &south);
        ok = ok && !(south & 128);
        readRadius();
        readUv();
    } else if (std::strcmp(gridType, "mercator") == 0) {
        out.grid.kind = GridKind::Mercator;
        getl("Ni", out.grid.nx);
        getl("Nj", out.grid.ny);
        getd("latitudeOfFirstGridPointInDegrees", out.grid.lat1);
        getd("longitudeOfFirstGridPointInDegrees", out.grid.lon1);
        getd("LaDInDegrees", out.grid.lad);
        getd("DiInMetres", out.grid.dx);
        getd("DjInMetres", out.grid.dy);
        readRadius();
    } else if (std::strcmp(gridType, "rotated_ll") == 0) {
        out.grid.kind = GridKind::RotatedLatLon;
        getl("Ni", out.grid.nx);
        getl("Nj", out.grid.ny);
        getd("latitudeOfFirstGridPointInDegrees", out.grid.lat1);
        getd("longitudeOfFirstGridPointInDegrees", out.grid.lon1);
        getd("iDirectionIncrementInDegrees", out.grid.di);
        getd("jDirectionIncrementInDegrees", out.grid.dj);
        getd("latitudeOfSouthernPoleInDegrees", out.grid.poleLat);
        getd("longitudeOfSouthernPoleInDegrees", out.grid.poleLon);
        getd("angleOfRotationInDegrees", out.grid.angle);
        ok = ok && out.grid.di > 0 && out.grid.dj > 0;
    } else if (std::strcmp(gridType, "regular_ll") == 0) {
        out.grid.kind = GridKind::LatLon;
        out.grid.latlon = true;
        getl("Ni", out.grid.nx);
        getl("Nj", out.grid.ny);
        getd("latitudeOfFirstGridPointInDegrees", out.grid.lat1);
        getd("longitudeOfFirstGridPointInDegrees", out.grid.lon1);
        getd("iDirectionIncrementInDegrees", out.grid.di);
        getd("jDirectionIncrementInDegrees", out.grid.dj);
        ok = ok && out.grid.di > 0 && out.grid.dj > 0;
    } else {
        ok = false;
    }
    size_t n = 0;
    if (ok && codes_get_size(h, "values", &n) == 0 &&
        n == static_cast<size_t>(out.grid.nx * out.grid.ny)) {
        out.values.resize(n);
        bool decoded = false;
#if defined(ECCODES_VERSION) && ECCODES_VERSION >= 23000
        decoded = codes_get_float_array(h, "values", out.values.data(), &n) == 0;
#endif
        // JPEG 2000 packing (the RAP, Environment Canada) has no single-precision
        // decoder in ecCodes, and older versions have none at all.
        if (!decoded) {
            n = out.values.size();
            std::vector<double> tmp(n);
            if (codes_get_double_array(h, "values", tmp.data(), &n)) ok = false;
            else std::copy(tmp.begin(), tmp.end(), out.values.begin());
        }
        double missing = 9999;
        codes_get_double(h, "missingValue", &missing);
        long bitmap = 0;
        codes_get_long(h, "bitmapPresent", &bitmap);
        const float missingF = static_cast<float>(missing);
        if (bitmap)
            for (float& v : out.values) if (v == missingF) v = std::nanf("");
        if (alternate) sci::models::straightenRows(out.values, out.grid.nx, out.grid.ny);
    } else {
        ok = false;
    }
    codes_handle_delete(h);
    return ok;
}

// ------------------------------------------------------------ reprojection

// For each output cell, the source cell (bilinear: fractional i/j) or -1.
// Conic and polar grids also keep, per output cell, the sin/cos of the angle between
// the grid's +y axis and true north, to turn grid-relative winds earth-relative.
struct Mapping {
    SourceGrid grid;
    OutputGrid out;
    std::vector<float> fi, fj;
    std::vector<float> rotSin, rotCos;
};

void lambertForward(const SourceGrid& g, double latDeg, double lonDeg, double& x, double& y) {
    const double d2r = M_PI / 180.0;
    const double p1 = g.latin1 * d2r;
    const double n = sci::models::lambertConeConstant(g.latin1, g.latin2);
    const double F = std::cos(p1) * std::pow(std::tan(M_PI / 4 + p1 / 2), n) / n;
    const double rho = g.radius * F / std::pow(std::tan(M_PI / 4 + latDeg * d2r / 2), n);
    double dl = lonDeg - g.lov;
    while (dl > 180) dl -= 360;
    while (dl < -180) dl += 360;
    const double theta = n * dl * d2r;
    x = rho * std::sin(theta);
    y = -rho * std::cos(theta);
}

// Grid coordinates of a point: metres, or degrees on a rotated grid.
void gridForward(const SourceGrid& g, double lat, double lon, double& x, double& y) {
    switch (g.kind) {
    case GridKind::Lambert: lambertForward(g, lat, lon, x, y); return;
    case GridKind::PolarStereographic:
        sci::models::polarStereographicForward(lat, lon, g.lad, g.lov, g.radius, x, y);
        return;
    case GridKind::Mercator: sci::models::mercatorForward(lat, lon, g.lad, g.lon1, g.radius, x, y); return;
    case GridKind::RotatedLatLon: {
        double rlat = 0, rlon = 0;
        sci::models::rotatedForward(lat, lon, g.poleLat, g.poleLon, g.angle, rlat, rlon);
        x = sci::models::wrap180(rlon - g.lon1);
        y = rlat;
        return;
    }
    case GridKind::LatLon: x = lon; y = lat; return;
    }
}

const char* gridName(GridKind k) {
    switch (k) {
    case GridKind::Lambert: return "Lambert";
    case GridKind::PolarStereographic: return "Polar stereographic";
    case GridKind::Mercator: return "Mercator";
    case GridKind::RotatedLatLon: return "Rotated lat/lon";
    case GridKind::LatLon: break;
    }
    return "Lat/lon";
}

std::shared_ptr<const Mapping> mappingFor(const SourceGrid& g, const OutputGrid& want) {
    static std::mutex mutex;
    static std::vector<std::shared_ptr<const Mapping>> cache;  // one per model
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& c : cache)
        if (c->grid == g && c->out.step == want.step && c->out.latMax == want.latMax &&
            c->out.lonMin == want.lonMin && c->out.latMin == want.latMin && c->out.lonMax == want.lonMax)
            return c;
    auto m = std::make_shared<Mapping>();
    m->grid = g;
    m->out = want;
    const double step = want.step;
    m->out.nlat = static_cast<uint16_t>(std::lround((m->out.latMax - m->out.latMin) / step)) + 1;
    m->out.nlon = static_cast<uint16_t>(std::lround((m->out.lonMax - m->out.lonMin) / step)) + 1;
    const size_t total = static_cast<size_t>(m->out.nlat) * m->out.nlon;
    m->fi.assign(total, -1.0f);
    m->fj.assign(total, -1.0f);
    double x0 = 0, y0 = 0;
    if (g.kind == GridKind::RotatedLatLon) y0 = g.lat1;   // the first point is in rotated coordinates
    else if (!g.latlon) gridForward(g, g.lat1, sci::models::wrap180(g.lon1), x0, y0);
    const double dx = g.kind == GridKind::RotatedLatLon ? g.di : g.dx;
    const double dy = g.kind == GridKind::RotatedLatLon ? g.dj : g.dy;
    // Mercator and rotated grids: no model here has grid-relative winds on one.
    const bool rotates = g.kind == GridKind::Lambert || g.kind == GridKind::PolarStereographic;
    const double cone = g.kind == GridKind::Lambert ? sci::models::lambertConeConstant(g.latin1, g.latin2) : 1.0;
    if (rotates) {
        m->rotSin.assign(total, 0.0f);
        m->rotCos.assign(total, 1.0f);
    }
    for (uint16_t r = 0; r < m->out.nlat; ++r) {
        const double lat = m->out.latMax - r * step;
        for (uint16_t c = 0; c < m->out.nlon; ++c) {
            const double lon = m->out.lonMin + c * step;
            double i, j;
            if (g.latlon) {
                // Global grids wrap: a longitude between the last column and
                // the first lies in [nx-1, nx) (LatLonWrap.h).
                i = sci::models::latLonColumn(lon, g.lon1, g.di, g.nx);
                j = g.scanning == 64 ? (lat - g.lat1) / g.dj : (g.lat1 - lat) / g.dj;
            } else {
                double x, y;
                gridForward(g, lat, lon, x, y);
                i = (x - x0) / dx;
                // scanning 64: rows run south to north from the first point.
                j = g.scanning == 64 ? (y - y0) / dy : (y0 - y) / dy;
            }
            const double iMax = g.latlon && sci::models::wrapsGlobally(g.nx, g.di) ? g.nx : g.nx - 1;
            if (i < 0 || j < 0 || i > iMax || j > g.ny - 1) continue;
            const size_t k = static_cast<size_t>(r) * m->out.nlon + c;
            m->fi[k] = static_cast<float>(i);
            m->fj[k] = static_cast<float>(j);
            if (rotates) {
                const double a = sci::models::lambertRotationAngle(cone, lon, g.lov);
                m->rotSin[k] = static_cast<float>(std::sin(a));
                m->rotCos[k] = static_cast<float>(std::cos(a));
            }
        }
    }
    cache.push_back(m);
    logInfo(std::string(gridName(g.kind)) + " -> lat/lon mapping built: " +
            std::to_string(m->out.nlon) + "x" + std::to_string(m->out.nlat) + " @" + std::to_string(step) + " deg");
    return m;
}

double bilinear(const Message& msg, float fi, float fj) {
    const long nx = msg.grid.nx;
    // On a global lat/lon grid the column east of the last one is the first.
    const bool wrap = msg.grid.latlon && sci::models::wrapsGlobally(nx, msg.grid.di);
    const long i0 = static_cast<long>(fi), j0 = static_cast<long>(fj);
    const long i1 = sci::models::nextColumn(i0, nx, wrap), j1 = std::min(j0 + 1, msg.grid.ny - 1);
    const double a = fi - i0, b = fj - j0;
    const double v00 = msg.values[j0 * nx + i0], v10 = msg.values[j0 * nx + i1];
    const double v01 = msg.values[j1 * nx + i0], v11 = msg.values[j1 * nx + i1];
    if (std::isnan(v00) || std::isnan(v10) || std::isnan(v01) || std::isnan(v11)) {
        // Edge of the data: nearest cell.
        return msg.values[std::lround(fj) * nx + sci::models::nearestColumn(fi, nx, wrap)];
    }
    return (v00 * (1 - a) + v10 * a) * (1 - b) + (v01 * (1 - a) + v11 * a) * b;
}

double nearestValue(const Message& msg, float fi, float fj) {
    const long nx = msg.grid.nx;
    const bool wrap = msg.grid.latlon && sci::models::wrapsGlobally(nx, msg.grid.di);
    return msg.values[std::lround(fj) * nx + sci::models::nearestColumn(fi, nx, wrap)];
}

// ------------------------------------------------------------------ index

bool openIndexDb(const fs::path& dataDir, sqlite3*& db) {
    const std::string path = (dataDir / "index.db").string();
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) {
        logError("Failed to open index DB " + path);
        sqlite3_close(db);
        db = nullptr;
        return false;
    }
    sqlite3_busy_timeout(db, 5000);
    sqlite3_exec(db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA synchronous=NORMAL;", nullptr, nullptr, nullptr);
    const char* create =
        "CREATE TABLE IF NOT EXISTS frames ("
        "station TEXT, product_code INTEGER, product_name TEXT, "
        "timestamp TEXT, filename TEXT, "
        "PRIMARY KEY (station, product_name, timestamp, filename));";
    if (sqlite3_exec(db, create, nullptr, nullptr, nullptr) != SQLITE_OK) {
        logError("Failed to create frames table");
        return false;
    }
    sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_station_product ON frames(station, product_name);",
                 nullptr, nullptr, nullptr);
    sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_timestamp ON frames(timestamp);",
                 nullptr, nullptr, nullptr);
    return true;
}

// Products already written for one run hour.
std::set<std::string> indexedProducts(sqlite3* db, const char* station, const std::string& run,
                                      const std::string& file) {
    std::set<std::string> out;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db,
            "SELECT product_name FROM frames WHERE station = ? AND timestamp = ? AND filename = ?;",
            -1, &stmt, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_text(stmt, 1, station, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, run.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, file.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        if (auto* t = sqlite3_column_text(stmt, 0)) out.insert(reinterpret_cast<const char*>(t));
    sqlite3_finalize(stmt);
    return out;
}

bool insertRow(sqlite3* db, const char* station, const ProductSpec& p, const std::string& run,
               const std::string& file) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO frames (station, product_code, product_name, timestamp, filename) "
            "VALUES (?, ?, ?, ?, ?);", -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, station, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, p.code);
    sqlite3_bind_text(stmt, 3, p.id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, run.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, file.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

std::string stamp(const std::tm& t);

// A run is complete once it has a frame for every output hour.
// Products a model's files turned out not to hold at an hour (the NBM stops
// hourly amounts at 48 h, the snow percentiles at 54): looked for once per run
// rather than on every pass. Forgotten with the run, or on a restart.
class AbsentProducts {
public:
    void add(const std::string& run, int fh, const char* product) {
        std::lock_guard<std::mutex> lock(mutex_);
        runs_[run].insert(key(fh, product));
    }
    bool has(const std::string& run, int fh, const char* product) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = runs_.find(run);
        return it != runs_.end() && it->second.count(key(fh, product));
    }
    void forget(const std::string& run) {
        std::lock_guard<std::mutex> lock(mutex_);
        runs_.erase(run);
    }
private:
    static std::string key(int fh, const char* product) { return std::to_string(fh) + "|" + product; }
    std::mutex mutex_;
    std::map<std::string, std::set<std::string>> runs_;   // "STATION/run" -> "fh|product"
};
AbsentProducts g_absent;

// The last forecast hour wanted of a run.
int lastHourOf(const ModelDef& m, const Options& o, const std::tm& cycle) {
    const int last = m.lastHour(o, cycle);
    return o.limitForecastHour > 0 ? std::min(last, o.limitForecastHour) : last;
}

int expectedHours(const ModelDef& m, const Options& o, int lastFh) {
    int n = 0;
    for (int fh = m.firstHour; fh <= lastFh; fh += m.hourStep(o, fh)) ++n;
    return n;
}

bool runComplete(const ModelDef& m, const Options& o, sqlite3* db, const std::string& run, int lastFh) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(DISTINCT filename) FROM frames WHERE station = ? AND timestamp = ?;",
                           -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, m.station, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, run.c_str(), -1, SQLITE_TRANSIENT);
    int hours = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) hours = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return hours >= expectedHours(m, o, lastFh);
}

std::tm parseStamp(const std::string& run) {
    std::tm t{};
    t.tm_year = std::atoi(run.substr(0, 4).c_str()) - 1900;
    t.tm_mon = std::atoi(run.substr(4, 2).c_str()) - 1;
    t.tm_mday = std::atoi(run.substr(6, 2).c_str());
    t.tm_hour = std::atoi(run.substr(9, 2).c_str());
    return t;
}

// Runs kept: the newest `keepRuns` (newest first in `runs`), and until the
// newest of them is complete the one before it too. HRRR also keeps its
// newest 00/06/12/18z run and, until that one has every hour, the one
// before it.
std::set<std::string> keptRuns(const ModelDef& m, const Options& o, sqlite3* db,
                               const std::vector<std::string>& runs) {
    const int keep = m.station == std::string("HRRR") ? o.keepRuns : m.keepRuns;
    std::set<std::string> kept(runs.begin(), runs.begin() + std::min(runs.size(), static_cast<size_t>(keep)));
    if (m.station != std::string("HRRR")) {
        // GFS/GEFS/RRFS: a newer run still coming in does not push out the last full one.
        for (const std::string& r : runs) {
            kept.insert(r);
            if (runComplete(m, o, db, r, lastHourOf(m, o, parseStamp(r)))) break;
        }
        return kept;
    }
    if (o.maxForecastHour <= 18) return kept;
    for (const std::string& r : runs) {   // newest first
        const int hour = std::atoi(r.substr(9, 2).c_str());
        if (hour % 6 != 0) continue;
        kept.insert(r);
        if (runComplete(m, o, db, r, lastHourOf(m, o, parseStamp(r)))) break;
    }
    return kept;
}

void pruneRuns(const ModelDef& m, const Options& o, sqlite3* db) {
    std::vector<std::string> runs;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db,
            "SELECT DISTINCT timestamp FROM frames WHERE station = ? ORDER BY timestamp DESC;",
            -1, &stmt, nullptr) != SQLITE_OK) return;
    sqlite3_bind_text(stmt, 1, m.station, -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        if (auto* t = sqlite3_column_text(stmt, 0)) runs.emplace_back(reinterpret_cast<const char*>(t));
    sqlite3_finalize(stmt);
    const std::set<std::string> kept = keptRuns(m, o, db, runs);
    for (const std::string& run : runs) {
        if (kept.count(run)) continue;
        for (const auto& p : *m.products) {
            std::error_code ec;
            fs::remove_all(o.dataDir / m.station / p.id / run, ec);
        }
        sqlite3_stmt* del = nullptr;
        if (sqlite3_prepare_v2(db, "DELETE FROM frames WHERE station = ? AND timestamp = ?;",
                               -1, &del, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(del, 1, m.station, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(del, 2, run.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(del);
            sqlite3_finalize(del);
        }
        g_absent.forget(std::string(m.station) + "/" + run);
        logInfo(std::string(m.station) + " run " + run + " removed");
    }

    // On disk, only the kept runs may stay: run directories the index does
    // not list (crash leftovers, products no longer written) and stray
    // ".tmp" files from interrupted writes go too.
    std::error_code ec;
    size_t swept = 0;
    for (const auto& prod : fs::directory_iterator(o.dataDir / m.station, ec)) {
        std::error_code ec2;
        if (!prod.is_directory(ec2) || prod.is_symlink(ec2)) continue;
        std::vector<fs::path> doomed;
        for (const auto& run : fs::directory_iterator(prod.path(), ec2)) {
            const std::string name = run.path().filename().string();
            std::error_code ec3;
            if (run.is_directory(ec3) && sci::core::is_frame_stamp(name) && !kept.count(name)) {
                doomed.push_back(run.path());
            } else if (run.is_directory(ec3)) {
                for (const auto& f : fs::directory_iterator(run.path(), ec3)) {
                    std::error_code ec4;
                    if (f.path().extension() == ".tmp" &&
                        fs::last_write_time(f.path(), ec4) < fs::file_time_type::clock::now() - std::chrono::hours(1))
                        doomed.push_back(f.path());
                }
            }
        }
        for (const fs::path& d : doomed) {
            fs::remove_all(d, ec2);
            ++swept;
        }
        if (fs::is_empty(prod.path(), ec2)) fs::remove(prod.path(), ec2);
    }
    if (swept > 0) logInfo(std::string(m.station) + ": removed " + std::to_string(swept) +
                           " unindexed run dir(s) / temp file(s)");
}

// -------------------------------------------------------------- one hour

std::string stamp(const std::tm& t) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04d%02d%02d_%02d%02d%02d", t.tm_year + 1900, t.tm_mon + 1,
                  t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
    return buf;
}

std::tm addHours(const std::tm& t, int hours) {
    std::tm copy = t;
    std::time_t s = timegm(&copy) + static_cast<std::time_t>(hours) * 3600;
    std::tm out{};
    gmtime_r(&s, &out);
    return out;
}

std::string fieldKey(const Field& f) {
    return std::string(f.var) + "|" + f.level + "|" + (f.when ? f.when : "") + "|" + std::to_string(f.src) + "|" +
           (f.qual ? f.qual : "*") + "|" + std::to_string(f.period) + "|" + std::to_string(f.back);
}

int periodOf(const ModelDef& m, const Field& f) { return f.period > 0 ? f.period : m.accStep; }

// How many forecast hours are worked on at once, over all models: an hour
// holds up to a few hundred MB of decoded fields and some download threads.
// When hours wait, the model with the lowest priority number goes first.
class HourGate {
public:
    void setSlots(int n) { free_ = n; }
    void enter(int priority) {
        std::unique_lock<std::mutex> lock(mutex_);
        ++waiting_[priority];
        cv_.wait(lock, [&] { return free_ > 0 && waiting_.begin()->first == priority; });
        if (--waiting_[priority] == 0) waiting_.erase(priority);
        --free_;
        cv_.notify_all();
    }
    void leave() {
        { std::lock_guard<std::mutex> lock(mutex_); ++free_; }
        cv_.notify_all();
    }
private:
    std::mutex mutex_;
    std::condition_variable cv_;
    int free_ = 4;
    std::map<int, int> waiting_;   // priority -> hours waiting
};
HourGate g_gate;
struct GateSlot {
    explicit GateSlot(int priority) { g_gate.enter(priority); }
    ~GateSlot() { g_gate.leave(); }
    GateSlot(const GateSlot&) = delete;
    GateSlot& operator=(const GateSlot&) = delete;
};

enum class HourResult { Written, NotOut, Failed };

// Whether a product can exist at forecast hour `fh`. Accumulated, max/min and
// average fields have no F00, and those over a fixed period (a field's own, or
// the model's accStep: 6 h for GFS and GEFS) exist only on multiples of it: at
// GFS F009 the APCP bucket is "6-9 hour acc" and TMAX is "6-9 hour max fcst",
// 3-hour values under 6-hour product names. A field with a validHour covers
// the period ending at that UTC hour instead (the NBM's daily high and low).
bool availableAt(const ModelDef& m, const ProductSpec& p, const std::tm& cycle, int fh) {
    if (fh == 0) return hasF00(p);
    for (const auto& f : p.fields) {
        if (!f.when || (std::strcmp(f.when, "accrun") == 0 && f.period == 0)) continue;
        const int period = periodOf(m, f);
        if (f.validHour >= 0) {
            if (fh < period || (cycle.tm_hour + fh) % 24 != f.validHour) return false;
        } else if (!periodFieldAt(fh, period)) {
            return false;
        }
    }
    return true;
}

HourResult processHour(const ModelDef& m, const Options& o, sqlite3* db, const std::tm& cycle, int fh) {
    const std::string run = stamp(cycle);
    char fileName[16];
    std::snprintf(fileName, sizeof fileName, "f%0*d.RDA", m.fileDigits, fh);
    const std::string runKey = std::string(m.station) + "/" + run;
    const std::set<std::string> have = indexedProducts(db, m.station, run, fileName);
    std::vector<const ProductSpec*> wanted;
    for (const auto& p : *m.products)
        if (!have.count(p.id) && availableAt(m, p, cycle, fh) && !g_absent.has(runKey, fh, p.id) && (o.products.empty() || o.products.count(p.id)))
            wanted.push_back(&p);
    if (wanted.empty()) return HourResult::Written;

    const auto t0 = std::chrono::steady_clock::now();
    // The inventory: the S3 bucket or the mirrors first, NOMADS when they lack the hour.
    auto openSource = [&](const std::string& name, Source& outSrc, std::string& outIdx) -> bool {
        auto tryS3 = [&](const std::string& key) -> bool {
            outSrc = {true, key, m.bucket};
            Source idx{true, key + ".idx", m.bucket};
            return fetch(idx, -1, -1, outIdx);
        };
        auto tryNomads = [&](const std::string& urlName) -> bool {
            outSrc = {false, std::string(m.nomadsBase) + urlName, ""};
            Source idx{false, outSrc.key + ".idx", ""};
            return fetch(idx, -1, -1, outIdx);
        };
        for (const char* mirror : m.mirrors) {
            outSrc = {false, mirror + name, ""};
            Source idx{false, outSrc.key + ".idx", ""};
            if (m.ecmwfIndex) idx.key.replace(idx.key.size() - std::strlen(".grib2.idx"), std::string::npos, ".index");
            if (fetch(idx, -1, -1, outIdx)) return true;
        }
        auto variants = [&](const std::string& n) {
            std::vector<std::string> v;
            auto add = [&](const std::string& s) { if (std::find(v.begin(), v.end(), s) == v.end()) v.push_back(s); };
            add(n);

            // RRFS has had several AWS/NOMADS path/name layouts. Try the known ones.
            // Current prototype (registry): rrfs_a/rrfs.YYYYMMDD/HH/rrfs.tHHz.prslev.3km.fFFF.conus.grib2
            // Older prototype (Herbie):     rrfs_a/rrfs_a.YYYYMMDD/HH/control/rrfs.tHHz.prslev.fFFF.conus.grib2
            // NOMADS/operational-style:     rrfs.YYYYMMDD/HH/rrfs.tHHz.prslev.3km.fFFF.conus.grib2
            if (m.station == std::string("RRFS") && n.rfind("rrfs.", 0) == 0) {
                add("rrfs_a/" + n); // rrfs_a/rrfs.YYYYMMDD/...
                // older: rrfs_a/rrfs_a.YYYYMMDD/.../control/...
                // turn "rrfs.YYYYMMDD/HH/rrfs.tHHz...." into rrfs_a/rrfs_a.YYYYMMDD/HH/control/...
                // find the forecast filename (last path component)
                const auto slash = n.rfind('/');
                if (slash != std::string::npos) {
                    const std::string dir = n.substr(0, slash);      // rrfs.YYYYMMDD/HH
                    const std::string file = n.substr(slash + 1);    // rrfs.tHHz.prslev.3km.fFFF.conus.grib2
                    // insert rrfs_a/ prefix and duplicate dir name as rrfs_a.YYYYMMDD
                    // dir is "rrfs.YYYYMMDD/HH" -> want "rrfs_a/rrfs_a.YYYYMMDD/HH/control"
                    std::string dir2 = dir;
                    if (dir2.rfind("rrfs.", 0) == 0) dir2 = "rrfs_a/rrfs_a." + dir2.substr(5);
                    else dir2 = "rrfs_a/" + dir2;
                    add(dir2 + "/control/" + file);
                    // older naming sometimes omits ".3km"
                    std::string fileNo3 = file;
                    auto p3 = fileNo3.find(".3km.");
                    if (p3 != std::string::npos) { fileNo3.erase(p3, 4); add(dir2 + "/control/" + fileNo3); }
                    // also try non-control rrfs_a/rrfs_a layout
                    add(dir2 + "/" + file);
                    if (p3 != std::string::npos) add(dir2 + "/" + fileNo3);
                }
            }
            if (n.rfind("rrfs_a/", 0) == 0) add(n.substr(7));

            if (m.station != std::string("RRFS")) return v;

            // Domain / resolution variants (conus <-> na, .3km naming)
            std::vector<std::string> v2 = v;
            for (const auto& x : v) {
                auto pos = x.find(".conus.grib2");
                if (pos != std::string::npos) { std::string y = x; y.replace(pos, 12, ".na.grib2"); v2.push_back(y); }
                pos = x.find(".na.grib2");
                if (pos != std::string::npos) { std::string y = x; y.replace(pos, 9, ".conus.grib2"); v2.push_back(y); }
                pos = x.find(".3km.");
                if (pos != std::string::npos) { std::string y = x; y.erase(pos, 4); v2.push_back(y); }
            }
            // dedupe preserving order
            std::vector<std::string> out;
            for (const auto& x : v2) if (std::find(out.begin(), out.end(), x) == out.end()) out.push_back(x);
            return out;
        };

        const auto names = variants(name);
        if (!o.nomadsOnly && g_s3 && m.bucket) {
            for (const auto& n : names) if (tryS3(n)) return true;
        }
        if (m.nomadsBase)
            for (const auto& n : names) if (tryNomads(n)) return true;
        return false;
    };

    // Which fields. An earlier hour's running total is not needed at the hour
    // it would be zero (Combine::Delta).
    std::map<std::string, Field> needed;
    for (const auto* p : wanted)
        for (const auto& f : p->fields)
            if (f.back == 0 || f.back != fh) needed.emplace(fieldKey(f), f);

    Source src;
    std::string idxText;
    // One file per field: the hour is out when the table's first field is.
    const std::string name = m.fieldUrl ? m.fieldUrl(cycle, fh, m.products->front().fields.front().var)
                                        : m.fileName(cycle, fh);
    const bool found = m.fieldUrl ? httpExists(name) : openSource(name, src, idxText);
    if (!found) {
        // Log once per run's first missing hour to aid diagnosis (path/bucket mismatch).
        static std::mutex missMu;
        static std::set<std::string> logged;
        const std::string missKey = std::string(m.station) + ":" + run;
        std::lock_guard<std::mutex> lk(missMu);
        if (logged.insert(missKey).second)
            logInfo(std::string(m.station) + " " + run + " f" + std::to_string(fh) + ": index not found (tried " + name + ")");
        return HourResult::NotOut;
    }

    const GateSlot slot(m.priority);

    // Which messages, and their byte ranges.
    auto whenMatches = [&](const Field& f, const std::string& when) {
        if (!f.when)
            return when.find("acc") == std::string::npos && when.find("max") == std::string::npos &&
                   when.find("min") == std::string::npos && when.find("ave") == std::string::npos;
        const int at = fh - f.back, period = periodOf(m, f);
        const std::string end = "-" + std::to_string(at) + " hour acc";
        if (std::strcmp(f.when, "acc1") == 0)
            return when.rfind(std::to_string(std::max(at - period, 0)) + end, 0) == 0;
        if (std::strcmp(f.when, "accrun") == 0)
            // The GFS names whole days: "0-5 day acc" is 0-120 h.
            return when.rfind("0" + end, 0) == 0 ||
                   (at % 24 == 0 && when.rfind("0-" + std::to_string(at / 24) + " day acc", 0) == 0);
        // max / min / ave: exactly the period ending at fh (IdxPeriod.h).
        return matchesPeriod(when, at, period, f.when);
    };

    struct Job { std::string key; IdxLine line; Source src; };
    std::vector<Job> jobs;
    auto collectJobs = [&](const std::vector<IdxLine>& inventory, const Source& jobSrc, std::set<std::string>& remaining,
                           int wantSrc, int back = 0) {
        std::vector<std::string> resolved;
        for (const auto& key : remaining) {
            const Field& f = needed.at(key);
            if (f.src != wantSrc || f.back != back) continue;
            for (const IdxLine& l : inventory) {
                if (l.var == f.var && l.level == f.level && whenMatches(f, l.when) &&
                    matchesQualifier(l.qual, f.qual)) {
                    jobs.push_back({key, l, jobSrc});
                    resolved.push_back(key);
                    break;
                }
            }
        }
        for (const auto& k : resolved) remaining.erase(k);
    };

    std::set<std::string> remaining;
    for (const auto& kv : needed) remaining.insert(kv.first);

    auto parse = [&](const std::string& text) { return m.ecmwfIndex ? parseEcmwfIndex(text) : parseIdx(text); };
    // Whether every inventory was read from the publisher's own store: what it
    // does not list then does not exist. (NOMADS serves files still arriving.)
    bool inventoryComplete = !m.fieldUrl;
    auto trusted = [&](const Source& from) { return from.s3 || !m.mirrors.empty(); };
    if (m.fieldUrl) {
        for (const auto& kv : needed) jobs.push_back({kv.first, IdxLine{-1}, {false, m.fieldUrl(cycle, fh, kv.second.var), ""}});
        remaining.clear();
    } else {
        collectJobs(parse(idxText), src, remaining, 0);
        inventoryComplete = trusted(src);
    }

    // Further GRIBs for unresolved fields: the secondary file (e.g. HRRR
    // wrfprsf pressure levels), then the ensemble spread files.
    auto anyLeft = [&](int s) {
        for (const auto& k : remaining) if (needed.at(k).src == s && needed.at(k).back == 0) return true;
        return false;
    };
    auto tryFile = [&](std::string (*fn)(const std::tm&, int), int s) {
        if (!fn || !anyLeft(s)) return;
        Source more;
        std::string moreIdx;
        if (openSource(fn(cycle, fh), more, moreIdx)) {
            collectJobs(parse(moreIdx), more, remaining, s);
            inventoryComplete = inventoryComplete && trusted(more);
        } else {
            inventoryComplete = false;
        }
    };
    tryFile(m.fileName2, 0);
    tryFile(m.spreadFile, 1);
    tryFile(m.spreadFile2, 1);
    // Earlier hours' running totals.
    std::set<int> backs;
    for (const auto& k : remaining) if (needed.at(k).back > 0) backs.insert(needed.at(k).back);
    for (int back : backs) {
        Source more;
        std::string moreIdx;
        if (openSource(m.fileName(cycle, fh - back), more, moreIdx)) collectJobs(parse(moreIdx), more, remaining, 0, back);
        else inventoryComplete = false;
    }

    // Products the files do not hold at this hour.
    if (inventoryComplete && !remaining.empty()) {
        wanted.erase(std::remove_if(wanted.begin(), wanted.end(), [&](const ProductSpec* p) {
            for (const auto& f : p->fields)
                if (remaining.count(fieldKey(f))) { g_absent.add(runKey, fh, p->id); return true; }
            return false;
        }), wanted.end());
        if (wanted.empty()) return HourResult::Written;
    }

    // Fill end offsets per source.
    std::map<std::string, long long> sizes;
    for (auto& j : jobs) {
        if (j.line.end >= 0) continue;
        const std::string sk = (j.src.s3 ? "s3:" : "http:") + j.src.key;
        auto it = sizes.find(sk);
        if (it == sizes.end()) it = sizes.emplace(sk, objectSize(j.src)).first;
        if (it->second > 0) j.line.end = it->second - 1;
    }

    // Download in parallel; keep the compressed messages (a few hundred KB
    // to a few MB each) and decode them batch by batch below, so an hour does
    // not hold every decoded field at once (#29).
    std::map<std::string, std::string> raw;
    std::mutex fieldsMutex;
    std::atomic<size_t> nextJob{0};
    std::atomic<bool> failed{false};
    std::set<std::string> notFound;   // one-file-per-field models: files that are not there
    std::vector<std::thread> workers;
    const int downloads = m.maxThreads > 0 ? std::min(m.maxThreads, o.downloadThreads) : o.downloadThreads;
    for (int t = 0; t < downloads; ++t) {
        workers.emplace_back([&]() {
            for (size_t k; (k = nextJob++) < jobs.size();) {
                std::string bytes;
                bool missing = false;
                if (!fetch(jobs[k].src, jobs[k].line.start, jobs[k].line.end, bytes, &missing)) {
                    if (missing && m.fieldUrl) {
                        std::lock_guard<std::mutex> lock(fieldsMutex);
                        notFound.insert(jobs[k].key);
                        continue;
                    }
                    // A missing secondary field is non-fatal if other products can still be built.
                    failed = true;
                    continue;
                }
                if (jobs[k].line.field > 0) bytes = sci::models::gribField(bytes, jobs[k].line.field);
                std::lock_guard<std::mutex> lock(fieldsMutex);
                raw.emplace(jobs[k].key, std::move(bytes));
            }
        });
    }
    for (auto& w : workers) w.join();
    workers.clear();
    if (!notFound.empty()) {
        // Files of a recent run may still arrive; those of an older one will not.
        std::tm start = cycle;
        const bool settled = std::difftime(std::time(nullptr), timegm(&start)) > 12 * 3600;
        wanted.erase(std::remove_if(wanted.begin(), wanted.end(), [&](const ProductSpec* p) {
            for (const auto& f : p->fields)
                if (notFound.count(fieldKey(f))) {
                    if (settled) g_absent.add(runKey, fh, p->id);
                    return true;
                }
            return false;
        }), wanted.end());
        if (wanted.empty()) return HourResult::Written;
    }
    // Non-fatal: keep any fields we did fetch; products missing inputs are skipped below.
    if (failed && raw.empty()) {
        logError(std::string(m.station) + " " + name + ": download failed");
        return HourResult::Failed;
    }
    if (raw.empty()) {
        logError(std::string(m.station) + " " + name + ": index found but no matching fields decoded (check product names/levels)");
        return HourResult::Failed;
    }

    // Decoded fields, each freed after the last product that uses it.
    std::map<std::string, Message> fields;
    std::map<std::string, int> uses;
    for (const ProductSpec* p : wanted)
        for (const auto& f : p->fields) ++uses[fieldKey(f)];
    // Decodes, in parallel, the fields of wanted[from, to) not decoded yet.
    auto decodeFor = [&](size_t from, size_t to) {
        std::vector<std::string> keys;
        for (size_t i = from; i < to; ++i)
            for (const auto& f : wanted[i]->fields) {
                const std::string key = fieldKey(f);
                if (raw.count(key) && !fields.count(key) &&
                    std::find(keys.begin(), keys.end(), key) == keys.end())
                    keys.push_back(key);
            }
        std::vector<Message> decoded(keys.size());
        std::vector<char> ok(keys.size(), 0);
        std::atomic<size_t> next{0};
        const int nThreads = std::max(1, std::min<int>(o.downloadThreads, static_cast<int>(keys.size())));
        for (int t = 0; t < nThreads; ++t) {
            workers.emplace_back([&]() {
                for (size_t k; (k = next++) < keys.size();)
                    ok[k] = decodeMessage(raw.at(keys[k]), decoded[k]) ? 1 : 0;
            });
        }
        for (auto& w : workers) w.join();
        workers.clear();
        for (size_t k = 0; k < keys.size(); ++k) {
            raw.erase(keys[k]);   // decoded once: the compressed bytes are done
            if (ok[k]) fields.emplace(keys[k], std::move(decoded[k]));
            else logError(std::string(m.station) + " " + name + ": could not decode " + keys[k]);
        }
    };
    auto release = [&](const ProductSpec* p) {
        for (const auto& f : p->fields) {
            const std::string key = fieldKey(f);
            if (--uses[key] <= 0) fields.erase(key);
        }
    };

    OutputGrid want = m.grid;
    if (m.station == std::string("HRRR")) want.step = o.gridStepDeg;
    const std::tm valid = addHours(cycle, fh);
    size_t written = 0;

    // Builds and writes one product; true when it was written and indexed.
    auto buildProduct = [&](const ProductSpec* p) -> bool {
        // A product's inputs share one source grid; products from different
        // files (GEFS 0.25 and 0.5 degree) are each mapped to the output grid.
        std::vector<const Message*> inputs;
        size_t wantedInputs = 0;
        for (const auto& f : p->fields) {
            if (f.back != 0 && f.back == fh) continue;   // a running total at hour 0: zero
            ++wantedInputs;
            auto it = fields.find(fieldKey(f));
            if (it == fields.end() || (!inputs.empty() && !(it->second.grid == inputs.front()->grid))) break;
            inputs.push_back(&it->second);
        }
        if (inputs.empty() || inputs.size() != wantedInputs) return false;
        const auto mapping = mappingFor(inputs.front()->grid, want);
        const double stepDeg = mapping->out.step;

        ModelFrame frame;
        frame.station_id = m.station;
        frame.product_code = p->code;
        frame.product_name = p->id;
        frame.timestamp = stamp(valid);
        frame.center_lat = static_cast<float>((mapping->out.latMax + mapping->out.latMin) / 2);
        frame.center_lon = static_cast<float>((mapping->out.lonMax + mapping->out.lonMin) / 2);
        frame.nlat = mapping->out.nlat;
        frame.nlon = mapping->out.nlon;
        frame.lat_spacing = static_cast<float>(stepDeg);
        frame.lon_spacing = static_cast<float>(stepDeg);
        frame.lat_max = static_cast<float>(mapping->out.latMax);
        frame.lat_min = static_cast<float>(mapping->out.latMax - (frame.nlat - 1) * stepDeg);
        frame.lon_min = static_cast<float>(mapping->out.lonMin);
        frame.lon_max = static_cast<float>(mapping->out.lonMin + (frame.nlon - 1) * stepDeg);
        frame.level_mb = 0.0f;
        // Use 8-bit for most products (254 usable levels is plenty for viz).
        // Keep 16-bit only where precision/range really matters.
        auto needs16 = [&](const ProductSpec& prod) -> bool {
            const std::string id = prod.id;
            if (id == "mslp" || id == "pwat" || id == "stp" || id == "ship" || id == "lftx") return true;
            // Fields whose useful values sit at the bottom of a wide range: an
            // 8-bit step (prate 0.04 in/h, smoke 5.9 ug/m3, smokecol 20 mg/m2,
            // ltng 0.2, snod 0.8 in) would store light rain and snow, light
            // smoke or a thin snowpack as the bottom level, shown as zero.
            if (id == "prate" || id == "smoke" || id == "smokecol" || id == "ltng" || id == "snod") return true;
            if (id.rfind("cape", 0) == 0 || id.rfind("cin", 0) == 0) return true; // CAPE*/CIN* / cape03
            if (id.rfind("srh", 0) == 0) return true;
            if (id.find("qpf") != std::string::npos || id == "rainrate") return true; // precip accum/rate
            if (id.find("acc") != std::string::npos) return true; // snow/sleet/frzr acc
            // Storm totals: 8 bits would step snow in 0.6" and ice in 0.02".
            if (id == "snowtot" || id == "frzrtot" || id == "frzr06" || id == "sleet06") return true;
            if (id.rfind("snow06", 0) == 0 || id.rfind("ice0", 0) == 0) return true;
            // The forecast the app states in whole degrees: 8 bits step 0.9 F.
            const bool blend = std::strncmp(m.station, "NBM", 3) == 0;
            if (id == "tmax" || id == "tmin" || (blend && (id == "t2m" || id == "snow01"))) return true;
            return false;
        };
        const bool use16 = needs16(*p);

        frame.data.assign(mapping->fi.size(), 1);
        uint32_t validCount = 0;
        double in[8] = {};
        // Wind direction needs earth-relative U/V; speed and shear only use
        // the magnitude, which the rotation does not change.
        const bool rotateWind = p->combine == Combine::Wdir && inputs.size() >= 2 &&
                                inputs[0]->uvGridRelative && inputs[1]->uvGridRelative &&
                                !mapping->rotSin.empty();
        auto earthRelative = [&](size_t k) {
            if (rotateWind) sci::models::gridToEarthWind(mapping->rotSin[k], mapping->rotCos[k], in[0], in[1]);
        };
        const double range = static_cast<double>(p->qmax - p->qmin);
        if (use16) {
            // RdaWriter widens 16-bit values <= 255 as if they were 8-bit (x257), so
            // the stored levels run 256..65535 with qmin/qmax stretched to match:
            // value = qmin + raw / 65535 * (qmax - qmin) still holds.
            const double qspan = range * 65535.0 / (65535.0 - 256.0);
            frame.qmin = static_cast<float>(p->qmin - 256.0 / 65535.0 * qspan);
            frame.qmax = static_cast<float>(frame.qmin + qspan);
            frame.storage_bits = 16;
            for (size_t k = 0; k < mapping->fi.size(); ++k) {
                if (mapping->fi[k] < 0) continue;
                bool missing = false;
                for (size_t n = 0; n < inputs.size() && n < 8; ++n) {
                    in[n] = p->nearest ? nearestValue(*inputs[n], mapping->fi[k], mapping->fj[k])
                                       : bilinear(*inputs[n], mapping->fi[k], mapping->fj[k]);
                    if (std::isnan(in[n])) missing = true;
                }
                if (missing) continue;
                earthRelative(k);
                double v = combine(*p, in);
                if (std::isnan(v)) continue;
                v = v * p->scale + p->offset;
                if (v < p->emptyBelow) continue;
                const long raw = std::clamp(256L + std::lround((v - p->qmin) / range * (65535.0 - 256.0)), 256L, 65535L);
                frame.data[k] = static_cast<uint16_t>(raw);
                ++validCount;
            }
        } else {
            // 8-bit: 2..255 = data (0/1 reserved), 254 usable levels.
            // Stretch qmin/qmax like the 16-bit path so the generic
            // value = qmin + raw/255*(qmax-qmin) decode holds.
            const double qspan = range * 255.0 / 253.0;
            frame.qmin = static_cast<float>(p->qmin - 2.0 / 255.0 * qspan);
            frame.qmax = static_cast<float>(frame.qmin + qspan);
            frame.storage_bits = 8;
            for (size_t k = 0; k < mapping->fi.size(); ++k) {
                if (mapping->fi[k] < 0) continue;
                bool missing = false;
                for (size_t n = 0; n < inputs.size() && n < 8; ++n) {
                    in[n] = p->nearest ? nearestValue(*inputs[n], mapping->fi[k], mapping->fj[k])
                                       : bilinear(*inputs[n], mapping->fi[k], mapping->fj[k]);
                    if (std::isnan(in[n])) missing = true;
                }
                if (missing) continue;
                earthRelative(k);
                double v = combine(*p, in);
                if (std::isnan(v)) continue;
                v = v * p->scale + p->offset;
                if (v < p->emptyBelow) continue;
                const long raw = std::clamp(2L + std::lround((v - p->qmin) / range * 253.0), 2L, 255L);
                frame.data[k] = static_cast<uint16_t>(raw);
                ++validCount;
            }
        }

        const fs::path dir = o.dataDir / m.station / p->id / run;
        std::error_code ec;
        fs::create_directories(dir, ec);
        const fs::path finalPath = dir / fileName;
        const fs::path tmp = fs::path(finalPath.string() + ".tmp");
        if (!RdaWriter::Write(tmp.string(), frame)) {
            logError("RdaWriter failed for " + finalPath.string());
            fs::remove(tmp, ec);  // never leave a partial frame behind
            return false;
        }
        fs::rename(tmp, finalPath, ec);
        if (ec) {
            logError("Failed to publish " + finalPath.string());
            return false;
        }
        (void)validCount;
        return insertRow(db, m.station, *p, run, fileName);
    };

    // Products in table order, a batch at a time: decode the batch's new
    // fields in parallel, write its products, free fields no later product
    // needs. Peak memory is the fields live across a batch, not the hour.
    constexpr size_t kBatch = 16;
    for (size_t b = 0; b < wanted.size(); b += kBatch) {
        const size_t e = std::min(wanted.size(), b + kBatch);
        decodeFor(b, e);
        for (size_t i = b; i < e; ++i) {
            if (buildProduct(wanted[i])) ++written;
            release(wanted[i]);
        }
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    char tail[128];
    std::snprintf(tail, sizeof tail, " %s F%02d: %zu/%zu products in %.1fs (%s)", run.c_str(), fh, written,
                  wanted.size(), secs, src.s3 ? "aws" : m.nomadsBase ? "nomads" : "web");
    logInfo(std::string(m.station) + tail);
    return written > 0 ? HourResult::Written : HourResult::Failed;
}

// Processes one run's hours in order; a run whose next hour is not out yet
// stops there for this pass. True when the run has any frame.
bool processRun(const ModelDef& m, const Options& o, sqlite3* db, const std::tm& cycle) {
    bool any = false;
    const int last = lastHourOf(m, o, cycle);
    int consecutiveMiss = 0;
    for (int fh = m.firstHour; fh <= last; fh += m.hourStep(o, fh)) {
        const HourResult r = processHour(m, o, db, cycle, fh);
        if (r == HourResult::Written) { any = true; consecutiveMiss = 0; continue; }
        if (r == HourResult::NotOut) {
            // Not every forecast hour exists for every model (e.g. RRFS prslev is
            // 3-hourly on ops). Skip missing hours, but stop once we've passed the
            // available range (several misses in a row after seeing data, or the first hour missing).
            ++consecutiveMiss;
            if (!any) break; // run not out yet
            if (consecutiveMiss >= 3) break;
            continue;
        }
        // Failed: keep going.
        consecutiveMiss = 0;
    }
    return any;
}

std::tm cycleFloor(const ModelDef& m, std::time_t t) {
    std::tm tm{};
    gmtime_r(&t, &tm);
    tm.tm_min = tm.tm_sec = 0;
    // Runs start at cycleOffset and every cycleEvery hours after it.
    const int since = (tm.tm_hour - m.cycleOffset % m.cycleEvery + m.cycleEvery) % m.cycleEvery;
    return addHours(tm, -since);
}

// One pass. HRRR: the newest `keepRuns` runs, newest first, finishing any
// hours they lack; then the newest 00/06/12/18z run out to 48 h, and the one
// before it while the newest is still coming in. The others: the newest
// run and, until it is complete, the one before it.
void runPass(const ModelDef& m, const Options& o, sqlite3* db) {
    const std::tm now = cycleFloor(m, std::time(nullptr));
    if (m.station == std::string("HRRR")) {
        int kept = 0;
        for (int back = 0; back < o.keepRuns + 3 && kept < o.keepRuns; ++back)
            if (processRun(m, o, db, addHours(now, -back))) ++kept;
        if (o.maxForecastHour > 18) {
            int extended = 0;
            for (int back = 0; back < 24 && extended < 2; ++back) {
                const std::tm cycle = addHours(now, -back);
                if (!isExtendedCycle(cycle)) continue;
                if (!processRun(m, o, db, cycle)) continue;
                ++extended;
                if (runComplete(m, o, db, stamp(cycle), lastHourOf(m, o, cycle))) break;
            }
        }
    } else {
        // GFS runs take ~3.5 h to come out; look back a day.
        int found = 0;
        for (int back = 0; back < 4 && found < m.keepRuns; ++back) {
            const std::tm cycle = addHours(now, -back * m.cycleEvery);
            if (!processRun(m, o, db, cycle)) continue;
            ++found;
            if (runComplete(m, o, db, stamp(cycle), lastHourOf(m, o, cycle))) break;
        }
    }
    pruneRuns(m, o, db);
}

void modelLoop(const ModelDef& m, const Options& o) {
    const int interval = m.station == std::string("HRRR") ? o.intervalSeconds : std::max(o.intervalSeconds, 600);
    while (true) {
        sqlite3* db = nullptr;
        if (openIndexDb(o.dataDir, db)) {
            try {
                runPass(m, o, db);
            } catch (const std::exception& e) {
                logError(std::string(m.station) + " pass failed: " + e.what());
            }
        }
        if (db) sqlite3_close(db);
        if (o.once) return;
        std::this_thread::sleep_for(std::chrono::seconds(interval));
    }
}

// A product id names its directory and index rows, so two entries with one
// id would overwrite each other's frames every hour (as GFS 10 m and 10 mb
// wind once did). Checked at startup.
bool productIdsUnique(const ModelDef& m) {
    std::set<std::string> ids;
    std::set<int16_t> codes;
    bool ok = true;
    for (const auto& p : *m.products) {
        if (!ids.insert(p.id).second) {
            logError(std::string(m.station) + ": product id " + p.id + " is listed twice");
            ok = false;
        }
        if (!codes.insert(p.code).second) {
            logError(std::string(m.station) + ": product code " + std::to_string(p.code) + " is listed twice");
            ok = false;
        }
    }
    return ok;
}

}  // namespace

int run(int argc, char** argv) {
    Options options;
    bool tablesOk = true;
    for (const ModelDef* m : allModels())
        tablesOk = productIdsUnique(*m) && tablesOk;
    if (!tablesOk) return 1;
    if (!parseOptions(argc, argv, options)) {
        for (int i = 1; i < argc; ++i)
            for (const char* quiet : {"--help", "-h", "--list-models"})
                if (std::strcmp(argv[i], quiet) == 0) return 0;
        return 1;
    }
    std::string ownerError;
    if (!sci::core::claim_data_root(options.dataDir, "models", &ownerError)) {
        logError("Refusing to start: " + ownerError);
        return 1;
    }
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        logError("curl_global_init failed");
        return 1;
    }
    sci::aws::SdkGuard awsSdk;
    struct S3Reset { ~S3Reset() { g_s3.reset(); } } s3Reset;
    if (!options.nomadsOnly) g_s3 = sci::aws::make_public_s3_client();

    std::string list;
    for (const auto& m : options.models) list += (list.empty() ? "" : ",") + m;
    logInfo("Models processor starting data-dir=" + options.dataDir.string() + " (" +
            sci::core::data_dir_source(options.dataDirFromCli ? options.dataDir.string() : "") + ")" +
            " models=" + list +
            " hrrr: max-fh=" + std::to_string(options.maxForecastHour) +
            " keep-runs=" + std::to_string(options.keepRuns) +
            " grid-step=" + std::to_string(options.gridStepDeg) + "deg" +
            " gfs: max-fh=" + std::to_string(options.gfsMaxForecastHour) +
            " step=" + std::to_string(options.gfsStep) + "h" +
            " source=" + (options.nomadsOnly ? "nomads" : "aws+nomads"));

    // Each model in its own thread: a GFS run (~2 GB of fields) must not
    // hold up the hourly HRRR.
    std::vector<std::thread> loops;
    g_gate.setSlots(options.parallelHours);
    for (const ModelDef* m : allModels())
        if (options.models.count(m->id)) loops.emplace_back(modelLoop, std::cref(*m), std::cref(options));
    for (auto& t : loops) t.join();
    curl_global_cleanup();
    return 0;
}

}  // namespace sci::models
