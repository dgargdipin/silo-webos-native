#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "player/media_io.hpp"

namespace testsupport {

// Scripted MediaIo for controller tests (Contract A consumer side).
//
// It performs no I/O and owns no thread: the test decides which evidence the
// producer publishes and when, so every controller decision can be traced to
// one observed event and a controller cannot pass by inventing a fact of its
// own. Commands are recorded in arrival order, which is how a test proves the
// controller posted a command instead of touching media itself.
// Not `final`: a test that needs one producer behaviour parked (the media close
// that keeps a teardown outstanding, say) extends it instead of re-implementing
// the whole script.
class ScriptedMediaIo : public player::MediaIo {
public:
    // ---- script ----
    // Published by open() as the immutable probe inventory.
    std::shared_ptr<player::OpenedMedia> inventory;
    bool openOk = true;            // false: no attempt is adopted
    bool publishOpened = true;     // false: the open never completes
    bool publishPrepared = true;
    bool publishSeekCompleted = true;
    bool publishClosed = true;     // close() proves reclamation
    bool publishCancelled = true;  // cancel() publishes Cancelled
    bool seekOk = true;            // false: the reprime seek is refused
    bool refuseNextSeek = false;   // false: only the next seek is refused
    bool selectOk = true;          // false: the track selection is refused
    // false: the acknowledgement is the test's to deliver (completeSelect()),
    // which is how a switch is observed to be pending without evidence.
    bool publishSelectCompleted = false;
    // The real handoff has one lane per stream kind, so a consumer may take the
    // video head while the audio lane is full. Off by default: the scripted
    // order is one interleaved queue, which is stricter than the producer.
    bool perKindLanes = false;
    // Subtitle lane script: admission only (no cue is ever produced).
    bool subtitleSelectOk = true;
    int subtitleSelects = 0;
    int lastSubtitleStream = -2; // -2 = never asked

    // ---- recorded commands ----
    std::vector<std::string> calls;
    int opens = 0, prepares = 0, seeks = 0, selects = 0, cancels = 0, closes = 0;
    player::AttemptKey lastKey;
    // The key the last selection was admitted with: a selection advances the
    // track revision, so its acknowledgement never carries the seek's key.
    player::AttemptKey selectKey;
    std::string lastResource;
    // Recorded when the session opens with grant-bound options (production
    // direct-play path). Existing probes keep calling open() via the default.
    std::optional<player::MediaOpenOptions> lastOpenOptions;
    int openOptionCalls = 0;
    std::optional<int64_t> seekTargetNs;
    std::optional<player::IoSelection> selection;

    bool called(const std::string& name) const {
        for (const std::string& call : calls)
            if (call == name) return true;
        return false;
    }

    // ---- producer commands ----

    bool open(player::AttemptKey key, std::string resource) override {
        ++opens;
        calls.push_back("open");
        lastKey = key;
        lastResource = std::move(resource);
        if (!openOk) return false;
        if (publishOpened) {
            player::IoEvent event;
            event.kind = player::IoEvent::Kind::Opened;
            event.key = key;
            event.inventory = inventory ? inventory : std::make_shared<player::OpenedMedia>();
            controls_.push_back(std::move(event));
        }
        return true;
    }
    bool openWithOptions(player::AttemptKey key, std::string resource,
                         const player::MediaOpenOptions& options) override {
        lastOpenOptions = options;
        ++openOptionCalls;
        return open(key, std::move(resource));
    }

    bool prepare(player::AttemptKey key, player::IoSelection requested) override {
        ++prepares;
        calls.push_back("prepare");
        // The producer follows the attempt's command: a standalone controller
        // test never has to script an open first.
        lastKey = key;
        selection = requested;
        if (publishPrepared) {
            player::IoEvent event;
            event.kind = player::IoEvent::Kind::Prepared;
            event.key = key;
            controls_.push_back(std::move(event));
        }
        return true;
    }

    bool seek(player::AttemptKey key, int64_t targetNs) override {
        ++seeks;
        calls.push_back("seek");
        lastKey = key;
        seekTargetNs = targetNs;
        if (refuseNextSeek) {
            refuseNextSeek = false;
            return false;
        }
        if (!seekOk) return false;
        if (publishSeekCompleted) completeSeek();
        return true;
    }

    bool select(player::AttemptKey key, player::IoSelection requested) override {
        ++selects;
        calls.push_back("select");
        lastKey = key;
        selectKey = key;
        selection = requested;
        if (!selectOk) return false;
        if (publishSelectCompleted) completeSelect();
        return true;
    }

    std::optional<player::IoEvent> pollControl() override {
        if (controls_.empty()) return std::nullopt;
        player::IoEvent event = std::move(controls_.front());
        controls_.pop_front();
        return event;
    }

