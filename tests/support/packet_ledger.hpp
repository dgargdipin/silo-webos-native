#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "player/packet_queue.hpp"

namespace testsupport {

// What the adapter did with one submission. Refused is retryable by contract
// (the head stays the head), Failed is terminal, Discarded means the caller
// dropped the packet before the adapter ever saw it.
enum class FeedOutcome { Accepted, Refused, Failed, Discarded };

// One submitted packet, with the identity facts needed to prove conservation:
// which stream it belonged to, the producer sequence, and the payload hash.
struct PacketEntry {
    uint64_t attempt = 0; // 1-based submission ordinal across the ledger
    uint64_t sequence = 0; // Packet::seq from the producer
    player::StreamKind kind = player::StreamKind::Unknown;
    int streamIndex = -1;
    int64_t ptsNs = 0;
    std::size_t bytes = 0;
    uint64_t payloadHash = 0;
    FeedOutcome outcome = FeedOutcome::Accepted;
    int64_t atNs = 0; // VirtualClock instant of the attempt
};

// Independent record of every packet handed to a pipeline adapter. It hashes
// the bytes itself (FNV-1a, not any production hash), so a retry that carries
// different bytes behind the same (stream, sequence) is visible instead of
// self-consistent, and the conservation equation below is checkable.
class PacketLedger {
public:
    struct Counts {
        std::size_t packets = 0;     // distinct (stream, sequence) identities
        std::size_t submissions = 0; // adapter feed() calls
        std::size_t accepted = 0;
        std::size_t refused = 0;     // retryable: the same packet stays the head
        std::size_t failed = 0;      // terminal adapter error
        std::size_t discarded = 0;   // dropped by the caller, never submitted
        std::size_t retried = 0;     // submissions beyond the first of one packet

        // Exact conservation: every distinct packet ended accepted, failed or
        // explicitly discarded. A packet still refused is not yet accounted.
        bool terminal() const {
            return packets == accepted + failed + discarded;
        }
    };

    static uint64_t hashBytes(const std::string& bytes) {
        uint64_t hash = 1469598103934665603ull; // FNV-1a 64 offset basis
        for (const unsigned char byte : bytes) {
            hash ^= byte;
            hash *= 1099511628211ull;
        }
        return hash;
    }
    static uint64_t hashPayload(const player::Packet& packet) {
        return hashBytes(packet.data ? *packet.data : std::string());
    }

    // One adapter submission. outcome must not be Discarded.
    void recordSubmit(const player::Packet& packet, FeedOutcome outcome, int64_t atNs) {
        PacketEntry entry = makeEntry(packet, outcome, atNs);
        entry.attempt = ++attempts_;
        entries_.push_back(std::move(entry));
    }
    // A packet the caller dropped without submitting it (a stream outside the
    // route, a pruned preroll packet): still an accounted packet.
    void recordDiscard(const player::Packet& packet, int64_t atNs) {
        PacketEntry entry = makeEntry(packet, FeedOutcome::Discarded, atNs);
        entry.attempt = ++attempts_;
        entries_.push_back(std::move(entry));
    }

    const std::vector<PacketEntry>& entries() const { return entries_; }

    Counts counts() const {
        Counts counts;
        std::map<Key, std::size_t> submissions;
        for (const PacketEntry& entry : entries_) {
            if (entry.outcome == FeedOutcome::Discarded) {
                ++counts.discarded;
            } else {
                ++counts.submissions;
                ++submissions[keyOf(entry)];
                if (entry.outcome == FeedOutcome::Accepted) ++counts.accepted;
                else if (entry.outcome == FeedOutcome::Refused) ++counts.refused;
                else ++counts.failed;
            }
        }
        counts.packets = submissions.size() + counts.discarded;
        for (const auto& stream : submissions) counts.retried += stream.second - 1;
        return counts;
    }

    // Every submission of one producer sequence, in submission order.
    std::vector<PacketEntry> attempts(uint64_t sequence) const {
        std::vector<PacketEntry> found;
        for (const PacketEntry& entry : entries_)
            if (entry.sequence == sequence && entry.outcome != FeedOutcome::Discarded)
                found.push_back(entry);
        return found;
    }

    // The accepted head must be byte-identical to the refused one: same stream
    // and sequence with a different payload or length is a corrupted retry.
    bool identityPreserved() const {
        std::map<Key, const PacketEntry*> first;
        for (const PacketEntry& entry : entries_) {
            if (entry.outcome == FeedOutcome::Discarded) continue;
            const auto inserted = first.emplace(keyOf(entry), &entry);
            if (inserted.second) continue;
            const PacketEntry& original = *inserted.first->second;
            if (original.payloadHash != entry.payloadHash || original.bytes != entry.bytes)
                return false;
        }
        return true;
    }

    // A packet submitted again after it was accepted or failed was not
    // consumed: the producer reused an identity the adapter already settled.
    bool retryAfterTerminal() const {
        std::map<Key, bool> terminal;
        for (const PacketEntry& entry : entries_) {
            if (entry.outcome == FeedOutcome::Discarded) continue;
            bool& settled = terminal[keyOf(entry)];
            if (settled) return true;
            settled = entry.outcome == FeedOutcome::Accepted ||
                      entry.outcome == FeedOutcome::Failed;
        }
        return false;
    }

private:
    // Stream identity of one packet: kind + stream index + producer sequence.
    using Key = std::tuple<int, int, uint64_t>;
    static Key keyOf(const PacketEntry& entry) {
        return Key{static_cast<int>(entry.kind), entry.streamIndex, entry.sequence};
    }
    static PacketEntry makeEntry(const player::Packet& packet, FeedOutcome outcome, int64_t atNs) {
        PacketEntry entry;
        entry.sequence = packet.seq;
        entry.kind = packet.kind;
        entry.streamIndex = packet.streamIndex;
        entry.ptsNs = packet.feedPtsNs();
        entry.bytes = packet.size();
        entry.payloadHash = hashPayload(packet);
        entry.outcome = outcome;
        entry.atNs = atNs;
        return entry;
    }

    std::vector<PacketEntry> entries_;
    uint64_t attempts_ = 0;
};

} // namespace testsupport
