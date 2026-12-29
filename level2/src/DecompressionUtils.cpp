/*
 * NEXRAD Decompression Utilities Implementation
 * Separated from main radar server for modularity
 */

#include "sci/l2/DecompressionUtils.h"
#include <bzlib.h>
#include <zlib.h>
#include <iostream>
#include <cstring>
#include <limits>
#include <algorithm>

namespace sci::l2 {

namespace RadarDecompression {

namespace {

// Enable verbose logging for decompression
constexpr bool VERBOSE_LOGGING = false;

// ============================================================================
// Decompress bzip2 data (ULTRA-OPTIMIZED - TARGET: <100ms)
// ============================================================================
bool decompress_bz2_raw(const uint8_t* data, size_t size, 
                        std::vector<uint8_t>& decompressed) {
    decompressed.clear();
    if (size == 0) return false;
    
    // Safety Check: Avoid extreme pre-allocation if size is massive
    // Typical NEXRAD bz2 compression ratio is ~8-10x
    // Limit initial guess to 100MB to avoid OOM on corrupt headers
    constexpr size_t MAX_INITIAL_ALLOC = 100 * 1024 * 1024;
    size_t initial_guess = std::min(size * 8, MAX_INITIAL_ALLOC);
    decompressed.resize(initial_guess);
    
    bz_stream stream;
    stream.bzalloc = nullptr;
    stream.bzfree = nullptr;
    stream.opaque = nullptr;
    stream.avail_in = size;
    stream.next_in = const_cast<char*>(reinterpret_cast<const char*>(data));
    stream.avail_out = decompressed.size();
    stream.next_out = reinterpret_cast<char*>(decompressed.data());
    
    // OPTIMIZATION 2: Use small=0 for maximum speed (uses more memory but faster)
    int ret = BZ2_bzDecompressInit(&stream, 0, 0);
    if (ret != BZ_OK) {
        decompressed.clear();
        return false;
    }
    
    while (true) {
        ret = BZ2_bzDecompress(&stream);
        
        if (ret == BZ_STREAM_END) {
            // Handle 32-bit wrap-around for total_out
            uint64_t total_out = (static_cast<uint64_t>(stream.total_out_hi32) << 32) | 
                                 static_cast<uint64_t>(stream.total_out_lo32);
            decompressed.resize(total_out);
            BZ2_bzDecompressEnd(&stream);
            return true;
        }
        
        if (ret != BZ_OK) {
            BZ2_bzDecompressEnd(&stream);
            decompressed.clear();
            return false;
        }

        // All input used, room left for output and no stream end: the
        // stream is truncated. libbz2 keeps returning BZ_OK without progress
        // here, so without this check the loop never ends.
        if (stream.avail_in == 0 && stream.avail_out > 0) {
            std::cerr << "[L2] bzip2 stream truncated after " << size << " input bytes" << std::endl;
            BZ2_bzDecompressEnd(&stream);
            decompressed.clear();
            return false;
        }
        
        // OPTIMIZATION 4: Grow by 1.5x for fewer reallocations while reducing memory waste
        if (stream.avail_out == 0) {
            size_t old_size = decompressed.size();
            if (old_size >= MAX_DECOMPRESSED_BYTES) {
                std::cerr << "[L2] bzip2 output over " << (MAX_DECOMPRESSED_BYTES >> 20) << " MB; rejected" << std::endl;
                BZ2_bzDecompressEnd(&stream);
                decompressed.clear();
                return false;
            }
            size_t grow_size = old_size >> 1;  // 0.5x = 1.5x total
            if (grow_size < 4096) grow_size = 4096; // Minimum growth
            
            decompressed.resize(old_size + grow_size);
            stream.avail_out = grow_size;
            stream.next_out = reinterpret_cast<char*>(decompressed.data() + old_size);
        }
    }
}

bool decompress_bz2(const std::vector<uint8_t>& compressed, 
                    std::vector<uint8_t>& decompressed) {
    return decompress_bz2_raw(compressed.data(), compressed.size(), decompressed);
}

// ============================================================================
// Decompress LDM compressed NEXRAD file (ICD-COMPLIANT & OPTIMIZED)
// ============================================================================
bool decompress_ldm(const std::vector<uint8_t>& data, 
                    std::vector<uint8_t>& decompressed) {
    decompressed.clear();
    
    if (data.size() < VOLUME_HEADER_SIZE) {
        return false;
    }
    
    // Pre-allocate with better estimate (8x typical compression ratio)
    decompressed.reserve(data.size() * 8 + VOLUME_HEADER_SIZE);
    
    // 1. Copy Volume Header (24 bytes)
    decompressed.insert(decompressed.end(), data.begin(), data.begin() + VOLUME_HEADER_SIZE);
    
    size_t offset = VOLUME_HEADER_SIZE;
    int stream_count = 0;
    
    // 2. Process LDM Compressed Records
    // Each record: 4-byte big-endian control word + compressed block
    while (offset + CONTROL_WORD_SIZE < data.size()) {
        // Read 4-byte big-endian signed binary control word
        int32_t control_word = 0;
        control_word |= static_cast<int32_t>(data[offset]) << 24;
        control_word |= static_cast<int32_t>(data[offset + 1]) << 16;
        control_word |= static_cast<int32_t>(data[offset + 2]) << 8;
        control_word |= static_cast<int32_t>(data[offset + 3]);
        
        // ICD: "absolute value of the control word must be used for determining the size"
        size_t block_size = std::abs(control_word);
        offset += CONTROL_WORD_SIZE;
        
        if (block_size == 0) break;
        if (offset + block_size > data.size()) {
            // Safety check: if block size is invalid, try to use remaining data
            block_size = data.size() - offset;
        }

        bz_stream stream;
        stream.bzalloc = nullptr;
        stream.bzfree = nullptr;
        stream.opaque = nullptr;
        stream.avail_in = block_size;
        stream.next_in = const_cast<char*>(reinterpret_cast<const char*>(data.data() + offset));
        
        // Initial output buffer size (8x estimate)
        size_t out_offset = decompressed.size();
        
        // Safety Check: Avoid extreme pre-allocation
        constexpr size_t MAX_BLOCK_INITIAL_ALLOC = 50 * 1024 * 1024;
        size_t block_initial_guess = std::min(block_size * 8, MAX_BLOCK_INITIAL_ALLOC);
        
        // Check for overflow before resize
        if (std::numeric_limits<size_t>::max() - out_offset < block_initial_guess) {
            return false; // Total size overflow
        }
        
        decompressed.resize(out_offset + block_initial_guess);
        stream.avail_out = block_initial_guess;
        stream.next_out = reinterpret_cast<char*>(decompressed.data() + out_offset);
        
        int ret = BZ2_bzDecompressInit(&stream, 0, 0);
        if (ret != BZ_OK) {
            decompressed.resize(out_offset);
            break; 
        }
        
        bool stream_ok = false;
        while (true) {
            ret = BZ2_bzDecompress(&stream);
            
            if (ret == BZ_STREAM_END) {
                // Handle 32-bit wrap-around for total_out in current block
                uint64_t total_out = (static_cast<uint64_t>(stream.total_out_hi32) << 32) | 
                                     static_cast<uint64_t>(stream.total_out_lo32);
                decompressed.resize(out_offset + total_out);
                BZ2_bzDecompressEnd(&stream);
                stream_count++;
                stream_ok = true;
                break;
            }
            
            if (ret != BZ_OK) {
                BZ2_bzDecompressEnd(&stream);
                decompressed.resize(out_offset);
                break;
            }

            // Block input used up with output room left and no stream end:
            // a truncated record (cut-short archive file). Drop the partial
            // block and keep the complete records before it.
            if (stream.avail_in == 0 && stream.avail_out > 0) {
                std::cerr << "[L2] LDM record " << stream_count + 1 << " truncated (" << block_size
                          << " compressed bytes); keeping " << stream_count << " complete record(s)"
                          << std::endl;
                BZ2_bzDecompressEnd(&stream);
                decompressed.resize(out_offset);
                break;
            }
            
            // Grow output buffer if needed (1.5x)
            if (stream.avail_out == 0) {
                size_t current_out_size = decompressed.size() - out_offset;
                
                if (decompressed.size() >= MAX_DECOMPRESSED_BYTES) {
                    std::cerr << "[L2] volume output over " << (MAX_DECOMPRESSED_BYTES >> 20) << " MB; rejected" << std::endl;
                    BZ2_bzDecompressEnd(&stream);
                    decompressed.resize(out_offset);
                    return false;
                }
                
                size_t grow_size = current_out_size >> 1;
                if (grow_size < 4096) grow_size = 4096;
                
                decompressed.resize(decompressed.size() + grow_size);
                stream.avail_out = grow_size;
                stream.next_out = reinterpret_cast<char*>(decompressed.data() + out_offset + current_out_size);
            }
        }
        
        if (!stream_ok) break;
        
        // Move to next record
        offset += block_size;
    }
    
    if (VERBOSE_LOGGING) {
        // Silenced decompressed LDM blocks log
    }
    
    return stream_count > 0;
}

} // anonymous namespace

// ============================================================================
// Auto-detect and decompress NEXRAD data
// ============================================================================
namespace {

// Whole-file gzip, as the archive bucket stores older volumes (*.gz).
bool gunzip(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    constexpr size_t kMaxOut = MAX_DECOMPRESSED_BYTES;
    z_stream zs{};
    if (inflateInit2(&zs, 15 + 32) != Z_OK) return false;
    out.clear();
    out.resize(std::max<size_t>(in.size() * 4, 1 << 20));
    zs.next_in = const_cast<Bytef*>(in.data());
    zs.avail_in = static_cast<uInt>(in.size());
    int rc = Z_OK;
    while (rc == Z_OK) {
        if (zs.total_out == out.size()) {
            if (out.size() >= kMaxOut) break;
            out.resize(std::min(out.size() * 2, kMaxOut));
        }
        zs.next_out = out.data() + zs.total_out;
        zs.avail_out = static_cast<uInt>(out.size() - zs.total_out);
        rc = inflate(&zs, Z_NO_FLUSH);
    }
    out.resize(zs.total_out);
    inflateEnd(&zs);
    if (rc != Z_STREAM_END && out.size() >= kMaxOut)
        std::cerr << "[L2] gzip output over " << (kMaxOut >> 20) << " MB; rejected" << std::endl;
    return rc == Z_STREAM_END;
}

bool is_archive2_header(const std::vector<uint8_t>& data) {
    return data.size() >= VOLUME_HEADER_SIZE &&
           (std::memcmp(data.data(), "ARCHIVE2", 8) == 0 || std::memcmp(data.data(), "AR2V", 4) == 0);
}

}  // namespace

bool auto_decompress(const std::vector<uint8_t>& data, 
                     std::vector<uint8_t>& decompressed) {
    if (data.empty()) {
        decompressed.clear();
        return false;
    }

    if (data.size() > 2 && data[0] == 0x1f && data[1] == 0x8b) {
        std::vector<uint8_t> inflated;
        if (!gunzip(data, inflated) || inflated.empty()) return false;
        return auto_decompress(inflated, decompressed);
    }
    
    // Check if data is bzip2 compressed (starts with "BZ")
    if (data.size() > 2 && data[0] == 'B' && data[1] == 'Z') {
        return decompress_bz2(data, decompressed);
    }
    
    // Check for LDM compressed format
    if (data.size() >= VOLUME_HEADER_SIZE + CONTROL_WORD_SIZE) {
        // LDM format typically has AR2V magic or specific headers
        if (!decompress_ldm(data, decompressed)) {
            // FALLBACK: If LDM decompressor fails, it might be a single bzip2 stream 
            // following the VolumeHeader. Skip the VolumeHeader and try raw bzip2.
            if (data.size() > VOLUME_HEADER_SIZE + 2 && 
                data[VOLUME_HEADER_SIZE] == 'B' && data[VOLUME_HEADER_SIZE+1] == 'Z') {
                return decompress_bz2_raw(data.data() + VOLUME_HEADER_SIZE, 
                                          data.size() - VOLUME_HEADER_SIZE, 
                                          decompressed);
            }
            
            // Try treating as raw bzip2 even if not starting with BZ or after VolumeHeader
            if (decompress_bz2(data, decompressed)) return true;

            // Older volumes (before about 2008, and the gzipped files in the
            // archive) hold uncompressed records after the volume header.
            // A volume whose first record is bzip2 ("BZh" after the 4-byte
            // control word) is compressed and failed above: never pass it on
            // as raw bytes.
            const bool first_record_bzip2 =
                data.size() >= VOLUME_HEADER_SIZE + CONTROL_WORD_SIZE + 3 &&
                std::memcmp(data.data() + VOLUME_HEADER_SIZE + CONTROL_WORD_SIZE, "BZh", 3) == 0;
            if (is_archive2_header(data) && !first_record_bzip2) {
                decompressed = data;
                return true;
            }
            return false;
        }
        return true;
    }
    
    // Data might already be uncompressed - copy it
    decompressed = data;
    return true;
}

}  // namespace RadarDecompression

} // namespace sci::l2
