/**
 * ModelsProcessor.h - NWP model runs (HRRR) -> .RDA grid frames.
 *
 * Fetches the wanted fields of every forecast hour of the newest HRRR runs
 * (byte ranges found through the .idx inventory, from the NOAA HRRR bucket
 * with NOMADS as fallback), derives the display products, reprojects them
 * from the model's Lambert grid onto a regular latitude/longitude grid and
 * writes one Cartesian ("f":"g") .RDA frame per product and hour under the
 * pseudo-station "HRRR". No GRIB is kept on disk.
 */

#pragma once

namespace sci::models {

/// Parses the command line and runs the processor; returns the process exit
/// status. This is the whole of stratoform-models's main().
int run(int argc, char** argv);

} // namespace sci::models
