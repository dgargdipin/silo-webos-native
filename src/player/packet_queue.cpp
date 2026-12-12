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
    if (presentationKnown_) {
        const int64_t ahead = pkt.feedPtsNs() - presentationPtsNs_;
        if (ahead > limits_.maxFeedAheadNs) {
            ++rejected_;
            return PushResult::TooFarAhead;
        }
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

} // namespace player
