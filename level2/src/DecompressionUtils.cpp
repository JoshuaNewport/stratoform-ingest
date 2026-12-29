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
#include <atomic>
#include <cstdlib>
#include <thread>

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
// LDM records: Archive II after the 24-byte volume header is a sequence of
// [4-byte big-endian control word][bzip2 stream] records. Each record is an
// independent bzip2 stream, so records can be decompressed in parallel and
// concatenated in order.
// ============================================================================
struct LdmRecord {
    size_t offset;
    size_t size;
};

std::vector<LdmRecord> scan_ldm_records(const uint8_t* data, size_t size, size_t offset) {
    std::vector<LdmRecord> records;
    while (offset + CONTROL_WORD_SIZE < size) {
        // ICD: "absolute value of the control word must be used for determining the size"
        const int32_t control_word = static_cast<int32_t>(
            (static_cast<uint32_t>(data[offset]) << 24) | (static_cast<uint32_t>(data[offset + 1]) << 16) |
            (static_cast<uint32_t>(data[offset + 2]) << 8) | static_cast<uint32_t>(data[offset + 3]));
        size_t block_size = static_cast<size_t>(std::llabs(static_cast<long long>(control_word)));
        offset += CONTROL_WORD_SIZE;
        if (block_size == 0) break;
        // A size past the end (a cut-short file) uses the remaining bytes.
        if (offset + block_size > size) block_size = size - offset;
        records.push_back({offset, block_size});
        offset += block_size;
    }
    return records;
}

enum class RecordStatus { Ok, Failed, TooBig };

// Decompress one record's bzip2 stream, appending to `out`. On failure `out`
// is left as it was.
RecordStatus decode_record(const uint8_t* in, size_t in_size, std::vector<uint8_t>& out, int record_number) {
    bz_stream stream;
    stream.bzalloc = nullptr;
    stream.bzfree = nullptr;
    stream.opaque = nullptr;
    stream.avail_in = static_cast<unsigned int>(in_size);
    stream.next_in = const_cast<char*>(reinterpret_cast<const char*>(in));

    const size_t out_offset = out.size();
    // Initial output (8x is a typical ratio), capped against corrupt sizes.
    constexpr size_t MAX_BLOCK_INITIAL_ALLOC = 50 * 1024 * 1024;
    const size_t initial_guess = std::min(in_size * 8, MAX_BLOCK_INITIAL_ALLOC);
    if (std::numeric_limits<size_t>::max() - out_offset < initial_guess) return RecordStatus::Failed;
    out.resize(out_offset + initial_guess);
    stream.avail_out = static_cast<unsigned int>(initial_guess);
    stream.next_out = reinterpret_cast<char*>(out.data() + out_offset);

    if (BZ2_bzDecompressInit(&stream, 0, 0) != BZ_OK) {
        out.resize(out_offset);
        return RecordStatus::Failed;
    }
    while (true) {
        const int ret = BZ2_bzDecompress(&stream);
        if (ret == BZ_STREAM_END) {
            const uint64_t total_out = (static_cast<uint64_t>(stream.total_out_hi32) << 32) |
                                       static_cast<uint64_t>(stream.total_out_lo32);
            out.resize(out_offset + total_out);
            BZ2_bzDecompressEnd(&stream);
            return RecordStatus::Ok;
        }
        if (ret != BZ_OK) {
            BZ2_bzDecompressEnd(&stream);
            out.resize(out_offset);
            return RecordStatus::Failed;
        }
        // Input used up with output room left and no stream end: a truncated
        // record (cut-short archive file). libbz2 would keep returning BZ_OK
        // without progress.
        if (stream.avail_in == 0 && stream.avail_out > 0) {
            std::cerr << "[L2] LDM record " << record_number << " truncated (" << in_size
                      << " compressed bytes)" << std::endl;
            BZ2_bzDecompressEnd(&stream);
            out.resize(out_offset);
            return RecordStatus::Failed;
        }
        if (stream.avail_out == 0) {
            if (out.size() >= MAX_DECOMPRESSED_BYTES) {
                std::cerr << "[L2] volume output over " << (MAX_DECOMPRESSED_BYTES >> 20) << " MB; rejected" << std::endl;
                BZ2_bzDecompressEnd(&stream);
                out.resize(out_offset);
                return RecordStatus::TooBig;
            }
            const size_t current_out_size = out.size() - out_offset;
            size_t grow_size = current_out_size >> 1;  // grow 1.5x
            if (grow_size < 4096) grow_size = 4096;
            out.resize(out.size() + grow_size);
            stream.avail_out = static_cast<unsigned int>(grow_size);
            stream.next_out = reinterpret_cast<char*>(out.data() + out_offset + current_out_size);
        }
    }
}

