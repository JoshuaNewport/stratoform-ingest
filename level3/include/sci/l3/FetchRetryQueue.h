/**
 * FetchRetryQueue.h - retry schedule for S3 polling downloads.
 *
 * In polling mode a discovered key is fetched once: the next listing starts
 * after it (StartAfter), so a GetObject that failed for a transient reason
 * (5xx, timeout, throttling, short body) never comes back by itself. Failed
 * keys are parked here and re-fetched with exponential backoff, a bounded
 * number of times. SQS mode does not need this: an unacked message is
 * redelivered by SQS.
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace sci::l3 {

template <typename Item>
class FetchRetryQueue {
public:
    using Clock = std::chrono::steady_clock;

    struct Entry {
        Item item;
        int attempt = 1;  // attempt number the retry will be
        Clock::time_point due{};
    };

    /// Total tries per key, the first fetch included.
    static constexpr int kMaxAttempts = 5;
    /// Delay before retry n (n = 2..kMaxAttempts): 15 s, 30 s, 60 s, 120 s.
    static std::chrono::seconds delay_before(int attempt) {
        return std::chrono::seconds(15) * (1 << std::max(0, attempt - 2));
    }

    /// Records that `failed_attempt` (1 = the first fetch) of `key` failed.
    /// Returns false when the key has used all its attempts (nothing queued).
    bool schedule(const std::string& key, const Item& item, int failed_attempt,
                  Clock::time_point now = Clock::now()) {
        if (failed_attempt >= kMaxAttempts) return false;
        const int next = failed_attempt + 1;
        std::lock_guard<std::mutex> lock(mutex_);
        entries_[key] = Entry{item, next, now + delay_before(next)};
        return true;
    }

    /// Removes and returns the entries due at `now`, oldest key first.
    std::vector<Entry> take_due(Clock::time_point now = Clock::now()) {
        std::vector<Entry> due;
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->second.due <= now) {
                due.push_back(std::move(it->second));
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        return due;
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

private:
    mutable std::mutex mutex_;
    std::map<std::string, Entry> entries_;  // by S3 key
};

} // namespace sci::l3
