#pragma once

#include <cstdint>

namespace testsupport {

// Fake monotonic clock for playback tests. It starts at an arbitrary, realistic
// device epoch (never zero) so a unit mistake cannot hide behind "0 == unset",
// and it only moves forward, exactly like the steady clock production samples.
class VirtualClock {
public:
    static constexpr int64_t kDeviceEpochNs = 123456789012345; // ~1.4 days uptime

    explicit VirtualClock(int64_t epochNs = kDeviceEpochNs) : nowNs_(epochNs) {}

    int64_t nowNs() const { return nowNs_; }
    // Callback timestamps are milliseconds of the same instant (the unit the
    // production dispatch stamps its event records with).
    int64_t nowMs() const { return nowNs_ / 1000000; }

    // Returns the new instant. A non-positive step is a no-op: a clock that
    // steps backwards would make deadline arithmetic look like progress.
    int64_t advance(int64_t deltaNs) {
        if (deltaNs > 0) nowNs_ += deltaNs;
        return nowNs_;
    }
    int64_t advanceTo(int64_t ns) {
        if (ns > nowNs_) nowNs_ = ns;
        return nowNs_;
    }

    // Delivery order for callbacks that fall due at the same instant: the
    // deadline orders first and the scheduling ordinal breaks the tie, so
    // replaying one script delivers the identical sequence.
    struct Due {
        int64_t dueNs = 0;
        uint64_t ordinal = 0;

        bool operator<(const Due& other) const {
            return dueNs != other.dueNs ? dueNs < other.dueNs : ordinal < other.ordinal;
        }
    };

private:
    int64_t nowNs_;
};

} // namespace testsupport
