/**
 * FrameStorageManager.cpp - Implementation
 */

#include "sci/l2/FrameStorageManager.h"
#include "sci/core/Retention.h"
#include "sci/core/AtomicFile.h"
#include "sci/core/DataRoot.h"
#include "sci/core/ZlibUtils.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <unordered_map>
#include <cstring>
#include <mutex>

namespace sci::l2 {

namespace {
    constexpr bool VERBOSE_LOGGING = false;

    void log_info(const std::string& msg) {
        if (VERBOSE_LOGGING) std::cout << "ℹ️  " << msg << std::endl;
    }

    void log_error(const std::string& msg) {
        std::cerr << "❌ " << msg << std::endl;
    }
}

FrameStorageManager::FrameStorageManager(const std::string& base_path)
    : base_path_(base_path) {
    ensure_directory_exists(base_path_);
    
    // Initialize SQLite database
    std::string db_path = base_path_ + "/index.db";
    db_ = std::make_unique<SQLiteDatabase>(db_path);

    // Initial scan to populate statistics
    size_t usage = 0;
    int count = 0;
    if (fs::exists(base_path_)) {
        for (const auto& entry : fs::recursive_directory_iterator(base_path_)) {
            if (entry.is_regular_file()) {
                usage += entry.file_size();
                if (entry.path().extension() == ".RDA") {
                    count++;
                }
            }
        }
    }
    total_disk_usage_.store(usage);
    total_frame_count_.store(count);
    
    async_storage_stop_.store(false);
    async_storage_running_.store(true);
    storage_thread_ = std::thread([this]() { this->async_storage_loop(); });
}

FrameStorageManager::~FrameStorageManager() {
    shutdown_async_storage();
}

void FrameStorageManager::enqueue_async_write(AsyncWriteTask&& task) {
    {
        std::unique_lock<std::mutex> lock(write_queue_mutex_);
        write_queue_full_cv_.wait(lock, [this]() {
            return write_queue_.size() < MAX_WRITE_QUEUE_SIZE || async_storage_stop_.load();
        });
        
        if (async_storage_stop_.load()) return;
        
        write_queue_.push(std::move(task));
    }
    write_queue_cv_.notify_one();
}

void FrameStorageManager::shutdown_async_storage() {
    if (!async_storage_running_.load()) return;
    
    {
        std::lock_guard<std::mutex> lock(write_queue_mutex_);
        async_storage_stop_.store(true);
        while (!write_queue_.empty()) {
            write_queue_.pop();
        }
    }
    write_queue_cv_.notify_all();
    write_queue_full_cv_.notify_all();
    
    if (storage_thread_.joinable()) {
        storage_thread_.join();
    }
    
    async_storage_running_.store(false);
}

void FrameStorageManager::async_storage_loop() {
    while (true) {
        AsyncWriteTask task;
        {
            std::unique_lock<std::mutex> lock(write_queue_mutex_);
            write_queue_cv_.wait(lock, [this]() {
                return async_storage_stop_.load() || !write_queue_.empty();
            });
            
            if (async_storage_stop_.load() && write_queue_.empty()) {
                break;
            }
            
            if (!write_queue_.empty()) {
                task = std::move(write_queue_.front());
                write_queue_.pop();
                write_queue_full_cv_.notify_one();
            } else {
                continue;
            }
        }
        
        process_write_task(task);
    }
}

void FrameStorageManager::process_write_task(const AsyncWriteTask& task) {
    try {
        switch (task.type) {
            case AsyncWriteTask::BITMASK:
                save_frame_bitmask(task.station, task.product, task.timestamp, task.tilt,
                                  task.num_rays, task.num_gates, task.gate_spacing, task.first_gate,
                                  task.bitmask, task.values, task.dualpol_meta, true, task.encoding);
                break;
            case AsyncWriteTask::VOLUMETRIC_BITMASK:
                save_volumetric_bitmask(task.station, task.product, task.timestamp,
                                       task.tilts, task.num_rays, task.num_gates,
                                       task.gate_spacing, task.first_gate,
                                       task.bitmask, task.values, task.dualpol_meta, true, task.encoding);
                break;
        }
    } catch (const std::exception& e) {
        log_error("Error processing async write task: " + std::string(e.what()));
    }
}

bool FrameStorageManager::ensure_directory_exists(const std::string& path) const {
    try {
        if (!fs::exists(path)) {
            fs::create_directories(path);
        }
        return fs::is_directory(path);
    } catch (const std::exception& e) {
        log_error("Failed to create directory " + path + ": " + e.what());
        return false;
    }
}

std::string FrameStorageManager::format_filename(const std::string& timestamp, float tilt) const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1) << tilt << ".RDA";
    return oss.str();
}

