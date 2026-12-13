#include "player/packet_queue.hpp"

namespace player {

PushResult PacketQueue::push(Packet&& pkt) {
    if (queue_.size() >= limits_.maxPackets) {
        ++rejected_;
        return PushResult::FullPackets;
    }
    if (bytes_ + pkt.size() > limits_.maxBytes) {
        ++rejected_;
        return PushResult::FullBytes;
    }
    bytes_ += pkt.size();
    queue_.push_back(std::move(pkt));
    ++pushed_;
    return PushResult::Ok;
}

bool PacketQueue::popAccepted() {
    if (queue_.empty()) return false;
    bytes_ -= queue_.front().size();
    queue_.pop_front();
    ++accepted_;
    return true;
}

bool PacketQueue::discardOldest() {
    if (queue_.empty()) return false;
    bytes_ -= queue_.front().size();
    queue_.pop_front();
    return true;
}

void PacketQueue::clear() {
    queue_.clear();
    bytes_ = 0;
}

void FeedScheduler::onPresentation(int64_t ptsNs) {
    presentationKnown_ = true;
    presentationPtsNs_ = ptsNs;
}

void FeedScheduler::onSeek() {
    video_ = Stream{};
    audio_ = Stream{};
    baseKnown_ = false;
    basePtsNs_ = 0;
    // Wait for a post-seek presentation callback: the pre-seek sample is
    // stale in both directions (after a backward seek it is ahead of the
    // new segment, which would disable the feed-ahead horizon).
    presentationKnown_ = false;
    presentationPtsNs_ = 0;
}

void FeedScheduler::onStreamReset(StreamKind kind) { streamFor(kind) = Stream{}; }

void FeedScheduler::onStreamReprime(StreamKind kind, int64_t presentationNs) {
    Stream& s = streamFor(kind);
    s = Stream{};
    if (presentationNs >= 0) {
        s.hasReprimeFloor = true;
        s.reprimeFloorNs = presentationNs;
        // The old track's first accepted timestamp is not the new track's
        // clock: rebase the shared timeline on presentation.
        baseKnown_ = true;
        basePtsNs_ = presentationNs;
    }
}

void FeedScheduler::onAccepted(StreamKind kind, const Packet& pkt) {
    const int64_t pts = pkt.feedPtsNs();
    if (!baseKnown_) {
        baseKnown_ = true;
        basePtsNs_ = pts;
    }
    Stream& s = streamFor(kind);
    const int64_t end = pts + (pkt.durationNs > 0 ? pkt.durationNs : 0);
    s.acceptedEndNs = s.hasAccepted && s.acceptedEndNs > end ? s.acceptedEndNs : end;
    s.lastAcceptedPtsNs = pts;
    s.hasAccepted = true;
    ++s.accepted;
    const int64_t lead = leadNs(s);
    if (s.accepted == 1 || lead < s.minLeadNs) s.minLeadNs = lead;
}

void FeedScheduler::onBufferFull(StreamKind kind, int64_t nowNs) {
    Stream& s = streamFor(kind);
    ++s.refusals;
    s.backoffUntilNs = nowNs + cfg_.bufferFullBackoffNs;
}

bool FeedScheduler::hasAccepted(StreamKind kind) const { return streamFor(kind).hasAccepted; }

int64_t FeedScheduler::acceptedEndNs(StreamKind kind) const { return streamFor(kind).acceptedEndNs; }

int64_t FeedScheduler::lastAcceptedPtsNs(StreamKind kind) const {
    return streamFor(kind).lastAcceptedPtsNs;
}

int64_t FeedScheduler::minLeadNs(StreamKind kind) const {
    const Stream& s = streamFor(kind);
    return s.hasAccepted ? s.minLeadNs : 0;
}

uint64_t FeedScheduler::refusals(StreamKind kind) const {
    return streamFor(kind).refusals;
}

int64_t FeedScheduler::clockNs() const {
    // A stale presentation sample must not hide a forward seek (base is
    // newer) nor block a backward seek (negative lead is harmless: it only
    // makes the stream more eligible, bounded by the queue caps).
    int64_t clock = 0;
    if (baseKnown_ && presentationKnown_)
        clock = basePtsNs_ > presentationPtsNs_ ? basePtsNs_ : presentationPtsNs_;
    else if (baseKnown_)
        clock = basePtsNs_;
    else if (presentationKnown_)
        clock = presentationPtsNs_;
    // After the video ended the picture cannot advance again, so a horizon
    // measured against it would hold back the music that legitimately follows.
    // Only media already accepted moves this clock, so it cannot outrun the
    // producer.
    if (audioTail_ && audio_.hasAccepted && audio_.acceptedEndNs > clock)
        clock = audio_.acceptedEndNs;
    return clock;
}

int64_t FeedScheduler::leadNs(const Stream& s) const {
    if (!s.hasAccepted) return 0;
    // A reprimed (switched) track is measured from the presentation point
    // it restarted at, not from its own earlier timestamps.
    const int64_t end = s.hasReprimeFloor && s.reprimeFloorNs > s.acceptedEndNs
                            ? s.reprimeFloorNs
                            : s.acceptedEndNs;
    return end - clockNs();
}

bool FeedScheduler::eligible(const Stream& s, int64_t nowNs) const {
    if (nowNs < s.backoffUntilNs) return false;
    // Always allow one packet per stream after a load/seek: the first valid
    // segment timestamp defines the clock, so a large initial offset cannot
    // deadlock before the pipeline reports presentation.
    if (!s.hasAccepted) return true;
    if (prerollEscape_) return true;
    return leadNs(s) < cfg_.maxFeedAheadNs;
}

FeedChoice FeedScheduler::choose(int64_t nowNs, const PacketQueue& videoQ,
                                 const PacketQueue& audioQ) const {
    const bool vEligible = videoQ.head() && eligible(video_, nowNs);
    const bool aEligible = audioQ.head() && eligible(audio_, nowNs);
    // Initial video segment setup before dependent audio.
    if (vEligible && !video_.hasAccepted) return FeedChoice::Video;
    if (!vEligible && !aEligible) return FeedChoice::None;
    if (vEligible && !aEligible) return FeedChoice::Video;
    if (aEligible && !vEligible) return FeedChoice::Audio;
    // Both eligible: the stream further behind its own target goes first.
    // Equal deficit favours video (audio-first at equal PTS starved setup).
    const int64_t vDeficit = cfg_.videoLeadTargetNs - leadNs(video_);
    const int64_t aDeficit = cfg_.audioLeadTargetNs - leadNs(audio_);
    return vDeficit >= aDeficit ? FeedChoice::Video : FeedChoice::Audio;
}

int64_t FeedScheduler::nextWakeDelayNs(int64_t nowNs, const PacketQueue& videoQ,
                                       const PacketQueue& audioQ) const {
    int64_t delayNs = cfg_.uiIntervalNs;
    const Stream* streams[2] = {&video_, &audio_};
    const PacketQueue* queues[2] = {&videoQ, &audioQ};
    for (int i = 0; i < 2; ++i) {
        if (!queues[i]->head()) continue;
        const Stream& s = *streams[i];
        if (nowNs < s.backoffUntilNs) {
            const int64_t wait = s.backoffUntilNs - nowNs;
            if (wait < delayNs) delayNs = wait;
        } else if (prerollEscape_ || !s.hasAccepted || leadNs(s) < cfg_.maxFeedAheadNs) {
            return 0; // eligible now
        }
        // Horizon-blocked: wait for presentation to advance (UI tick).
    }
    return delayNs < 0 ? 0 : delayNs;
}

} // namespace player
