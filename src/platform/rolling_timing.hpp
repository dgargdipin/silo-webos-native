#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <mutex>
#include <vector>

namespace platform {

// Bounded rolling window of millisecond samples (frame pacing observability).
// Thread-safe: the frame thread records, the debug thread snapshots.
class RollingTiming {
public:
    struct Snapshot {
        double avgMs = 0;
        double maxMs = 0;
        double p95Ms = 0;
        int samples = 0;
    };
    static constexpr std::size_t kWindow = 120;

    void add(double ms) {
        std::lock_guard<std::mutex> lock(mutex_);
        ring_[next_] = ms;
        next_ = (next_ + 1) % kWindow;
        if (count_ < kWindow) ++count_;
    }

    Snapshot snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        Snapshot s;
        s.samples = (int)count_;
        if (count_ == 0) return s;
        std::vector<double> v(ring_.begin(), ring_.begin() + count_);
        double sum = 0;
        for (double x : v) sum += x;
        s.avgMs = sum / v.size();
        std::sort(v.begin(), v.end());
        s.maxMs = v.back();
        s.p95Ms = v[(std::size_t)((v.size() - 1) * 0.95)];
        return s;
    }

private:
    mutable std::mutex mutex_;
    std::array<double, kWindow> ring_{};
    std::size_t count_ = 0;
    std::size_t next_ = 0;
};

} // namespace platform