std::string FrameStorageManager::get_frame_path(const std::string& station, const std::string& product, const std::string& timestamp, float tilt) const {
    std::ostringstream oss;
    oss << base_path_ << "/" << station << "/" << product << "/" << timestamp << "/" << format_filename(timestamp, tilt);
    return oss.str();
}

bool FrameStorageManager::save_frame_bitmask(const std::string& station, const std::string& product, const std::string& timestamp, float tilt, uint16_t num_rays, uint16_t num_gates, float gate_spacing, float first_gate, const std::vector<uint8_t>& bitmask, const std::vector<uint8_t>& values, const RadarFrame::DualPolMetadata& dualpol_meta, bool auto_update_index, const ValueEncoding& encoding) {
    std::string dir = base_path_ + "/" + station + "/" + product + "/" + timestamp;
    if (!ensure_directory_exists(dir)) return false;
    
    RdaGrid grid;
    grid.tilt = tilt;
    grid.num_rays = num_rays;
    grid.num_gates = num_gates;
    grid.gate_spacing = gate_spacing;
    grid.first_gate = first_gate;
    grid.bitmask = &bitmask;
    grid.values = &values;
    grid.encoding = encoding;
    const std::vector<uint8_t> uncompressed = encode_rda_payload(grid, station, product, timestamp, dualpol_meta);

    auto compressed = sci::core::ZlibUtils::gzip_compress(uncompressed.data(), uncompressed.size(),
                                                         gzip_level_.load());
    if (compressed.empty()) return false;
    
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1) << tilt << ".RDA";
    std::string file_path = dir + "/" + oss.str();
    
    bool existed = fs::exists(file_path);
    size_t old_size = existed ? fs::file_size(file_path) : 0;
    
    // Publish via temp file + rename so readers never see a partial frame.
    std::string write_error;
    if (!sci::core::atomic_write_file(file_path, compressed.data(), compressed.size(), &write_error)) {
        log_error("Failed to write " + file_path + ": " + write_error);
        return false;
    }
    
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        if (!existed) {
            total_frame_count_++;
        }
        total_disk_usage_ += (compressed.size() - old_size);
    }
    
    if (auto_update_index) {
        db_->insert_frame("levelii_frames", station, 0, product, timestamp, oss.str());
    }
    return true;
}

bool FrameStorageManager::save_encoded_frame(const std::string& station, const std::string& product,
                                             const std::string& timestamp, const std::string& name,
                                             const std::vector<uint8_t>& payload, const std::string& rescan_of) {
    const std::string dir = base_path_ + "/" + station + "/" + product + "/" + timestamp;
    if (!ensure_directory_exists(dir)) return false;
    const auto compressed = sci::core::ZlibUtils::gzip_compress(payload.data(), payload.size(), gzip_level_.load());
    if (compressed.empty()) return false;
    const std::string filename = name + ".RDA";
    const std::string file_path = dir + "/" + filename;
    // Indexed first: cleanup counts a folder it does not know as a rescan
    // as a scan of its own.
    if (!rescan_of.empty() && !db_->insert_rescan(station, product, timestamp, filename, rescan_of)) return false;
    std::error_code ec;
    const bool existed = fs::exists(file_path, ec);
    const size_t old_size = existed ? static_cast<size_t>(fs::file_size(file_path, ec)) : 0;
    std::string write_error;
    if (!sci::core::atomic_write_file(file_path, compressed.data(), compressed.size(), &write_error)) {
        log_error("Failed to write " + file_path + ": " + write_error);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        if (!existed) total_frame_count_++;
        total_disk_usage_ += (compressed.size() - old_size);
    }
    if (rescan_of.empty()) db_->insert_frame("levelii_frames", station, 0, product, timestamp, filename);
    return true;
}

bool FrameStorageManager::remove_frame_file(const std::string& station, const std::string& product,
                                            const std::string& timestamp, const std::string& name) {
    const std::string filename = name + ".RDA";
    const std::string file_path = base_path_ + "/" + station + "/" + product + "/" + timestamp + "/" + filename;
    db_->delete_record("levelii_frames", station, product, timestamp, filename);
    db_->delete_record("levelii_rescans", station, product, timestamp, filename);
    std::error_code ec;
    const size_t old_size = fs::exists(file_path, ec) ? static_cast<size_t>(fs::file_size(file_path, ec)) : 0;
    if (!fs::remove(file_path, ec)) return false;
    // An empty folder would count as a scan in cleanup_old_frames().
    fs::remove(fs::path(file_path).parent_path(), ec);
    std::lock_guard<std::mutex> lock(stats_mutex_);
    total_frame_count_--;
    total_disk_usage_ -= std::min<size_t>(old_size, total_disk_usage_.load());
    return true;
}

