// The model suite: every model besides the HRRR, GFS, RRFS and GEFS
// (ModelsProcessor.cpp). Each is a product table and a ModelDef; the engine
// treats them all alike.
//
//   nbm nbmak nbmhi nbmpr   National Blend of Models: CONUS, Alaska, Hawaii, Puerto Rico
//   rap                     Rapid Refresh, 13 km
//   hrrrak rrfsak           HRRR and RRFS, Alaska
//   refs                    RRFS ensemble mean
//   ifs aifs                ECMWF IFS and AIFS, open data
//   aigfs                   NOAA's AI global model
//   gdps rdps hrdps         Environment Canada: global, regional, high-resolution
//
// Product ids mean the same thing, in the same unit, in every model, so the
// app can compare them. Tables list only fields the files carry (checked
// against the inventories on 2026-12-29).

#include "ModelTypes.h"

#include "sci/aws/S3.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace sci::models {
namespace {

constexpr double kNoFloor = -1e9;
constexpr double kF = 1.8, kF0 = -459.67;   // K -> deg F
constexpr double kC0 = -273.15;             // K -> deg C
constexpr double kMi = 1.0 / 1609.344;

std::string format(const char* fmt, const std::tm& c, int a, int b, int d = 0) {
    char buf[200];
    std::snprintf(buf, sizeof buf, fmt, c.tm_year + 1900, c.tm_mon + 1, c.tm_mday, a, b, d);
    return buf;
}

// ---------------------------------------------------------------- NBM

// Precipitation chances are for at least 0.01 in. The four type chances are
// the chance of that type falling at the hour itself: they add up to the
// chance of precipitation then, not to 100.
std::vector<ProductSpec> nbmTable(bool winter) {
    constexpr const char* k2m = "2 m above ground";
    constexpr const char* k10m = "10 m above ground";
    constexpr const char* kPop = "prob >0.254";
    std::vector<ProductSpec> t = {
        {"t2m", 6001, {{"TMP", k2m, nullptr, 0, ""}}, Combine::None, kF, kF0, -80.0f, 140.0f, kNoFloor},
        {"td2m", 6002, {{"DPT", k2m, nullptr, 0, ""}}, Combine::None, kF, kF0, -80.0f, 100.0f, kNoFloor},
        {"rh2m", 6003, {{"RH", k2m, nullptr, 0, ""}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"feelslike", 6004, {{"APTMP", k2m, nullptr, 0, ""}}, Combine::None, kF, kF0, -100.0f, 160.0f, kNoFloor},
        // The day's high (12 h ending 00z) and the night's low (12 h ending
        // 12z), and their spread (standard deviation: no offset).
        {"tmax", 6005, {{"TMAX", k2m, "max", 0, "", 12, 0}}, Combine::None, kF, kF0, -80.0f, 140.0f, kNoFloor},
        {"tmin", 6006, {{"TMIN", k2m, "min", 0, "", 12, 12}}, Combine::None, kF, kF0, -80.0f, 140.0f, kNoFloor},
        {"tmax_spread", 6007, {{"TMAX", k2m, "max", 0, "ens std dev", 12, 0}}, Combine::None, kF, 0.0, 0.0f, 40.0f, kNoFloor},
        {"tmin_spread", 6008, {{"TMIN", k2m, "min", 0, "ens std dev", 12, 12}}, Combine::None, kF, 0.0, 0.0f, 40.0f, kNoFloor},
        {"wind10", 6009, {{"WIND", k10m, nullptr, 0, ""}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, kNoFloor},
        {"wdir10", 6010, {{"WDIR", k10m, nullptr, 0, ""}}, Combine::None, 1.0, 0.0, 0.0f, 360.0f, kNoFloor, true},
        {"gust", 6011, {{"GUST", k10m, nullptr, 0, ""}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, kNoFloor},
        {"cloud", 6012, {{"TCDC", "surface", nullptr, 0, ""}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"ceiling", 6013, {{"CEIL", "cloud ceiling", nullptr, 0, ""}}, Combine::None, kKft, 0.0, 0.0f, 60.0f, kNoFloor},
        {"sbcape", 6014, {{"CAPE", "surface", nullptr, 0, ""}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, kNoFloor},
        {"qpf01", 6015, {{"APCP", "surface", "acc1", 0, "", 1}}, Combine::None, kInPerMm, 0.0, 0.0f, 12.0f, kNoFloor},
        {"qpf06", 6016, {{"APCP", "surface", "acc1", 0, "", 6}}, Combine::None, kInPerMm, 0.0, 0.0f, 20.0f, kNoFloor},
        {"pop01", 6017, {{"APCP", "surface", "acc1", 0, kPop, 1}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"pop06", 6018, {{"APCP", "surface", "acc1", 0, kPop, 6}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"pop12", 6019, {{"APCP", "surface", "acc1", 0, kPop, 12}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"tstm06", 6020, {{"TSTM", "surface", "acc1", 0, "probability forecast", 6}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
    };
    if (!winter) return t;
    constexpr const char* kRain = "prob >=1 <2";
    constexpr const char* kFrz = "prob >=3 <4";
    constexpr const char* kSnow = "prob >=5 <7";
    constexpr const char* kSleet = "prob >=8 <9";
    const std::vector<ProductSpec> w = {
        // Snow uses the blend's own snow ratio, not 10:1.
        {"snow01", 6030, {{"ASNOW", "surface", "acc1", 0, "", 1}}, Combine::None, kInPerM, 0.0, 0.0f, 20.0f, kNoFloor},
        {"snow06", 6031, {{"ASNOW", "surface", "acc1", 0, "", 6}}, Combine::None, kInPerM, 0.0, 0.0f, 60.0f, kNoFloor},
        // One in ten chance of less / of more (out to about 54 h)
        {"snow06_p10", 6032, {{"ASNOW", "surface", "acc1", 0, "10% level", 6}}, Combine::None, kInPerM, 0.0, 0.0f, 60.0f, kNoFloor},
        {"snow06_p90", 6033, {{"ASNOW", "surface", "acc1", 0, "90% level", 6}}, Combine::None, kInPerM, 0.0, 0.0f, 60.0f, kNoFloor},
        // Flat ice accretion, mm -> in
        {"ice01", 6034, {{"FICEAC", "surface", "acc1", 0, "", 1}}, Combine::None, kInPerMm, 0.0, 0.0f, 4.0f, kNoFloor},
        {"ice06", 6035, {{"FICEAC", "surface", "acc1", 0, "", 6}}, Combine::None, kInPerMm, 0.0, 0.0f, 4.0f, kNoFloor},
        {"rainprob", 6036, {{"PTYPE", "surface", nullptr, 0, kRain}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"snowprob", 6037, {{"PTYPE", "surface", nullptr, 0, kSnow}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"sleetprob", 6038, {{"PTYPE", "surface", nullptr, 0, kSleet}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"frzrprob", 6039, {{"PTYPE", "surface", nullptr, 0, kFrz}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"ptype", 6040,
         {{"PTYPE", "surface", nullptr, 0, kRain}, {"PTYPE", "surface", nullptr, 0, kSnow},
          {"PTYPE", "surface", nullptr, 0, kSleet}, {"PTYPE", "surface", nullptr, 0, kFrz}},
         Combine::TypeProb, 1.0, 0.0, 0.0f, 5.0f, 0.5},
        {"vis", 6041, {{"VIS", "surface", nullptr, 0, ""}}, Combine::None, kMi, 0.0, 0.0f, 40.0f, kNoFloor},
    };
    t.insert(t.end(), w.begin(), w.end());
    return t;
}

template <int Region>
std::string nbmFile(const std::tm& c, int fh) {
    static const char* const kRegion[] = {"co", "ak", "hi", "pr"};
    char buf[160];
    std::snprintf(buf, sizeof buf, "blend.%04d%02d%02d/%02d/core/blend.t%02dz.core.f%03d.%s.grib2",
                  c.tm_year + 1900, c.tm_mon + 1, c.tm_mday, c.tm_hour, c.tm_hour, fh, kRegion[Region]);
    return buf;
}
int nbmLastHour(const Options&, const std::tm&) { return 264; }
int nbmStep(const Options&, int fh) { return fh < 48 ? 1 : fh < 192 ? 3 : 6; }

ModelDef nbm(const char* id, const char* station, std::string (*file)(const std::tm&, int), bool winter,
             OutputGrid grid, int priority, const char* summary) {
    static const std::vector<ProductSpec> kWinter = nbmTable(true), kNoWinter = nbmTable(false);
    ModelDef m;
    m.id = id;
    m.station = station;
    m.bucket = "noaa-nbm-grib2-pds";
    m.nomadsBase = "https://nomads.ncep.noaa.gov/pub/data/nccf/com/blend/prod/";
    m.products = winter ? &kWinter : &kNoWinter;
    m.grid = grid;
    m.fileName = file;
    m.lastHour = nbmLastHour;
    m.hourStep = nbmStep;
    m.keepRuns = 1;
    m.firstHour = 1;
    m.priority = priority;
    m.summary = summary;
    return m;
}

// ------------------------------------------------- the HRRR family's relatives

// The products of `base` named in `ids`, in that order.
std::vector<ProductSpec> pick(const std::vector<ProductSpec>& base, const std::vector<const char*>& ids) {
    std::vector<ProductSpec> out;
    for (const char* id : ids)
        for (const ProductSpec& p : base)
            if (std::strcmp(p.id, id) == 0) { out.push_back(p); break; }
    return out;
}

std::string rapFile(const std::tm& c, int fh) {
    return format("rap.%04d%02d%02d/rap.t%02dz.awp130pgrbf%02d.grib2", c, c.tm_hour, fh);
}
std::string hrrrAkFile(const std::tm& c, int fh) {
    return format("hrrr.%04d%02d%02d/alaska/hrrr.t%02dz.wrfsfcf%02d.ak.grib2", c, c.tm_hour, fh);
}
std::string rrfsAkFile(const std::tm& c, int fh) {
    return format("rrfs.%04d%02d%02d/%02d/rrfs.t%02dz.2dfld.3km.f%03d.ak.grib2", c, c.tm_hour, c.tm_hour, fh);
}
std::string refsFile(const std::tm& c, int fh) {
    return format("refs.%04d%02d%02d/%02d/ensprod/refs.t%02dz.mean.f%02d.conus.grib2", c, c.tm_hour, c.tm_hour, fh);
}
std::string aigfsFile(const std::tm& c, int fh) {
    return format("aigfs.%04d%02d%02d/%02d/model/atmos/grib2/aigfs.t%02dz.sfc.f%03d.grib2", c, c.tm_hour, c.tm_hour, fh);
}
std::string aigfsPresFile(const std::tm& c, int fh) {
    return format("aigfs.%04d%02d%02d/%02d/model/atmos/grib2/aigfs.t%02dz.pres.f%03d.grib2", c, c.tm_hour, c.tm_hour, fh);
}

template <int Last> int lastHour(const Options&, const std::tm&) { return Last; }
template <int Step> int every(const Options&, int) { return Step; }

const OutputGrid kAlaska{72.0, 51.0, -180.0, -126.0, 0.04};
const OutputGrid kGlobal{90.0, -90.0, -180.0, 180.0, 0.25};

std::vector<ProductSpec> refsTable() {
    constexpr const char* k2m = "2 m above ground";
    constexpr const char* k10m = "10 m above ground";
    return {
        {"t2m", 6301, {{"TMP", k2m}}, Combine::None, kF, kF0, -80.0f, 140.0f, kNoFloor},
        {"td2m", 6302, {{"DPT", k2m}}, Combine::None, kF, kF0, -80.0f, 100.0f, kNoFloor},
        {"rh2m", 6303, {{"TMP", k2m}, {"DPT", k2m}}, Combine::RhFromDew, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        // The mean of the members' speeds, not the speed of their mean wind.
        {"wind10", 6304, {{"WIND", k10m}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, kNoFloor},
        {"wdir10", 6305, {{"UGRD", k10m}, {"VGRD", k10m}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, kNoFloor},
        {"mslp", 6306, {{"MSLET", "mean sea level"}}, Combine::None, 0.01, 0.0, 900.0f, 1100.0f, kNoFloor},
        {"sbcape", 6307, {{"CAPE", "surface"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, kNoFloor},
        {"mlcape", 6308, {{"CAPE", "90-0 mb above ground"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, kNoFloor},
        {"sbcin", 6309, {{"CIN", "surface"}}, Combine::None, -1.0, 0.0, 0.0f, 1500.0f, kNoFloor},
        {"srh03", 6310, {{"HLCY", "3000-0 m above ground"}}, Combine::None, 1.0, 0.0, -500.0f, 3000.0f, kNoFloor},
        {"pwat", 6311, {{"PWAT", kColumn}}, Combine::None, kInPerMm, 0.0, 0.0f, 4.0f, kNoFloor},
        {"qpf01", 6312, {{"APCP", "surface", "acc1"}}, Combine::None, kInPerMm, 0.0, 0.0f, 12.0f, kNoFloor},
        {"qpf06", 6313, {{"APCP", "surface", "acc1", 0, nullptr, 6}}, Combine::None, kInPerMm, 0.0, 0.0f, 20.0f, kNoFloor},
        {"snow01", 6314, {{"ASNOW", "surface", "acc1"}}, Combine::None, kInPerM, 0.0, 0.0f, 20.0f, kNoFloor},
        {"snow06", 6315, {{"ASNOW", "surface", "acc1", 0, nullptr, 6}}, Combine::None, kInPerM, 0.0, 0.0f, 60.0f, kNoFloor},
        // The type at least half of the members have
        {"ptype", 6316, {{"CRAIN", "surface"}, {"CSNOW", "surface"}, {"CICEP", "surface"}, {"CFRZR", "surface"}},
         Combine::PType, 1.0, 0.0, 0.0f, 5.0f, 0.5},
        {"cloud", 6317, {{"TCDC", kColumn}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"vis", 6318, {{"VIS", "surface"}}, Combine::None, kMi, 0.0, 0.0f, 40.0f, kNoFloor},
        {"h500", 6319, {{"HGT", "500 mb"}}, Combine::None, 0.1, 0.0, 400.0f, 650.0f, kNoFloor},
        {"t850", 6320, {{"TMP", "850 mb"}}, Combine::None, 1.0, kC0, -60.0f, 50.0f, kNoFloor},
        {"wind250", 6321, {{"WIND", "250 mb"}}, Combine::None, kKnots, 0.0, 0.0f, 300.0f, kNoFloor},
        {"wind850", 6322, {{"WIND", "850 mb"}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, kNoFloor},
    };
}

std::vector<ProductSpec> aigfsTable() {
    constexpr const char* k2m = "2 m above ground";
    constexpr const char* k10m = "10 m above ground";
    return {
        {"t2m", 6401, {{"TMP", k2m}}, Combine::None, kF, kF0, -80.0f, 140.0f, kNoFloor},
        {"td2m", 6402, {{"DPT", k2m}}, Combine::None, kF, kF0, -80.0f, 100.0f, kNoFloor},
        {"rh2m", 6403, {{"TMP", k2m}, {"DPT", k2m}}, Combine::RhFromDew, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"wind10", 6404, {{"UGRD", k10m}, {"VGRD", k10m}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, kNoFloor},
        {"wdir10", 6405, {{"UGRD", k10m}, {"VGRD", k10m}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, kNoFloor},
        {"mslp", 6406, {{"PRMSL", "mean sea level"}}, Combine::None, 0.01, 0.0, 900.0f, 1100.0f, kNoFloor},
        {"qpf06", 6407, {{"APCP", "surface", "acc1"}}, Combine::None, kInPerMm, 0.0, 0.0f, 20.0f, kNoFloor},
        {"qpftot", 6408, {{"APCP", "surface", "accrun"}}, Combine::None, kInPerMm, 0.0, 0.0f, 40.0f, kNoFloor},
        {"h500", 6409, {{"HGT", "500 mb"}}, Combine::None, 0.1, 0.0, 400.0f, 650.0f, kNoFloor},
        {"h850", 6410, {{"HGT", "850 mb"}}, Combine::None, 0.1, 0.0, 80.0f, 200.0f, kNoFloor},
        {"t500", 6411, {{"TMP", "500 mb"}}, Combine::None, 1.0, kC0, -70.0f, 20.0f, kNoFloor},
        {"t850", 6412, {{"TMP", "850 mb"}}, Combine::None, 1.0, kC0, -60.0f, 50.0f, kNoFloor},
        {"wind250", 6413, {{"UGRD", "250 mb"}, {"VGRD", "250 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, kNoFloor},
        {"wind500", 6414, {{"UGRD", "500 mb"}, {"VGRD", "500 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 250.0f, kNoFloor},
        {"wind850", 6415, {{"UGRD", "850 mb"}, {"VGRD", "850 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, kNoFloor},
    };
}

// --------------------------------------------------------------- ECMWF

// Open data (CC BY 4.0). Precipitation and snow are totals since the run
// started; the 6-hour amounts are the difference of two of them. The IFS
// gives them in metres of water and cloud as a fraction, the AIFS in kg/m^2
// and percent.
std::vector<ProductSpec> ecmwfTable(bool ai) {
    const double water = ai ? kInPerMm : kInPerM;
    const std::vector<Field> tp6{{"tp", "sfc", "accrun", 0, nullptr, 6}, {"tp", "sfc", "accrun", 0, nullptr, 6, -1, 6}};
    const std::vector<Field> sf6{{"sf", "sfc", "accrun", 0, nullptr, 6}, {"sf", "sfc", "accrun", 0, nullptr, 6, -1, 6}};
    std::vector<ProductSpec> t = {
        {"t2m", 6501, {{"2t", "sfc"}}, Combine::None, kF, kF0, -80.0f, 140.0f, kNoFloor},
        {"td2m", 6502, {{"2d", "sfc"}}, Combine::None, kF, kF0, -80.0f, 100.0f, kNoFloor},
        {"rh2m", 6503, {{"2t", "sfc"}, {"2d", "sfc"}}, Combine::RhFromDew, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"wind10", 6504, {{"10u", "sfc"}, {"10v", "sfc"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, kNoFloor},
        {"wdir10", 6505, {{"10u", "sfc"}, {"10v", "sfc"}}, Combine::Wdir, 1.0, 0.0, 0.0f, 360.0f, kNoFloor},
        {"mslp", 6506, {{"msl", "sfc"}}, Combine::None, 0.01, 0.0, 900.0f, 1100.0f, kNoFloor},
        {"cloud", 6507, {{"tcc", "sfc"}}, Combine::None, ai ? 1.0 : 100.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"qpf06", 6508, tp6, Combine::Delta, water, 0.0, 0.0f, 20.0f, kNoFloor},
        {"qpftot", 6509, {{"tp", "sfc", "accrun"}}, Combine::None, water, 0.0, 0.0f, 40.0f, kNoFloor},
        // Snowfall's water at 10:1, as the GFS's snow06
        {"snow06", 6510, sf6, Combine::Delta, water * 10.0, 0.0, 0.0f, 60.0f, kNoFloor},
        {"h500", 6511, {{"gh", "500 mb"}}, Combine::None, 0.1, 0.0, 400.0f, 650.0f, kNoFloor},
        {"h850", 6512, {{"gh", "850 mb"}}, Combine::None, 0.1, 0.0, 80.0f, 200.0f, kNoFloor},
        {"t500", 6513, {{"t", "500 mb"}}, Combine::None, 1.0, kC0, -70.0f, 20.0f, kNoFloor},
        {"t700", 6514, {{"t", "700 mb"}}, Combine::None, 1.0, kC0, -60.0f, 40.0f, kNoFloor},
        {"t850", 6515, {{"t", "850 mb"}}, Combine::None, 1.0, kC0, -60.0f, 50.0f, kNoFloor},
        {"wind250", 6516, {{"u", "250 mb"}, {"v", "250 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 300.0f, kNoFloor},
        {"wind500", 6517, {{"u", "500 mb"}, {"v", "500 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 250.0f, kNoFloor},
        {"wind850", 6518, {{"u", "850 mb"}, {"v", "850 mb"}}, Combine::Hypot, kKnots, 0.0, 0.0f, 200.0f, kNoFloor},
    };
    if (ai) return t;
    t.push_back({"ptype", 6530, {{"ptype", "sfc"}}, Combine::WmoType, 1.0, 0.0, 0.0f, 5.0f, 0.5, true});
    t.push_back({"mucape", 6531, {{"mucape", "sfc"}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, kNoFloor});
    t.push_back({"rh700", 6532, {{"r", "700 mb"}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor});
    return t;
}

std::string ecmwfFile(const std::tm& c, int fh, const char* model) {
    char buf[160];
    std::snprintf(buf, sizeof buf, "%04d%02d%02d/%02dz/%s/0p25/oper/%04d%02d%02d%02d0000-%dh-oper-fc.grib2",
                  c.tm_year + 1900, c.tm_mon + 1, c.tm_mday, c.tm_hour, model, c.tm_year + 1900, c.tm_mon + 1,
                  c.tm_mday, c.tm_hour, fh);
    return buf;
}
std::string ifsFile(const std::tm& c, int fh) { return ecmwfFile(c, fh, "ifs"); }
std::string aifsFile(const std::tm& c, int fh) { return ecmwfFile(c, fh, "aifs-single"); }
int ifsLastHour(const Options&, const std::tm& c) { return c.tm_hour % 12 == 0 ? 360 : 144; }
int ifsStep(const Options&, int fh) { return fh < 144 ? 3 : 6; }

ModelDef ecmwf(const char* id, const char* station, bool ai, const char* summary) {
    static const std::vector<ProductSpec> kIfs = ecmwfTable(false), kAifs = ecmwfTable(true);
    ModelDef m;
    m.id = id;
    m.station = station;
    // Google's mirror first: ECMWF's own server limits connections, and the
    // AWS bucket (ecmwf-forecasts) answers most requests with "SlowDown".
    m.mirrors = {"https://storage.googleapis.com/ecmwf-open-data/", "https://data.ecmwf.int/forecasts/"};
    m.ecmwfIndex = true;
    m.products = ai ? &kAifs : &kIfs;
    m.grid = kGlobal;
    m.accStep = 6;
    m.fileName = ai ? aifsFile : ifsFile;
    m.lastHour = ai ? lastHour<360> : ifsLastHour;
    m.hourStep = ai ? every<6> : ifsStep;
    m.summary = summary;
    return m;
}

// ----------------------------------------------------- Environment Canada

// MSC Datamart: one file per field, no inventory. GDPS and RDPS name fields
// alike; the HRDPS still uses the older names. The datamart's precipitation
// type codes are not the WMO table's, so no ptype is written.
std::vector<ProductSpec> canadaTable(bool hrdps) {
    auto f = [hrdps](const char* name, const char* hrdpsName) { return hrdps ? hrdpsName : name; };
    return {
        {"t2m", 6601, {{f("AirTemp_AGL-2m", "TMP_AGL-2m"), ""}}, Combine::None, kF, kF0, -80.0f, 140.0f, kNoFloor},
        {"td2m", 6602, {{f("DewPoint_AGL-2m", "DPT_AGL-2m"), ""}}, Combine::None, kF, kF0, -80.0f, 100.0f, kNoFloor},
        {"rh2m", 6603, {{f("RelativeHumidity_AGL-2m", "RH_AGL-2m"), ""}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        {"wind10", 6604, {{f("WindSpeed_AGL-10m", "WIND_AGL-10m"), ""}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, kNoFloor},
        {"wdir10", 6605, {{f("WindDir_AGL-10m", "WDIR_AGL-10m"), ""}}, Combine::None, 1.0, 0.0, 0.0f, 360.0f, kNoFloor, true},
        {"gust", 6606, {{f("WindGust_AGL-10m", "GUST_AGL-10m"), ""}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, kNoFloor},
        {"mslp", 6607, {{f("Pressure_MSL", "PRMSL_MSL"), ""}}, Combine::None, 0.01, 0.0, 900.0f, 1100.0f, kNoFloor},
        {"cloud", 6608, {{f("TotalCloudCover_Sfc", "TCDC_Sfc"), ""}}, Combine::None, 1.0, 0.0, 0.0f, 100.0f, kNoFloor},
        // -999 marks "not computed"
        {"sbcape", 6609, {{f("CAPE_Sfc", "CAPE_Sfc"), ""}}, Combine::None, 1.0, 0.0, 0.0f, 10000.0f, -0.5},
        {"qpf06", 6610, {{f("Precip-Accum6h_Sfc", "APCP-Accum6h_Sfc"), "", "acc1", 0, nullptr, 6}}, Combine::None, kInPerMm, 0.0, 0.0f, 20.0f, kNoFloor},
        // Snow's water at 10:1; sleet and freezing rain in inches of water
        {"snow06", 6611, {{f("Snow-Accum6h_Sfc", "WEASN-Accum6h_Sfc"), "", "acc1", 0, nullptr, 6}}, Combine::None, kInPerMm * 10.0, 0.0, 0.0f, 60.0f, kNoFloor},
        {"sleet06", 6612, {{f("IcePellets-Accum6h_Sfc", "WEAPE-Accum6h_Sfc"), "", "acc1", 0, nullptr, 6}}, Combine::None, kInPerMm, 0.0, 0.0f, 4.0f, kNoFloor},
        {"frzr06", 6613, {{f("FreezingRain-Accum6h_Sfc", "WEAFR-Accum6h_Sfc"), "", "acc1", 0, nullptr, 6}}, Combine::None, kInPerMm, 0.0, 0.0f, 4.0f, kNoFloor},
        {"snod", 6614, {{f("SnowDepth_Sfc", "SNOD_Sfc"), ""}}, Combine::None, kInPerM, 0.0, 0.0f, 200.0f, kNoFloor},
        {"h500", 6615, {{f("GeopotentialHeight_IsbL-0500", "HGT_ISBL_0500"), ""}}, Combine::None, 0.1, 0.0, 400.0f, 650.0f, kNoFloor},
        {"t850", 6616, {{f("AirTemp_IsbL-0850", "TMP_ISBL_0850"), ""}}, Combine::None, 1.0, kC0, -60.0f, 50.0f, kNoFloor},
        {"wind250", 6617, {{f("WindSpeed_IsbL-0250", "WIND_ISBL_0250"), ""}}, Combine::None, kKnots, 0.0, 0.0f, 300.0f, kNoFloor},
        {"wind850", 6618, {{f("WindSpeed_IsbL-0850", "WIND_ISBL_0850"), ""}}, Combine::None, kKnots, 0.0, 0.0f, 200.0f, kNoFloor},
    };
}

std::string canadaUrl(const std::tm& c, int fh, const char* dir, const char* model, const char* field, const char* grid) {
    char buf[320];
    std::snprintf(buf, sizeof buf,
                  "https://dd.weather.gc.ca/%04d%02d%02d/WXO-DD/%s/%02d/%03d/%04d%02d%02dT%02dZ_MSC_%s_%s_%s_PT%03dH.grib2",
                  c.tm_year + 1900, c.tm_mon + 1, c.tm_mday, dir, c.tm_hour, fh, c.tm_year + 1900, c.tm_mon + 1,
                  c.tm_mday, c.tm_hour, model, field, grid, fh);
    return buf;
}
std::string gdpsUrl(const std::tm& c, int fh, const char* f) { return canadaUrl(c, fh, "model_gdps/15km", "GDPS", f, "LatLon0.15"); }
std::string rdpsUrl(const std::tm& c, int fh, const char* f) { return canadaUrl(c, fh, "model_rdps/10km", "RDPS", f, "RLatLon0.09"); }
std::string hrdpsUrl(const std::tm& c, int fh, const char* f) { return canadaUrl(c, fh, "model_hrdps/continental/2.5km", "HRDPS", f, "RLatLon0.0225"); }
int gdpsStep(const Options&, int fh) { return fh < 120 ? 3 : 6; }

ModelDef canada(const char* id, const char* station, bool hrdps,
                std::string (*url)(const std::tm&, int, const char*), OutputGrid grid, int cycleEvery,
                int (*last)(const Options&, const std::tm&), int (*step)(const Options&, int), const char* summary) {
    static const std::vector<ProductSpec> kNew = canadaTable(false), kOld = canadaTable(true);
    ModelDef m;
    m.id = id;
    m.station = station;
    m.products = hrdps ? &kOld : &kNew;
    m.grid = grid;
    m.cycleEvery = cycleEvery;
    m.accStep = 6;
    m.fieldUrl = url;
    m.lastHour = last;
    m.hourStep = step;
    m.maxThreads = 4;   // a public web server, not a bucket
    m.summary = summary;
    return m;
}

}  // namespace

const std::vector<const ModelDef*>& suiteModels(const std::vector<ProductSpec>& hrrr,
                                                const std::vector<ProductSpec>& rrfs) {
    static const std::vector<ProductSpec> kRap = pick(hrrr, {
        "sbcape", "mlcape", "mucape", "sbcin", "mlcin", "shear06", "srh01", "srh03", "t2m", "td2m", "rh2m",
        "feelslike", "wind10", "wdir10", "gust", "mslp", "hpbl", "h500", "h700", "h850", "t500", "t700", "t850",
        "wind250", "wind500", "wind700", "wind850", "refc", "qpf01", "qpftot", "pwat", "prate", "ptype",
        "snowtot", "frzrtot", "snow01", "snod", "cloud", "vis", "ceiling", "frzlvl", "smoke"});
    static const std::vector<ProductSpec> kHrrrAk = pick(hrrr, {
        "sbcape", "mlcape", "sbcin", "t2m", "td2m", "rh2m", "feelslike", "wind10", "wdir10", "gust", "mslp", "h500",
        "t850", "refc", "qpf01", "qpftot", "pwat", "ptype", "snowtot", "frzrtot", "snow01", "snod", "cloud", "vis",
        "ceiling", "smoke"});
    static const std::vector<ProductSpec> kRrfsAk = pick(rrfs, {
        "refc", "t2m", "td2m", "rh2m", "wind10", "wdir10", "gust", "mslp", "sbcape", "mlcape", "sbcin", "pwat",
        "qpf01", "ptype", "snowtot", "cloud"});
    static const std::vector<ProductSpec> kRefs = refsTable(), kAigfs = aigfsTable();
    static const std::vector<ModelDef> kModels = [] {
        std::vector<ModelDef> v;
        v.push_back(nbm("nbm", "NBM", nbmFile<0>, true, OutputGrid{}, 0,
                        "National Blend of Models, CONUS 2.5 km, to 264 h"));
        v.push_back(nbm("nbmak", "NBMAK", nbmFile<1>, true, kAlaska, 1, "National Blend of Models, Alaska 3 km, to 264 h"));
        v.push_back(nbm("nbmhi", "NBMHI", nbmFile<2>, false, OutputGrid{23.5, 18.0, -161.5, -154.0, 0.02}, 1,
                        "National Blend of Models, Hawaii 2.5 km, to 264 h"));
        v.push_back(nbm("nbmpr", "NBMPR", nbmFile<3>, false, OutputGrid{19.2, 17.0, -68.0, -64.0, 0.02}, 1,
                        "National Blend of Models, Puerto Rico 1.25 km, to 264 h"));
        {
            ModelDef m;
            m.id = "rap"; m.station = "RAP"; m.bucket = "noaa-rap-pds";
            m.nomadsBase = "https://nomads.ncep.noaa.gov/pub/data/nccf/com/rap/prod/";
            m.products = &kRap;
            m.grid = OutputGrid{53.0, 21.0, -134.5, -60.5, 0.1};
            m.cycleOffset = 3;   // the 03/09/15/21z runs go to 51 h, the rest to 21
            m.fileName = rapFile; m.lastHour = lastHour<51>; m.hourStep = every<1>; m.fileDigits = 2;
            m.summary = "Rapid Refresh, 13 km, the 03/09/15/21z runs to 51 h";
            v.push_back(m);
        }
        {
            ModelDef m;
            m.id = "hrrrak"; m.station = "HRRRAK"; m.bucket = sci::aws::kHrrrBucket;
            m.nomadsBase = "https://nomads.ncep.noaa.gov/pub/data/nccf/com/hrrr/prod/";
            m.products = &kHrrrAk; m.grid = kAlaska;
            m.fileName = hrrrAkFile; m.lastHour = lastHour<48>; m.hourStep = every<1>; m.fileDigits = 2;
            m.summary = "HRRR Alaska, 3 km, to 48 h";
            v.push_back(m);
        }
        {
            ModelDef m;
            m.id = "rrfsak"; m.station = "RRFSAK"; m.bucket = "noaa-rrfs-ops-pds";
            m.nomadsBase = "https://nomads.ncep.noaa.gov/pub/data/nccf/com/rrfs/prod/";
            m.products = &kRrfsAk; m.grid = kAlaska;
            m.fileName = rrfsAkFile; m.lastHour = lastHour<60>; m.hourStep = every<1>;
            m.summary = "RRFS Alaska, 3 km, to 60 h";
            v.push_back(m);
        }
        {
            ModelDef m;
            m.id = "refs"; m.station = "REFS"; m.bucket = "noaa-rrfs-ops-pds";
            m.nomadsBase = "https://nomads.ncep.noaa.gov/pub/data/nccf/com/refs/prod/";
            m.products = &kRefs; m.firstHour = 1;
            m.fileName = refsFile; m.lastHour = lastHour<60>; m.hourStep = every<1>;
            m.summary = "RRFS ensemble mean, CONUS 3 km, to 60 h";
            v.push_back(m);
        }
        v.push_back(ecmwf("ifs", "IFS", false, "ECMWF IFS, global 0.25 deg, to 360 h (06/18z to 144 h)"));
        v.push_back(ecmwf("aifs", "AIFS", true, "ECMWF AIFS (AI), global 0.25 deg, to 360 h"));
        {
            ModelDef m;
            m.id = "aigfs"; m.station = "AIGFS"; m.bucket = "noaa-nws-graphcastgfs-pds";
            // No NOMADS fallback: its files lack the dew point.
            m.products = &kAigfs; m.grid = kGlobal; m.accStep = 6;
            m.fileName = aigfsFile; m.fileName2 = aigfsPresFile;
            m.lastHour = lastHour<384>; m.hourStep = every<6>;
            m.summary = "NOAA AIGFS (AI), global 0.25 deg, to 384 h";
            v.push_back(m);
        }
        v.push_back(canada("gdps", "GDPS", false, gdpsUrl, OutputGrid{90.0, -90.0, -180.0, 180.0, 0.2}, 12,
                           lastHour<240>, gdpsStep, "Environment Canada GDPS, global 15 km, to 240 h"));
        v.push_back(canada("rdps", "RDPS", false, rdpsUrl, OutputGrid{75.0, 15.0, -170.0, -45.0, 0.1}, 6,
                           lastHour<84>, every<3>, "Environment Canada RDPS, North America 10 km, to 84 h"));
        v.push_back(canada("hrdps", "HRDPS", true, hrdpsUrl, OutputGrid{70.0, 38.0, -152.0, -41.0, 0.04}, 6,
                           lastHour<48>, every<1>, "Environment Canada HRDPS, Canada and the northern US 2.5 km, to 48 h"));
        return v;
    }();
    static const std::vector<const ModelDef*> kPointers = [] {
        std::vector<const ModelDef*> p;
        for (const ModelDef& m : kModels) p.push_back(&m);
        return p;
    }();
    return kPointers;
}

}  // namespace sci::models
