// RDA writers must report failure when the data cannot be flushed: zlib
// buffers, so on a full disk the error may only show up in gzclose(). Writing
// to /dev/full (every write fails with ENOSPC) must return false, so callers
// never rename a truncated .tmp into place.
#include "sci/l3/ModelRdaWriter.h"
#include "sci/l3/RdaWriter.h"

#include <cassert>
#include <filesystem>
#include <iostream>

using namespace sci::l3;

int main() {
    if (!std::filesystem::exists("/dev/full")) {
        std::cout << "test_rda_writer_full_disk: /dev/full missing, skipped" << std::endl;
        return 0;
    }

    ModelFrame grid;
    grid.station_id = "MRMS";
    grid.product_code = 0;
    grid.product_name = "test_grid";
    grid.timestamp = "20261226_200000";
    grid.nlat = 4;
    grid.nlon = 4;
    grid.lat_spacing = grid.lon_spacing = 0.01f;
    grid.lat_max = 40.0f;
    grid.lat_min = 39.97f;
    grid.lon_min = -100.0f;
    grid.lon_max = -99.97f;
    grid.storage_bits = 8;
    grid.data.assign(16, 100);
    assert(!RdaWriter::Write("/dev/full", grid));

    RadarFrame radar;
    radar.station_id = "KTLX";
    radar.product_code = 153;
    radar.timestamp = "20261226_200000";
    radar.ray_count = 4;
    radar.gate_count = 4;
    radar.gate_spacing = 0.25f;
    radar.storage_bits = 8;
    radar.data.assign(16, 100);
    assert(!RdaWriter::Write("/dev/full", radar));

    FeatureFrame feature;
    feature.station_id = "KTLX";
    feature.product_code = 141;
    feature.timestamp = "20261226_200000";
    assert(!RdaWriter::WriteFeature("/dev/full", feature));

    GridData model;
    model.station_id = "HRRR";
    model.product_name = "t2m";
    model.product_code = 0;
    model.timestamp = "20261226_200000";
    model.nlat = 4;
    model.nlon = 4;
    model.lat_spacing = model.lon_spacing = 0.03f;
    model.values.assign(16, 50.0);
    assert(!ModelRdaWriter::Write("/dev/full", model));

    std::cout << "test_rda_writer_full_disk: OK" << std::endl;
    return 0;
}
