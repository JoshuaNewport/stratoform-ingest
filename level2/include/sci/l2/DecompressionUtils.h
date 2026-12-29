/*
 * NEXRAD Decompression Utilities
 * Handles bzip2 and LDM decompression for NEXRAD Level 2 data
 * 
 * Separated from main radar server for modularity and reusability
 */

#pragma once

#include <vector>
#include <cstdint>
#include <string>

namespace sci::l2 {

namespace RadarDecompression {

// ============================================================================
// NEXRAD Level 2 Archive II format constants
// ============================================================================
constexpr int VOLUME_HEADER_SIZE = 24;
constexpr int CTM_HEADER_SIZE = 12;  // Control Transfer Message header
constexpr int CONTROL_WORD_SIZE = 4;  // LDM control word size
constexpr int COMPRESSION_RECORD_SIZE = 12;  // Compression record to skip
constexpr uint32_t NEXRAD_MAGIC = 0x41523256;  // "AR2V"
// Largest decompressed volume accepted. A real one is under ~200 MB; past
// this the input is corrupt or hostile (a compression bomb).
constexpr size_t MAX_DECOMPRESSED_BYTES = size_t(512) * 1024 * 1024;

// ============================================================================
// Decompression Functions
// ============================================================================

/**
 * Automatically detect and decompress NEXRAD data
 * Handles both bzip2 and LDM formats
 * 
 * @param data Input data (may be compressed or uncompressed)
 * @param decompressed Output decompressed data
 * @return true if decompression succeeded (or data was already uncompressed)
 */
bool auto_decompress(const std::vector<uint8_t>& data, 
                     std::vector<uint8_t>& decompressed);

/**
 * Threads used to decompress the bzip2 records of one LDM volume (default 1).
 * Records are independent streams; with more than one thread they are
 * decompressed in parallel and concatenated in order, so the output is the
 * same. Process-wide; values below 1 mean 1.
 */
void set_decompress_threads(unsigned threads);
unsigned decompress_threads();

/**
 * Decompress a run of LDM records ([4-byte control word][bzip2 stream]...)
 * with no volume header in front, as in one chunk of the real-time Level II
 * bucket, appending the messages to `out`. Stops at the first bad record and
 * keeps the complete ones before it. Returns the number of records decoded,
 * or -1 when the output would pass MAX_DECOMPRESSED_BYTES. `records_found`,
 * when given, receives the number of records in the input.
 */
long decompress_ldm_records(const uint8_t* data, size_t size, std::vector<uint8_t>& out,
                            size_t* records_found = nullptr);

}  // namespace RadarDecompression

} // namespace sci::l2