    std::optional<player::IoPacket> pollPacket(player::StreamKind kind) override {
        if (perKindLanes) {
            // One lane per kind, as the real handoff has: the head of another
            // lane does not withhold this one.
            for (auto it = packets_.begin(); it != packets_.end(); ++it) {
                if (it->packet.kind != kind) continue;
                player::IoPacket packet = std::move(*it);
                packets_.erase(it);
                return packet;
            }
            return std::nullopt;
        }
        // Head of line: the producer hands off media in one interleaved order.
        if (packets_.empty() || packets_.front().packet.kind != kind) return std::nullopt;
        player::IoPacket packet = std::move(packets_.front());
        packets_.pop_front();
        return packet;
    }

    // The subtitle lane: admission only. No cue is produced, so a selection's
    // evidence is the selection itself, never a picture.
    bool selectSubtitle(player::AttemptKey key, int streamIndex) override {
        ++subtitleSelects;
        calls.push_back("selectSubtitle");
        if (!subtitleSelectOk) return false;
        lastSubtitleStream = streamIndex;
        subtitle_.key = player::SubtitleKey{key.session, key.segment, ++subtitleRevision_};
        subtitle_.streamIndex = streamIndex;
        return true;
    }
    player::SubtitleIoState subtitleState() const override { return subtitle_; }

    void cancel(player::AttemptKey key) noexcept override {
        ++cancels;
        calls.push_back("cancel");
        if (publishCancelled && key == lastKey) publish(player::IoEvent::Kind::Cancelled, key);
    }

    void close(player::AttemptKey key) noexcept override {
        ++closes;
        calls.push_back("close");
        if (publishClosed && key == lastKey) publish(player::IoEvent::Kind::Closed, key);
    }

    // ---- evidence the test script delivers ----

    // The seek the controller posted has now reached the new segment.
    void completeSeek() { publish(player::IoEvent::Kind::SeekCompleted, lastKey); }

    // The selection the controller posted has now been applied, with the
    // identity and selection it was admitted with.
    void completeSelect() {
        player::IoEvent event;
        event.kind = player::IoEvent::Kind::SelectCompleted;
        event.key = selectKey;
        event.selection = selection.value_or(player::IoSelection{});
        controls_.push_back(std::move(event));
    }

    void publish(player::IoEvent::Kind kind, player::AttemptKey key) {
        player::IoEvent event;
        event.kind = kind;
        event.key = key;
        controls_.push_back(std::move(event));
    }

    void publishEndOfInput(uint64_t lastSequence) {
        player::IoEvent event;
        event.kind = player::IoEvent::Kind::EndOfInput;
        event.key = lastKey;
        event.lastSequence = lastSequence;
        controls_.push_back(std::move(event));
    }

    void publishFailed(const std::string& reason) {
        player::IoEvent event;
        event.kind = player::IoEvent::Kind::Failed;
        event.key = lastKey;
        event.error = reason;
        controls_.push_back(std::move(event));
    }

    // One packet as the producer hands it off: the attempt key and the
    // producer-assigned sequence are stamped here, never by the controller.
    uint64_t pushPacket(player::Packet packet, player::AttemptKey key) {
        player::IoPacket out;
        out.key = key;
        out.packet = std::move(packet);
        out.packet.seq = ++sequence_;
        packets_.push_back(std::move(out));
        return sequence_;
    }

    uint64_t pushVideo(int streamIndex, int64_t ptsNs, size_t bytes = 64) {
        player::Packet packet;
        packet.kind = player::StreamKind::Video;
        packet.streamIndex = streamIndex;
        packet.ptsNs = ptsNs;
        packet.dtsNs = ptsNs;
        packet.hasPts = true;
        packet.hasDts = true;
        packet.durationNs = 40000000;
        packet.keyFrame = true;
        // Not Annex-B on purpose: a controller that converts again is visible.
        packet.data = std::make_shared<const std::string>(bytes, '\x02');
        return pushPacket(std::move(packet), lastKey);
    }

    uint64_t pushAudio(int streamIndex, int64_t ptsNs, size_t bytes = 32) {
        player::Packet packet;
        packet.kind = player::StreamKind::Audio;
        packet.streamIndex = streamIndex;
        packet.ptsNs = ptsNs;
        packet.dtsNs = ptsNs;
        packet.hasPts = true;
        packet.hasDts = true;
        packet.durationNs = 60000000;
        packet.data = std::make_shared<const std::string>(bytes, '\x03');
        return pushPacket(std::move(packet), lastKey);
    }

    uint64_t lastSequence() const { return sequence_; }
    size_t packetCount() const { return packets_.size(); }
    size_t controlCount() const { return controls_.size(); }

private:
    std::deque<player::IoPacket> packets_;
    std::deque<player::IoEvent> controls_;
    uint64_t sequence_ = 0;
    player::SubtitleIoState subtitle_;
    uint64_t subtitleRevision_ = 0;
};

} // namespace testsupport
