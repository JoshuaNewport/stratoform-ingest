/**
 * ChunkIngest.cpp - real-time Level II from unidata-nexrad-level2-chunks.
 *
 * Each station's current volume is read chunk by chunk as the radar sends
 * it (about one chunk every 4-15 s). Every tilt is written as soon as its
 * sweep is complete; the volumetric frame follows the end-of-volume chunk.
 * A volume that cannot be read whole (a missing or damaged chunk, or a feed
 * that stops) is given up, logged, and left to the archive-bucket backstop.
 */

#include <time.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include <algorithm>
#include <chrono>
#include <iostream>

#include "sci/aws/Buckets.h"
#include "sci/aws/S3.h"
#include "sci/l2/AWSInitializer.h"
#include "sci/l2/BackgroundFrameFetcher.h"
#include "sci/l2/FrameStorageManager.h"
#include "sci/l2/StreamingVolume.h"

namespace sci::l2 {

namespace {

const char* const kChunksBucket = sci::aws::kNexradLevel2ChunksBucket;
constexpr int kMaxVolumeNumber = 999;
// A chunk missing from the listing while later ones are there is waited for
// this long (uploads can land out of order) before the volume is given up.
constexpr auto kGapWait = std::chrono::seconds(60);
// Chunks older than this are leftovers of a volume number's previous use.
constexpr double kMaxChunkAgeSeconds = 2 * 3600;

struct ChunkKey {
    std::string key;
    std::string time;  // YYYYMMDD-HHMMSS
    int seq = 0;
    char type = 0;     // 'S', 'I' or 'E'
};

// "KDAX/238/20261229-163536-001-S"
bool parse_chunk_key(const std::string& key, ChunkKey& out) {
    const size_t slash = key.find_last_of('/');
    const std::string name = slash == std::string::npos ? key : key.substr(slash + 1);
    if (name.size() < 21 || name[8] != '-' || name[15] != '-' || name[19] != '-') return false;
    out.key = key;
    out.time = name.substr(0, 15);
    try {
        out.seq = std::stoi(name.substr(16, 3));
    } catch (...) {
        return false;
    }
    out.type = name[20];
    return out.seq > 0 && (out.type == 'S' || out.type == 'I' || out.type == 'E');
}

int volume_number(const std::string& prefix) {
    // "KDAX/238/"
    const size_t a = prefix.find('/');
    if (a == std::string::npos) return -1;
    try {
        return std::stoi(prefix.substr(a + 1));
    } catch (...) {
        return -1;
    }
}

double epoch_of(const std::string& chunk_time) {
    std::tm tm{};
    if (chunk_time.size() < 15 || !strptime(chunk_time.c_str(), "%Y%m%d-%H%M%S", &tm)) return 0;
    return static_cast<double>(timegm(&tm));
}

// Hand freed memory back to the system. Decoding a volume allocates and
// frees hundreds of MB across worker threads; glibc keeps it in per-thread
// arenas, so without this the daemon's RSS settles at its busiest moment.
void release_free_memory() {
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

double now_epoch() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

double thread_cpu_seconds() {
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

std::string to_timestamp(const std::string& chunk_time) {
    std::string t = chunk_time;
    std::replace(t.begin(), t.end(), '-', '_');
    return t;
}

} // namespace

bool BackgroundFrameFetcher::chunk_volume_active(const std::string& station, const std::string& timestamp) const {
    std::lock_guard<std::mutex> lock(chunk_active_mutex_);
    return chunk_active_volumes_.count(station + "/" + timestamp) > 0;
}

bool BackgroundFrameFetcher::volume_complete(const std::string& station, const std::string& timestamp,
                                             const FrameFetcherConfig& config) const {
    // Volume frames are written last, so one of them marks a finished volume
    // (a moment with no echoes at all writes none). Without volume frames,
    // index rows for every moment are the best marker there is.
    if (!config.save_volumetric) {
        for (const auto& product : config.products) {
            if (!storage_->has_timestamp_product(station, product, timestamp)) return false;
        }
        return !config.products.empty();
    }
    for (const auto& product : config.products) {
        if (storage_->has_frame_file(station, product, timestamp, "volumetric")) return true;
    }
    return false;
}

// The volume being recorded is the newest one. Volume numbers run 1..999 and
// wrap; prefixes of old volumes stay until overwritten, so the newest is the
// one before the gap in the numbers. Without a gap (all 999 present), the
// start times are searched.
bool BackgroundFrameFetcher::locate_current_volume(const std::string& station, ChunkStation& st) {
    auto s3 = AWSInitializer::instance().get_s3_client();
    if (!s3) return false;
    sci::aws::ListOptions opts;
    opts.delimiter = "/";
    const auto listing = sci::aws::list_objects(*s3, kChunksBucket, station + "/", opts);
    if (!listing.ok) {
        std::cerr << "[L2 chunks] " << station << ": listing volumes failed: " << listing.error << std::endl;
        return false;
    }
    std::set<int> numbers;
    for (const auto& p : listing.common_prefixes) {
        const int n = volume_number(p);
        if (n >= 1 && n <= kMaxVolumeNumber) numbers.insert(n);
    }
    if (numbers.empty()) {
        std::cerr << "[L2 chunks] " << station << ": no volumes in " << kChunksBucket << std::endl;
        return false;
    }

    auto start_time_of = [&](int n) -> std::string {
        const auto l = sci::aws::list_objects(*s3, kChunksBucket, station + "/" + std::to_string(n) + "/");
        std::string newest;
        for (const auto& o : l.objects) {
            ChunkKey k;
            if (parse_chunk_key(o.key, k) && k.time > newest) newest = k.time;
        }
        return newest;
    };

    std::vector<int> candidates;
    for (int n : numbers) {
        const int next = n % kMaxVolumeNumber + 1;
        if (!numbers.count(next)) candidates.push_back(n);
    }
    int best = -1;
    std::string best_time;
    if (!candidates.empty() && candidates.size() <= 4) {
        for (int n : candidates) {
            const std::string t = start_time_of(n);
            if (t > best_time) { best_time = t; best = n; }
        }
    } else {
        // No single gap: binary search for the end of the ascending run.
        std::vector<int> ring(numbers.begin(), numbers.end());
        const std::string t0 = start_time_of(ring.front());
        size_t lo = 0, hi = ring.size() - 1;
        if (start_time_of(ring[hi]) >= t0) {
            lo = hi;
        } else {
            while (hi - lo > 1) {
                const size_t mid = (lo + hi) / 2;
                if (start_time_of(ring[mid]) >= t0) lo = mid; else hi = mid;
            }
        }
        best = ring[lo];
        best_time = start_time_of(best);
    }
    if (best < 0 || best_time.empty()) return false;

    st.last_key.clear();
    st.next_seq = 1;
    st.stream.reset();
    st.last_progress = std::chrono::steady_clock::now();
    if (epoch_of(best_time) < now_epoch() - kMaxChunkAgeSeconds) {
        // The radar has been down: wait for the volume after the newest one
        // instead of following a volume whose chunks are all too old to read.
        st.volume = best % kMaxVolumeNumber + 1;
        st.volume_time.clear();
        st.previous_time = best_time;
        log_info("[L2 chunks] " + station + ": newest volume " + std::to_string(best) + " (" + best_time +
                 ") is stale; waiting for volume " + std::to_string(st.volume));
        return true;
    }
    st.volume = best;
    // A prefix can still hold chunks of the volume that had this number
    // 999 volumes ago (days old): read only the newest volume in it.
    st.volume_time = best_time;
    st.previous_time.clear();
    log_info("[L2 chunks] " + station + ": newest volume " + std::to_string(best) + " (" + best_time + ")");
    return true;
}

void BackgroundFrameFetcher::write_streamed_frames(const std::string& station, ChunkStation& st) {
    const std::string ts = to_timestamp(st.volume_time);
    size_t written = 0;
    for (auto& f : st.stream->take_frames()) {
        const bool rescan = !f.rescan_time.empty();
        if (storage_->save_encoded_frame(station, f.product, rescan ? f.rescan_time : ts, f.name, f.payload,
                                         rescan ? ts : std::string())) {
            ++written;
        } else {
            std::cerr << "[L2 chunks] " << station << " " << ts << ": writing " << f.product << "/" << f.name
                      << " failed" << std::endl;
            frames_failed_.fetch_add(1);
        }
    }
    for (const auto& f : st.stream->take_stale_tilts()) {
        storage_->remove_frame_file(station, f.product, f.rescan_time.empty() ? ts : f.rescan_time, f.name);
    }
    if (written == 0) return;
    frames_fetched_.fetch_add(written);
    last_fetch_timestamp_.store(std::chrono::system_clock::now().time_since_epoch().count());
    if (st.current_first_tilt_latency < 0) st.current_first_tilt_latency = now_epoch() - epoch_of(st.volume_time);
    std::lock_guard<std::mutex> lock(stats_mutex_);
    auto& s = station_stats_[station];
    s.frames_fetched += written;
    s.last_fetch_timestamp = std::chrono::system_clock::now().time_since_epoch().count();
    s.last_frame_timestamp = ts;
}

void BackgroundFrameFetcher::finish_chunk_volume(const std::string& station, ChunkStation& st, bool ok,
                                                 const std::string& why) {
    const std::string ts = to_timestamp(st.volume_time);
    if (ok) {
        st.first_tilt_latency = st.current_first_tilt_latency;
        st.volume_latency = now_epoch() - epoch_of(st.volume_time);
        st.cpu_seconds = st.current_cpu_seconds;
        ++st.volumes_done;
        std::cout << "[L2 chunks] " << station << " " << ts << ": volume complete, first tilt after "
                  << static_cast<int>(st.first_tilt_latency) << " s, volume after "
                  << static_cast<int>(st.volume_latency) << " s, " << st.cpu_seconds << " CPU s" << std::endl;
    } else if (!st.volume_time.empty() && !why.empty()) {
        ++st.volumes_failed;
        frames_failed_.fetch_add(1);
        // Missing data is never filled in: the volume is left to the archive
        // backstop, which reprocesses it from the archive bucket if the
        // archive file arrives.
        std::cerr << "[L2 chunks] " << station << " " << ts << ": volume given up (" << why
                  << "); archive backstop will retry it" << std::endl;
        std::lock_guard<std::mutex> lock(stats_mutex_);
        station_stats_[station].frames_failed++;
    }
    {
        std::lock_guard<std::mutex> lock(chunk_active_mutex_);
        chunk_active_volumes_.erase(station + "/" + ts);
    }
    st.stream.reset();
    release_free_memory();
    if (!st.volume_time.empty()) st.previous_time = st.volume_time;
    st.volume_time.clear();
    st.current_first_tilt_latency = -1;
    st.current_cpu_seconds = 0;
    st.next_seq = 1;
    st.last_key.clear();
    st.volume = st.volume % kMaxVolumeNumber + 1;
    st.gap_since = {};
    st.last_progress = std::chrono::steady_clock::now();
}

void BackgroundFrameFetcher::poll_station_chunks(const std::string& station, std::shared_ptr<ChunkStation> st) {
    std::unique_lock<std::mutex> busy(st->busy, std::try_to_lock);
    if (!busy.owns_lock()) return;
    auto s3 = AWSInitializer::instance().get_s3_client();
    if (!s3) return;
    const FrameFetcherConfig config = get_config();
    std::shared_ptr<CpuSlots> slots;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        slots = cpu_slots_;
    }
    if (!slots) return;
    const auto now = std::chrono::steady_clock::now();

    if (st->volume < 0 && !locate_current_volume(station, *st)) return;

    // Read every new chunk; after an end-of-volume chunk go straight on to
    // the next volume number.
    for (int round = 0; round < 3 && !should_stop_.load(); ++round) {
        const std::string prefix = station + "/" + std::to_string(st->volume) + "/";
        sci::aws::ListOptions opts;
        opts.start_after = st->last_key;
        const auto listing = sci::aws::list_objects(*s3, kChunksBucket, prefix, opts);
        if (!listing.ok) {
            std::cerr << "[L2 chunks] " << station << ": listing " << prefix << " failed: " << listing.error << std::endl;
            return;
        }
        std::vector<ChunkKey> keys;
        for (const auto& o : listing.objects) {
            ChunkKey k;
            if (!parse_chunk_key(o.key, k)) continue;
            if (!st->previous_time.empty() && k.time <= st->previous_time) continue;  // an old volume's leftovers
            if (epoch_of(k.time) < now_epoch() - kMaxChunkAgeSeconds) continue;
            if (!st->volume_time.empty() && k.time != st->volume_time) continue;
            keys.push_back(std::move(k));
        }
        std::sort(keys.begin(), keys.end(), [](const ChunkKey& a, const ChunkKey& b) {
            return a.time != b.time ? a.time < b.time : a.seq < b.seq;
        });
        // Only one volume per prefix: the oldest new one.
        if (!keys.empty() && st->volume_time.empty()) {
            const std::string t = keys.front().time;
            keys.erase(std::remove_if(keys.begin(), keys.end(), [&](const ChunkKey& k) { return k.time != t; }),
                       keys.end());
        }

        bool volume_ended = false;
        for (const auto& k : keys) {
            if (should_stop_.load()) return;
            if (k.seq < st->next_seq) continue;
            if (k.seq > st->next_seq) {
                if (st->gap_since == std::chrono::steady_clock::time_point{}) st->gap_since = now;
                if (now - st->gap_since > kGapWait) {
                    finish_chunk_volume(station, *st, false, "chunk " + std::to_string(st->next_seq) + " missing");
                    volume_ended = true;
                }
                break;
            }
            st->gap_since = {};

            if (st->volume_time.empty()) {
                if (k.seq != 1 || k.type != 'S') break;  // cannot start mid-volume
                st->volume_time = k.time;
            }
            const std::string ts = to_timestamp(st->volume_time);
            if (!st->stream) {
                if (volume_complete(station, ts, config)) {
                    // Already on disk (daemon restarted): skip to its end.
                    st->last_key = k.key;
                    st->next_seq = k.seq + 1;
                    if (k.type == 'E') {
                        finish_chunk_volume(station, *st, false, "");
                        volume_ended = true;
                        break;
                    }
                    continue;
                }
                if (k.seq != 1) {
                    finish_chunk_volume(station, *st, false, "volume began before this run");
                    volume_ended = true;
                    break;
                }
                st->stream = std::make_unique<StreamingVolume>(station, ts, config.products,
                                                               config.save_individual_tilts, config.save_volumetric);
                std::lock_guard<std::mutex> lock(chunk_active_mutex_);
                chunk_active_volumes_.insert(station + "/" + ts);
            }

            std::vector<uint8_t> body;
            std::string error;
            sci::aws::GetOptions get_opts;
            get_opts.should_stop = [this]() { return should_stop_.load(); };
            if (!sci::aws::get_object(*s3, kChunksBucket, k.key, body, &error, get_opts)) {
                std::cerr << "[L2 chunks] " << station << ": get " << k.key << " failed: " << error << std::endl;
                return;  // retried on the next poll
            }

            slots->acquire();
            const double c0 = thread_cpu_seconds();
            const bool ok = st->stream->add_chunk(body.data(), body.size(), k.type == 'S', k.type == 'E');
            if (ok) write_streamed_frames(station, *st);
            st->current_cpu_seconds += thread_cpu_seconds() - c0;
            slots->release();

            if (!ok) {
                finish_chunk_volume(station, *st, false, "chunk " + std::to_string(k.seq) + " could not be decoded");
                volume_ended = true;
                break;
            }
            st->last_key = k.key;
            st->next_seq = k.seq + 1;
            st->last_progress = std::chrono::steady_clock::now();
            if (k.type == 'E') {
                finish_chunk_volume(station, *st, true, "");
                volume_ended = true;
                break;
            }
        }
        if (!volume_ended) break;
    }

    if (std::chrono::steady_clock::now() - st->last_progress > std::chrono::seconds(config.chunk_stall_seconds)) {
        // The feed stopped or numbering jumped (radar restart): find the
        // newest volume again.
        if (st->stream) finish_chunk_volume(station, *st, false, "no new chunk for " +
                                            std::to_string(config.chunk_stall_seconds) + " s");
        st->volume = -1;
        st->last_progress = std::chrono::steady_clock::now();
    }
}

void BackgroundFrameFetcher::chunk_loop() {
    log_info("Real-time chunk loop started");
    std::set<std::string> all_stations;
    auto all_listed = std::chrono::steady_clock::time_point{};
    while (!should_stop_.load()) {
        const FrameFetcherConfig config = get_config();
        auto stations = config.monitored_stations;
        if (stations.count("ALL")) {
            stations.erase("ALL");
            const auto now = std::chrono::steady_clock::now();
            if (all_stations.empty() || now - all_listed > std::chrono::minutes(30)) {
                if (auto s3 = AWSInitializer::instance().get_s3_client()) {
                    sci::aws::ListOptions opts;
                    opts.delimiter = "/";
                    const auto l = sci::aws::list_objects(*s3, kChunksBucket, "", opts);
                    if (l.ok) {
                        all_stations.clear();
                        for (const auto& p : l.common_prefixes) {
                            if (p.size() == 5) all_stations.insert(p.substr(0, 4));
                        }
                        all_listed = now;
                    }
                }
            }
            stations.insert(all_stations.begin(), all_stations.end());
        }

        std::shared_ptr<sci::core::ThreadPool> pool;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            pool = discovery_thread_pool_;
        }
        if (pool && pool->is_running()) {
            for (const auto& station : stations) {
                std::shared_ptr<ChunkStation> st;
                {
                    std::lock_guard<std::mutex> lock(chunk_stations_mutex_);
                    auto& slot = chunk_stations_[station];
                    if (!slot) slot = std::make_shared<ChunkStation>();
                    st = slot;
                }
                if (st->queued.exchange(true)) continue;  // previous poll still waiting or running
                pool->enqueue([this, station, st]() {
                    try {
                        poll_station_chunks(station, st);
                    } catch (const std::exception& e) {
                        std::cerr << "[L2 chunks] " << station << ": " << e.what() << std::endl;
                    }
                    st->queued.store(false);
                });
            }
        }
        for (int i = 0; i < config.chunk_poll_seconds * 10 && !should_stop_.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    log_info("Real-time chunk loop stopped");
}

json BackgroundFrameFetcher::chunk_statistics() const {
    json out = json::object();
    std::map<std::string, std::shared_ptr<ChunkStation>> stations;
    {
        std::lock_guard<std::mutex> lock(chunk_stations_mutex_);
        stations = chunk_stations_;
    }
    for (const auto& [name, st] : stations) {
        std::unique_lock<std::mutex> busy(st->busy, std::try_to_lock);
        if (!busy.owns_lock()) {
            out[name] = {{"busy", true}};
            continue;
        }
        out[name] = {
            {"volume", st->volume},
            {"volume_time", st->volume_time},
            {"next_chunk", st->next_seq},
            {"complete_sweeps", st->stream ? st->stream->complete_sweeps() : 0},
            {"memory_bytes", st->stream ? st->stream->memory_bytes() : 0},
            {"first_tilt_latency_s", st->first_tilt_latency},
            {"volume_latency_s", st->volume_latency},
            {"cpu_seconds_last_volume", st->cpu_seconds},
            {"volumes_done", st->volumes_done},
            {"volumes_failed", st->volumes_failed},
        };
    }
    return out;
}

} // namespace sci::l2