bool FrameStorageManager::has_frame_file(const std::string& station, const std::string& product,
                                         const std::string& timestamp, const std::string& name) const {
    std::error_code ec;
    return fs::exists(base_path_ + "/" + station + "/" + product + "/" + timestamp + "/" + name + ".RDA", ec);
}

bool FrameStorageManager::load_frame_bitmask(const std::string& station, const std::string& product, const std::string& timestamp, float tilt, CompressedFrameData& out_data) const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1) << tilt << ".RDA";
    std::string file_path = base_path_ + "/" + station + "/" + product + "/" + timestamp + "/" + oss.str();
    
    if (!fs::exists(file_path)) return false;
    
    std::ifstream file(file_path, std::ios::binary);
    if (!file) return false;
    
    file.seekg(0, std::ios::end);
    size_t compressed_size = file.tellg();
    file.seekg(0, std::ios::beg);
    
    std::vector<uint8_t> compressed(compressed_size);
    file.read(reinterpret_cast<char*>(compressed.data()), compressed_size);
    file.close();
    
    auto decompressed = sci::core::ZlibUtils::gzip_decompress(compressed.data(), compressed.size());
    if (decompressed.size() < 4) return false;
    
    uint32_t metadata_size;
    std::memcpy(&metadata_size, decompressed.data(), 4);
    if (4 + metadata_size > decompressed.size()) return false;
    
    try {
        std::string metadata_str(reinterpret_cast<const char*>(decompressed.data() + 4), metadata_size);
        out_data.metadata = json::parse(metadata_str);
        out_data.binary_data.assign(decompressed.begin() + 4 + metadata_size, decompressed.end());
    } catch (const std::exception& e) {
        log_error("Failed to parse bitmask metadata in " + file_path + ": " + e.what());
        return false;
    }
    
    return true;
}

bool FrameStorageManager::load_volumetric_bitmask(const std::string& station, const std::string& product, const std::string& timestamp, CompressedFrameData& out_data) const {
    std::string file_path = base_path_ + "/" + station + "/" + product + "/" + timestamp + "/volumetric.RDA";
    
    if (!fs::exists(file_path)) return false;
    
    std::ifstream file(file_path, std::ios::binary);
    if (!file) return false;
    
    file.seekg(0, std::ios::end);
    size_t compressed_size = file.tellg();
    file.seekg(0, std::ios::beg);
    
    std::vector<uint8_t> compressed(compressed_size);
    file.read(reinterpret_cast<char*>(compressed.data()), compressed_size);
    file.close();
    
    auto decompressed = sci::core::ZlibUtils::gzip_decompress(compressed.data(), compressed.size());
    if (decompressed.size() < 4) return false;
    
    uint32_t metadata_size;
    std::memcpy(&metadata_size, decompressed.data(), 4);
    if (4 + metadata_size > decompressed.size()) return false;
    
    try {
        std::string metadata_str(reinterpret_cast<const char*>(decompressed.data() + 4), metadata_size);
        out_data.metadata = json::parse(metadata_str);
        out_data.binary_data.assign(decompressed.begin() + 4 + metadata_size, decompressed.end());
    } catch (const std::exception& e) {
        log_error("Failed to parse volumetric bitmask metadata in " + file_path + ": " + e.what());
        return false;
    }
    
    return true;
}