std::atomic<unsigned> g_decompress_threads{1};

// Decompress `records` in order, appending to `out`. Stops at the first record
// that fails and keeps the complete ones before it. Returns the number of
// records decoded, or -1 when the output would pass MAX_DECOMPRESSED_BYTES.
long decode_records(const uint8_t* data, const std::vector<LdmRecord>& records, std::vector<uint8_t>& out) {
    const unsigned threads = std::min<unsigned>(g_decompress_threads.load(),
                                                static_cast<unsigned>(records.size()));
    if (threads <= 1) {
        long count = 0;
        for (const auto& r : records) {
            const RecordStatus st = decode_record(data + r.offset, r.size, out, static_cast<int>(count + 1));
            if (st == RecordStatus::TooBig) return -1;
            if (st != RecordStatus::Ok) break;
            ++count;
        }
        return count;
    }

    // Parallel: each record into its own buffer, then concatenated in order.
    std::vector<std::vector<uint8_t>> parts(records.size());
    std::vector<RecordStatus> status(records.size(), RecordStatus::Failed);
    std::atomic<size_t> next{0};
    std::atomic<size_t> first_bad{records.size()};
    auto worker = [&]() {
        for (;;) {
            const size_t i = next.fetch_add(1);
            // Records after a failed one are never used.
            if (i >= records.size() || i > first_bad.load()) return;
            status[i] = decode_record(data + records[i].offset, records[i].size, parts[i], static_cast<int>(i + 1));
            if (status[i] != RecordStatus::Ok) {
                size_t cur = first_bad.load();
                while (i < cur && !first_bad.compare_exchange_weak(cur, i)) {}
            }
        }
    };
    std::vector<std::thread> pool;
    pool.reserve(threads - 1);
    for (unsigned t = 1; t < threads; ++t) pool.emplace_back(worker);
    worker();
    for (auto& t : pool) t.join();

    size_t total = 0;
    long count = 0;
    for (size_t i = 0; i < records.size(); ++i) {
        if (status[i] == RecordStatus::TooBig) return -1;
        if (status[i] != RecordStatus::Ok) break;
        total += parts[i].size();
        ++count;
    }
    if (out.size() + total > MAX_DECOMPRESSED_BYTES) {
        std::cerr << "[L2] volume output over " << (MAX_DECOMPRESSED_BYTES >> 20) << " MB; rejected" << std::endl;
        return -1;
    }
    out.reserve(out.size() + total);
    for (long i = 0; i < count; ++i) {
        out.insert(out.end(), parts[i].begin(), parts[i].end());
        std::vector<uint8_t>().swap(parts[i]);
    }
    return count;
}

// ============================================================================
// Decompress an LDM-compressed Archive II volume (ICD 2620010)
// ============================================================================
bool decompress_ldm(const std::vector<uint8_t>& data,
                    std::vector<uint8_t>& decompressed) {
    decompressed.clear();
    if (data.size() < VOLUME_HEADER_SIZE) {
        return false;
    }
    const auto records = scan_ldm_records(data.data(), data.size(), VOLUME_HEADER_SIZE);

    // Volume header (24 bytes), then every record's messages.
    decompressed.reserve(data.size() * 8 + VOLUME_HEADER_SIZE);
    decompressed.insert(decompressed.end(), data.begin(), data.begin() + VOLUME_HEADER_SIZE);
    const long count = decode_records(data.data(), records, decompressed);
    if (count < 0) {
        decompressed.resize(VOLUME_HEADER_SIZE);
        return false;
    }
    if (count > 0 && static_cast<size_t>(count) < records.size()) {
        std::cerr << "[L2] keeping " << count << " complete LDM record(s) of " << records.size() << std::endl;
    }
    return count > 0;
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

void set_decompress_threads(unsigned threads) {
    g_decompress_threads.store(std::max(1u, threads));
}

unsigned decompress_threads() {
    return g_decompress_threads.load();
}

long decompress_ldm_records(const uint8_t* data, size_t size, std::vector<uint8_t>& out,
                            size_t* records_found) {
    if (records_found) *records_found = 0;
    if (data == nullptr || size <= CONTROL_WORD_SIZE) return 0;
    const auto records = scan_ldm_records(data, size, 0);
    if (records_found) *records_found = records.size();
    return decode_records(data, records, out);
}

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
