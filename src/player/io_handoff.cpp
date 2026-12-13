#include "player/io_handoff.hpp"

#include <utility>

namespace player {

int IoHandoff::laneIndex(StreamKind kind) {
    // Subtitles are decoded in the worker and delivered as cues, so only
    // elementary video and audio packets cross this handoff.
    if (kind == StreamKind::Video) return 0;
    if (kind == StreamKind::Audio) return 1;
    return -1;
}

IoHandoff::IoHandoff(QueueLimits limits, size_t controlCapacity)
    : limits_(limits), controlCapacity_(controlCapacity) {}

bool IoHandoff::isCurrentLocked(AttemptKey key) const { return hasKey_ && key == key_; }

bool IoHandoff::isTerminal(IoEvent::Kind kind) {
    return kind == IoEvent::Kind::Failed || kind == IoEvent::Kind::Cancelled ||
           kind == IoEvent::Kind::Closed;
}

bool IoHandoff::closedLocked(AttemptKey key) const {
    for (const AttemptKey& ack : closed_)
        if (ack == key) return true;
    return false;
}

void IoHandoff::discardLanesLocked() {
    for (size_t i = 0; i < kLaneCount; ++i) {
        for (const IoPacket& pkt : lanes_[i]) {
            bytes_ -= pkt.packet.size();
            ++stats_.dropped;
        }
        lanes_[i].clear();
    }
}

void IoHandoff::beginAttempt(AttemptKey key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (isCurrentLocked(key)) return;
    key_ = key;
    hasKey_ = true;
    cancelled_ = false;
    closeRequested_ = false;
    lastPushedSeq_ = 0;
    discardLanesLocked();
    stats_.controlsRejected += control_.size() + terminal_.size();
    control_.clear();
    terminal_.clear();
    terminalSeen_ = false;
    wake_.notify_all();
}

std::optional<IoPacket> IoHandoff::pollPacket(StreamKind kind) {
    std::lock_guard<std::mutex> lock(mutex_);
    const int lane = laneIndex(kind);
    if (lane < 0 || lanes_[lane].empty()) return std::nullopt;
    IoPacket out = std::move(lanes_[lane].front());
    lanes_[lane].pop_front();
    bytes_ -= out.packet.size();
    ++stats_.popped;
    wake_.notify_all(); // capacity released for a blocked producer
    return out;
}

std::optional<IoEvent> IoHandoff::pollControl() {
    std::lock_guard<std::mutex> lock(mutex_);
    // Ordinary events keep FIFO order; a blocked EndOfInput is the only one
    // that waits, and it must never withhold terminal evidence behind it.
    if (!control_.empty()) {
        const IoEvent& front = control_.front();
        const bool blocked = front.kind == IoEvent::Kind::EndOfInput &&
                             eofBlockedLocked(front.lastSequence);
        if (!blocked) {
            IoEvent out = std::move(control_.front());
            control_.pop_front();
            return out;
        }
    }
    if (!terminal_.empty()) {
        IoEvent out = std::move(terminal_.front());
        terminal_.pop_front();
        if (out.kind == IoEvent::Kind::Failed || out.kind == IoEvent::Kind::Cancelled) {
            // The attempt ended here: ordinary evidence queued behind the
            // terminal event is stale, never a later success.
            stats_.controlsRejected += control_.size();
            control_.clear();
        }
        return out;
    }
    return std::nullopt;
}

bool IoHandoff::eofBlockedLocked(uint64_t watermark) const {
    // The handoff's own record of pushed sequence bounds the producer's
    // claim: an under-reported watermark can delay EOF but never let it
    // overtake media that is already queued.
    const uint64_t bound = watermark > lastPushedSeq_ ? watermark : lastPushedSeq_;
    for (size_t i = 0; i < kLaneCount; ++i) {
        // Lane order is push order, so the oldest pending sequence is enough.
        if (!lanes_[i].empty() && lanes_[i].front().packet.seq <= bound) return true;
    }
    return false;
}

void IoHandoff::cancel(AttemptKey key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!isCurrentLocked(key) || cancelled_) return;
    cancelled_ = true;
    discardLanesLocked();
    stats_.controlsRejected += control_.size();
    control_.clear();
    wake_.notify_all();
}

void IoHandoff::requestClose(AttemptKey key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!isCurrentLocked(key) || closeRequested_) return;
    closeRequested_ = true;
    wake_.notify_all(); // a blocked producer must stop and reclaim
}

bool IoHandoff::waitClosed(AttemptKey key) {
    std::unique_lock<std::mutex> lock(mutex_);
    wake_.wait(lock, [&] { return closedLocked(key); });
    return true;
}

bool IoHandoff::waitClosed(AttemptKey key, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return wake_.wait_for(lock, timeout, [&] { return closedLocked(key); });
}

bool IoHandoff::closed(AttemptKey key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return closedLocked(key);
}

bool IoHandoff::pushPacket(IoPacket packet) {
    std::unique_lock<std::mutex> lock(mutex_);
    const int lane = laneIndex(packet.packet.kind);
    if (lane < 0) {
        ++stats_.rejected;
        return false;
    }
    const size_t size = packet.packet.size();
    const uint64_t seq = packet.packet.seq;
    for (;;) {
        if (!isCurrentLocked(packet.key) || cancelled_ || closeRequested_) {
            ++stats_.rejected;
            return false;
        }
        // A packet that cannot fit even in an empty budget would wait forever.
        if (size > limits_.maxBytes) {
            ++stats_.rejected;
            return false;
        }
        if (lanes_[lane].size() < limits_.maxPackets && bytes_ + size <= limits_.maxBytes) break;
        wake_.wait(lock);
    }
    bytes_ += size;
    lanes_[lane].push_back(std::move(packet));
    if (seq > lastPushedSeq_) lastPushedSeq_ = seq;
    ++stats_.pushed;
    return true;
}

bool IoHandoff::pushControl(IoEvent event) {
    std::lock_guard<std::mutex> lock(mutex_);
    // A superseded attempt's evidence belongs to nobody, terminal or not.
    if (!isCurrentLocked(event.key)) {
        ++stats_.controlsRejected;
        return false;
    }
    if (isTerminal(event.kind)) {
        // Terminal evidence is never refused for capacity; a duplicate kind
        // for the same attempt is already represented, so it is dropped as a
        // repeat instead of growing the queue.
        for (const IoEvent& queued : terminal_)
            if (queued.kind == event.kind) return true;
        if (event.kind == IoEvent::Kind::Failed || event.kind == IoEvent::Kind::Cancelled)
            terminalSeen_ = true;
        terminal_.push_back(std::move(event));
        return true;
    }
    // Success and position evidence is only meaningful before invalidation.
    if (cancelled_ || closeRequested_ || terminalSeen_) {
        ++stats_.controlsRejected;
        return false;
    }
    if (control_.size() >= controlCapacity_) {
        ++stats_.controlsRejected;
        return false;
    }
    control_.push_back(std::move(event));
    return true;
}

bool IoHandoff::attemptAlive(AttemptKey key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return isCurrentLocked(key) && !cancelled_ && !closeRequested_;
}

void IoHandoff::acknowledgeClosed(AttemptKey key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!closedLocked(key)) {
        closed_.push_back(key);
        if (closed_.size() > kMaxCloseAcks) closed_.pop_front();
    }
    wake_.notify_all();
}

IoHandoff::Stats IoHandoff::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

size_t IoHandoff::buffered(StreamKind kind) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const int lane = laneIndex(kind);
    return lane < 0 ? 0 : lanes_[lane].size();
}

size_t IoHandoff::bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bytes_;
}

} // namespace player