bool FrameStorageManager::save_volumetric_bitmask(const std::string& station, const std::string& product, const std::string& timestamp, const std::vector<float>& tilts, uint16_t num_rays, uint16_t num_gates, float gate_spacing, float first_gate, const std::vector<uint8_t>& bitmask, const std::vector<uint8_t>& values, const RadarFrame::DualPolMetadata& dualpol_meta, bool auto_update_index, const ValueEncoding& encoding) {
    std::string dir = base_path_ + "/" + station + "/" + product + "/" + timestamp;
    if (!ensure_directory_exists(dir)) return false;
    
    RdaGrid grid;
    grid.volume = true;
    grid.tilts = &tilts;
    grid.num_rays = num_rays;
    grid.num_gates = num_gates;
    grid.gate_spacing = gate_spacing;
    grid.first_gate = first_gate;
    grid.bitmask = &bitmask;
    grid.values = &values;
    grid.encoding = encoding;
    const std::vector<uint8_t> uncompressed = encode_rda_payload(grid, station, product, timestamp, dualpol_meta);

    auto compressed = sci::core::ZlibUtils::gzip_compress(uncompressed.data(), uncompressed.size(),
                                                         gzip_level_.load());
    if (compressed.empty()) return false;
    
    std::string file_path = dir + "/volumetric.RDA";
    
    bool existed = fs::exists(file_path);
    size_t old_size = existed ? fs::file_size(file_path) : 0;
    
    // Publish via temp file + rename so readers never see a partial frame.
    std::string write_error;
    if (!sci::core::atomic_write_file(file_path, compressed.data(), compressed.size(), &write_error)) {
        log_error("Failed to write " + file_path + ": " + write_error);
        return false;
    }
    
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        if (!existed) {
            total_frame_count_++;
        }
        total_disk_usage_ += (compressed.size() - old_size);
    }
    
    if (auto_update_index) {
        db_->insert_frame("levelii_frames", station, 0, product, timestamp, "volumetric.RDA");
    }
    return true;
}

void FrameStorageManager::update_index(const std::string& station, const std::string& product) {
    // Scan directory and update SQLite for any missing entries
    std::string product_dir = base_path_ + "/" + station + "/" + product;
    if (!fs::exists(product_dir)) return;

    for (const auto& ts_entry : fs::directory_iterator(product_dir)) {
        if (!ts_entry.is_directory()) continue;
        std::string timestamp = ts_entry.path().filename().string();
        for (const auto& file_entry : fs::directory_iterator(ts_entry)) {
            if (file_entry.is_regular_file() && file_entry.path().extension() == ".RDA") {
                db_->insert_frame("levelii_frames", station, 0, product, timestamp, file_entry.path().filename().string());
            }
        }
    }
}

json FrameStorageManager::get_index(const std::string& station, const std::string& product) const {
    std::string sql = "SELECT timestamp as t, filename as f FROM levelii_frames "
                      "WHERE station = '" + station + "' AND product_name = '" + product + "' "
                      "ORDER BY timestamp DESC;";
    
    json frames_array = db_->query(sql);
    
    // Transform to expected format: { "f": [ { "t": timestamp, "e": tilt }, ... ] }
    // Note: Level II tilt is usually derived from filename or stored separately.
    // In current schema we store filename. We can parse tilt from filename if needed.
    
    json result_frames = json::array();
    for (const auto& f : frames_array) {
        float tilt = 0.0f;
        try {
            std::string filename = f["f"];
            if (filename != "volumetric.RDA") {
                tilt = std::stof(filename.substr(0, filename.find(".RDA")));
            }
        } catch (...) {}
        result_frames.push_back({{"t", f["t"]}, {"e", tilt}});
    }

    json index = {
        {"s", station}, {"p", product}, 
        {"u", std::chrono::system_clock::now().time_since_epoch().count()},
        {"c", result_frames.size()}, {"f", result_frames}
    };
    
    return index;
}

std::vector<FrameStorageManager::FrameMetadata> FrameStorageManager::list_frames(const std::string& station, const std::string& product) const {
    std::string sql = "SELECT * FROM levelii_frames WHERE station = '" + station + "' AND product_name = '" + product + "' ORDER BY timestamp DESC;";
    json rows = db_->query(sql);
    
    std::vector<FrameMetadata> frames;
    for (const auto& row : rows) {
        FrameMetadata meta;
        meta.station = row["station"];
        meta.product = row["product_name"];
        meta.timestamp = row["timestamp"];
        std::string filename = row["filename"];
        try {
            if (filename != "volumetric.RDA") {
                meta.tilt = std::stof(filename.substr(0, filename.find(".RDA")));
            } else {
                meta.tilt = 0.0f;
            }
        } catch (...) { meta.tilt = 0.0f; }
        
        meta.file_path = base_path_ + "/" + meta.station + "/" + meta.product + "/" + meta.timestamp + "/" + filename;
        
        std::error_code ec;
        meta.file_size = fs::exists(meta.file_path, ec) ? fs::file_size(meta.file_path, ec) : 0;
        
        frames.push_back(meta);
    }
    return frames;
}

bool FrameStorageManager::has_timestamp_product(const std::string& station, const std::string& product, const std::string& timestamp) const {
    std::string sql = "SELECT 1 FROM levelii_frames WHERE station = '" + station + 
                      "' AND product_name = '" + product + "' AND timestamp = '" + timestamp + "' LIMIT 1;";
    json results = db_->query(sql);
    return !results.empty();
}

