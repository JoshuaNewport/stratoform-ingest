#include "sci/l2/FrameWriter.h"

namespace sci::l2 {

FrameWriteResult write_rda_frames(FrameStorageManager& storage, const RadarFrame& frame,
                                  const std::string& station, const std::string& product,
                                  const std::string& timestamp, bool save_tilts, bool save_volume,
                                  const std::function<bool()>& should_stop) {
    RdaBuildOptions options;
    options.rescans = true;
    return build_rda_grids(frame, product, save_tilts, save_volume, [&](const RdaGrid& g) {
        if (g.volume) {
            return storage.save_volumetric_bitmask(station, product, timestamp, *g.tilts, g.num_rays, g.num_gates,
                                                   g.gate_spacing, g.first_gate, *g.bitmask, *g.values,
                                                   frame.dualpol_meta, true, g.encoding);
        }
        if (!g.rescan_time.empty()) {
            return storage.save_encoded_frame(
                station, product, g.rescan_time, rda_tilt_name(g.tilt),
                encode_rda_payload(g, station, product, g.rescan_time, frame.dualpol_meta), timestamp);
        }
        return storage.save_frame_bitmask(station, product, timestamp, g.tilt, g.num_rays, g.num_gates,
                                          g.gate_spacing, g.first_gate, *g.bitmask, *g.values,
                                          frame.dualpol_meta, true, g.encoding);
    }, should_stop, options);
}

} // namespace sci::l2
