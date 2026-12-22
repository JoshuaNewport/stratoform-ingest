/**
 * ModelsProcessor.h - NWP model runs (HRRR, GFS, RRFS, GEFS) -> .RDA grid
 * frames.
 *
 * Fetches the wanted fields of every forecast hour of each model's newest
 * runs (byte ranges found through the .idx inventory, from the model's NOAA
 * Open Data bucket with NOMADS as fallback), derives the display products,
 * maps them onto a regular latitude/longitude grid and writes one Cartesian
 * ("f":"g") .RDA frame per product and hour under the model's pseudo-station
 * ("HRRR", "GFS", "RRFS", "GEFS"). No GRIB is kept on disk.
 */

#pragma once

namespace sci::models {

/// Parses the command line and runs the processor; returns the process exit
/// status. This is the whole of stratoform-models's main().
int run(int argc, char** argv);

} // namespace sci::models
