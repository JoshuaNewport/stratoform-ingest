#include "sci/l2/FrameWriter.h"

namespace sci::l2 {

FrameWriteResult write_rda_frames(FrameStorageManager& storage, const RadarFrame& frame,
                                  const std::string& station, const std::string& product,
                                  const std::string& timestamp, bool save_tilts, bool save_volume,
                                  const std::function<bool()>& should_stop) {
    return build_rda_grids(frame, product, save_tilts, save_volume, [&](const RdaGrid& g) {
        if (g.volume) {
            return storage.save_volumetric_bitmask(station, product, timestamp, *g.tilts, g.num_rays, g.num_gates,
                                                   g.gate_spacing, g.first_gate, *g.bitmask, *g.values,
                                                   frame.dualpol_meta, false, g.encoding);
        }
        return storage.save_frame_bitmask(station, product, timestamp, g.tilt, g.num_rays, g.num_gates,
                                          g.gate_spacing, g.first_gate, *g.bitmask, *g.values,
                                          frame.dualpol_meta, false, g.encoding);
    }, should_stop);
}

} // namespace sci::l2