void FrameStorageManager::cleanup_old_frames(int max_frames_per_station, int max_age_hours) {
    if (!fs::exists(base_path_) || max_frames_per_station <= 0) return;
    const std::string cutoff = sci::core::age_cutoff_stamp(max_age_hours);
    size_t removed_total = 0;
    size_t removed_bytes = 0;

    for (const auto& station_entry : fs::directory_iterator(base_path_)) {
        if (!station_entry.is_directory()) continue;
        // Never walk into another daemon's data directory.
        if (sci::core::is_data_root(station_entry.path())) continue;
        const std::string station = station_entry.path().filename().string();

        std::unordered_map<std::string, std::vector<std::string>> products;
        for (const auto& prod_entry : fs::directory_iterator(station_entry)) {
            if (!prod_entry.is_directory()) continue;
            for (const auto& ts_entry : fs::directory_iterator(prod_entry)) {
                if (ts_entry.is_directory()) products[prod_entry.path().filename().string()].push_back(ts_entry.path().filename().string());
            }
        }

        // product/timestamp of each low rescan -> the scan it is from.
        std::unordered_map<std::string, std::string> rescans;
        for (const auto& row : db_->query("SELECT DISTINCT product_name, timestamp, scan FROM levelii_rescans "
                                          "WHERE station = '" + station + "';")) {
            rescans[row["product_name"].get<std::string>() + "/" + row["timestamp"].get<std::string>()] =
                row["scan"].get<std::string>();
        }

        for (auto& [prod, timestamps] : products) {
            // Newest first, a rescan right after its scan.
            auto scan_of = [&, product = prod](const std::string& ts) -> const std::string& {
                const auto it = rescans.find(product + "/" + ts);
                return it == rescans.end() ? ts : it->second;
            };
            std::sort(timestamps.begin(), timestamps.end(), [&](const std::string& a, const std::string& b) {
                const std::string& sa = scan_of(a);
                const std::string& sb = scan_of(b);
                return sa != sb ? sa > sb : a < b;
            });
            size_t scans = 0;
            std::string scan;
            for (const std::string& ts : timestamps) {
                if (scan_of(ts) != scan) {
                    scan = scan_of(ts);
                    ++scans;
                }
                const bool tooMany = scans > static_cast<size_t>(max_frames_per_station);
                const bool tooOld = !cutoff.empty() && sci::core::is_frame_stamp(ts) && ts < cutoff;
                if (!tooMany && !tooOld) continue;
                const fs::path ts_dir = station_entry.path() / prod / ts;
                size_t removed_usage = 0;
                int removed_count = 0;
                std::error_code ec;
                for (const auto& entry : fs::recursive_directory_iterator(ts_dir, ec)) {
                    std::error_code ec2;
                    if (entry.is_regular_file(ec2)) {
                        removed_usage += entry.file_size(ec2);
                        if (entry.path().extension() == ".RDA") removed_count++;
                    }
                }
                fs::remove_all(ts_dir, ec);
                db_->delete_frame("levelii_frames", station, prod, ts);
                db_->delete_frame("levelii_rescans", station, prod, ts);
                {
                    std::lock_guard<std::mutex> lock(stats_mutex_);
                    total_disk_usage_ -= removed_usage;
                    total_frame_count_ -= removed_count;
                }
                ++removed_total;
                removed_bytes += removed_usage;
            }
            std::error_code ec;
            const fs::path prod_dir = station_entry.path() / prod;
            if (fs::is_empty(prod_dir, ec)) fs::remove(prod_dir, ec);
        }

        // Remove the station directory once no frames are left in it.
        bool has_dirs = false;
        for (const auto& entry : fs::directory_iterator(station_entry)) {
            if (entry.is_directory()) {
                has_dirs = true;
                break;
            }
        }
        if (!has_dirs) {
            std::error_code ec;
            for (const auto& entry : fs::directory_iterator(station_entry)) {
                if (entry.is_regular_file()) fs::remove(entry.path(), ec);
            }
            if (fs::is_empty(station_entry, ec)) fs::remove(station_entry, ec);
        }
    }
    if (removed_total > 0) {
        log_info("Cleanup: removed " + std::to_string(removed_total) + " frames (" +
                 std::to_string(removed_bytes / (1024 * 1024)) + " MB)");
    }
}

size_t FrameStorageManager::get_total_disk_usage() const {
    return total_disk_usage_.load();
}

int FrameStorageManager::get_frame_count() const {
    return total_frame_count_.load();
}

} // namespace sci::l2
