/**
 * VadTable.h - the VAD Wind Profile (product 48, AWIPS NVW) table.
 *
 * NVW's tabular alphanumeric block carries the VAD algorithm output of one
 * volume, one row per height:
 *
 *    ALT      U       V       W    DIR   SPD   RMS     DIV     SRNG    ELEV
 *   100ft    m/s     m/s    cm/s   deg   kts   kts    E-3/s     nm      deg
 *    008    -1.9    12.6     NA    172   025   5.8      NA      5.67    0.3
 *
 * ALT is hundreds of feet above mean sea level. W and DIV are "NA" except on
 * the rows the EVAD (vertical velocity) step produced. The same height can
 * appear twice, once from the fixed-height VAD and once from EVAD; both rows
 * are kept.
 */

#pragma once

#include <string>
#include <vector>

namespace sci::l3 {

struct VadLevel {
    int altitude_ft = 0;      // feet MSL (ALT x 100)
    float u_ms = 0.0f;        // m/s, positive toward east
    float v_ms = 0.0f;        // m/s, positive toward north
    bool has_w = false;
    float w_cms = 0.0f;       // cm/s, only when has_w
    int direction_deg = 0;    // direction the wind blows from, 0-360
    int speed_kt = 0;
    float rms_kt = 0.0f;      // RMS of the VAD fit: higher is less reliable
    bool has_divergence = false;
    float divergence = 0.0f;  // 1e-3 / s, only when has_divergence
    float slant_range_nm = 0.0f;
    float elevation_deg = 0.0f;
};

/// Rows of the VAD table found in `lines` (the product's text lines, as the
/// parser collects them). Lines outside a "VAD Algorithm Output" page, the
/// column headers and rows with a value out of range are skipped.
std::vector<VadLevel> ParseVadTable(const std::vector<std::string>& lines);

} // namespace sci::l3
