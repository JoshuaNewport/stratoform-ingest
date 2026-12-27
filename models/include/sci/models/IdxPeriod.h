#pragma once
/**
 * IdxPeriod.h - which .idx message is a model's statistical field for one
 * forecast hour.
 *
 * Accumulated, maximum, minimum and average fields ("acc1", "max", "min",
 * "ave" in ModelsProcessor's tables) cover the model's output period:
 * HRRR/RRFS one hour, GFS/GEFS six. The GFS also writes 3-hourly files whose
 * buckets restart every six hours, so at F009 TMAX is "6-9 hour max fcst":
 * a 3-hour extreme. Products built from these fields are 6-hour products and
 * exist only on 6-hour marks; at those hours the message must cover exactly
 * the period "<fh-step>-<fh> hour <kind> fcst".
 */

#include <cstring>
#include <string>

namespace sci::models {

// Whether a field over a `step`-hour period exists at forecast hour fh.
inline bool periodFieldAt(int fh, int step) {
    return fh > 0 && (step <= 1 || fh % step == 0);
}

// Whether an .idx time string ("6-12 hour max fcst", "0-1 hour acc fcst")
// is the `kind` ("acc", "max", "min", "ave") over the `step` hours ending at fh.
// With step 1 (hourly models) any period of that kind matches, as the files
// carry one; with a longer step the period must be exactly fh-step..fh.
inline bool matchesPeriod(const std::string& when, int fh, int step, const char* kind) {
    const std::string tail = std::string(" hour ") + kind + " fcst";
    if (step <= 1) return when.find(std::string(" ") + kind + " fcst") != std::string::npos;
    const std::string want = std::to_string(fh - step) + "-" + std::to_string(fh) + tail;
    return when.rfind(want, 0) == 0;
}

}  // namespace sci::models
