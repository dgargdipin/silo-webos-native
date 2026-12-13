#include "player/media_io_worker.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

#include "player/bitstream.hpp"
#include "player/demuxer.hpp"
#include "player/io_handoff.hpp"

namespace player {
namespace {

// Same rule as the playback route (playback_core.cpp needsAnnexB): only
// AVCC/MP4-framed H.264/HEVC packets must be Annex-B before Starfish.
bool needsAnnexB(const std::string& ffmpegCodec) {
    return ffmpegCodec == "h264" || ffmpegCodec == "hevc";
}

bool isHttpResource(const std::string& resource) {
    return resource.rfind("http://", 0) == 0 || resource.rfind("https://", 0) == 0;
}

// Control evidence is a couple of events per attempt, so a full capacity queue
// means the consumer stopped polling. Retry for a bounded time instead of
// dropping evidence or blocking reclamation forever.
constexpr auto kControlRetryLimit = std::chrono::seconds(2);

} // namespace

struct MediaIoWorker::Impl {
    // One attempt: the identity and the cancellation every phase shares. The
    // stop_source is copied into the demuxer, so cancel() reaches curl and
    // FFmpeg without going through the worker thread.
    struct Attempt {
        AttemptKey key;
        std::stop_source stop;
        std::atomic<bool> cancelled{false};
        std::atomic<bool> closing{false};
        std::atomic<bool> failed{false};
        std::atomic<bool> cancelSettled{false};
        std::atomic<bool> closeSettled{false};
    };

    struct Command {
        enum class Kind { Open, Prepare, Seek, Select };
        Kind kind = Kind::Open;
        std::shared_ptr<Attempt> attempt;
        std::string resource;
        IoSelection selection;
        int64_t targetNs = 0;
    };

    explicit Impl(Config config) : cfg(std::move(config)), handoff(cfg.limits, cfg.controlCapacity) {
        thread = std::jthread([this](std::stop_token stop) { run(std::move(stop)); });
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            commands.clear();
            if (current) {
                // Nothing of the attempt may outlive the worker: abort the
                // transfer and wake a producer blocked on a full lane.
                current->cancelled = true;
                current->stop.request_stop();
            }
        }
        handoff.requestClose(currentKey());
        thread.request_stop();
        commandCv.notify_all();
        // ~jthread joins here; the worker released the demuxer on its way out.
    }

    // ---- caller side ----

    bool isCurrent(AttemptKey key) const {
        std::lock_guard<std::mutex> lock(mutex);
        return current && current->key == key;
    }

    AttemptKey currentKey() const {
        std::lock_guard<std::mutex> lock(mutex);
        return current ? current->key : AttemptKey{};
    }

    bool enqueue(Command::Kind kind, AttemptKey key, IoSelection selection, int64_t targetNs) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping || !current || current->key != key) return false;
            if (current->cancelled || current->closing || current->failed) return false;
            Command command;
            command.kind = kind;
            command.attempt = current;
            command.selection = selection;
            command.targetNs = targetNs;
            commands.push_back(std::move(command));
        }
        commandCv.notify_all();
        return true;
    }

    // ---- worker thread ----

    void run(std::stop_token stop) {
        for (;;) {
            Command command;
            bool haveCommand = false;
            {
                std::unique_lock<std::mutex> lock(mutex);
                commandCv.wait(lock, [&] {
                    return stop.stop_requested() || !commands.empty() || needsSettleLocked();
                });
                if (stop.stop_requested()) break;
                if (!commands.empty()) {
                    command = std::move(commands.front());
                    commands.pop_front();
                    haveCommand = true;
                }
            }
            if (haveCommand) {
                std::shared_ptr<Attempt> live;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    live = current;
                }
                // Producer boundary: a command for an attempt the caller
                // already replaced is stale and does nothing.
                if (live && command.attempt == live) execute(command, *live, stop);
            }
            settle();
        }
        demuxer.close();
        converter.reset();
    }

    void execute(const Command& command, Attempt& attempt, std::stop_token stop) {
        // A dead attempt does no more work; settle()/the failure owns the evidence.
        if (attempt.cancelled || attempt.closing || attempt.failed) return;
        switch (command.kind) {
        case Command::Kind::Open: openAttempt(command.resource, attempt); break;
        case Command::Kind::Prepare: prepareAttempt(command.selection, attempt, stop); break;
        case Command::Kind::Seek: seekAttempt(command.targetNs, attempt, stop); break;
        case Command::Kind::Select: selectAttempt(command.selection, attempt, stop); break;
        }
    }

    void openAttempt(const std::string& resource, Attempt& attempt) {
        demuxer.close();
        converter.reset();
        reading = false;
        sequence = 0;
        lastPushed = 0;
        // Both cancellation paths observe the same attempt: the predicate for
        // FFmpeg's interrupt callback, the stop_source for curl's transfers.
        const CancelCheck cancelled = [&attempt] {
            return attempt.cancelled.load() || attempt.closing.load();
        };
        std::string error;
        const bool opened = isHttpResource(resource)
                                ? demuxer.openUrl(resource, error, cancelled, attempt.stop)
                                : demuxer.open(resource, error, cancelled, attempt.stop);
        if (!opened) {
            if (attempt.cancelled || attempt.closing) return;
            // The demuxer names the failure and never the resource: URLs can
            // carry signatures, so nothing here echoes the resource either.
            publishFailed(attempt, "open failed: " + error);
            return;
        }
        auto inventory = std::make_shared<OpenedMedia>();
        inventory->streams = demuxer.streams();
        inventory->chapters = demuxer.chapters();
        inventory->durationNs = demuxer.durationNs();
        IoEvent event;
        event.kind = IoEvent::Kind::Opened;
        event.key = attempt.key;
        event.inventory = std::move(inventory);
        publishControl(event, attempt);
    }

    void prepareAttempt(const IoSelection& requested, Attempt& attempt, std::stop_token stop) {
        if (!demuxer.isOpen()) {
            publishFailed(attempt, "prepare without an opened source");
            return;
        }
        if (!applySelection(requested, attempt)) return;
        if (requested.startNs > 0 && !seekTo(requested.startNs, attempt)) return;
        IoEvent event;
        event.kind = IoEvent::Kind::Prepared;
        event.key = attempt.key;
        publishControl(event, attempt);
        reading = true;
        readLoop(attempt, stop);
    }

    void seekAttempt(int64_t targetNs, Attempt& attempt, std::stop_token stop) {
        if (!demuxer.isOpen()) {
            publishFailed(attempt, "seek without an opened source");
            return;
        }
        if (!seekTo(targetNs, attempt)) return;
        IoEvent event;
        event.kind = IoEvent::Kind::SeekCompleted;
        event.key = attempt.key;
        publishControl(event, attempt);
        if (reading) readLoop(attempt, stop);
    }

    void selectAttempt(const IoSelection& requested, Attempt& attempt, std::stop_token stop) {
        if (!demuxer.isOpen()) {
            publishFailed(attempt, "select without an opened source");
            return;
        }
        if (!applySelection(requested, attempt)) return;
        if (reading) readLoop(attempt, stop);
    }

    const StreamInfo* streamInfo(int index) const {
        if (index < 0) return nullptr;
        for (const StreamInfo& info : demuxer.streams())
            if (info.index == index) return &info;
        return nullptr;
    }

    bool applySelection(const IoSelection& requested, Attempt& attempt) {
        const struct {
            int index;
            StreamKind kind;
            const char* name;
        } wants[] = {{requested.video, StreamKind::Video, "video"},
                     {requested.audio, StreamKind::Audio, "audio"},
                     {requested.subtitle, StreamKind::Subtitle, "subtitle"}};
        for (const auto& want : wants) {
            if (want.index < 0) continue;
            const StreamInfo* info = streamInfo(want.index);
            if (!info || info->kind != want.kind) {
                publishFailed(attempt, "selection: stream " + std::to_string(want.index) +
                                           " is not a " + want.name + " stream");
                return false;
            }
        }
        converter.reset();
        if (requested.video >= 0) {
            const StreamInfo* video = streamInfo(requested.video);
            if (needsAnnexB(video->codecName)) {
                auto made = std::make_unique<AnnexBConverter>();
                // Refused framing is a failure, not a pass-through: the
                // converter cannot prove the bytes are Annex-B.
                if (!made->open(video->codecName, video->extradata)) {
                    publishFailed(attempt, "bitstream conversion is unavailable for " +
                                               video->codecName);
                    return false;
                }
                converter = std::move(made);
            }
        }
        selection = requested;
        return true;
    }

    bool seekTo(int64_t targetNs, Attempt& attempt) {
        if (!demuxer.seekToNs(targetNs)) {
            if (attempt.cancelled || attempt.closing) return false;
            publishFailed(attempt, "seek failed: " + demuxer.error());
            return false;
        }
        if (converter && !converter->reset()) {
            publishFailed(attempt, "bitstream reset failed");
            return false;
        }
        return true;
    }

    bool isSelected(const Packet& packet) const {
        if (packet.kind == StreamKind::Video) return packet.streamIndex == selection.video;
        if (packet.kind == StreamKind::Audio) return packet.streamIndex == selection.audio;
        // Subtitles are decoded where they are used, never pushed as packets;
        // an unknown kind is not media either.
        return false;
    }

    bool hasPendingCommand() const {
        std::lock_guard<std::mutex> lock(mutex);
        return !commands.empty();
    }

    void readLoop(Attempt& attempt, std::stop_token stop) {
        for (;;) {
            if (stop.stop_requested() || attempt.cancelled || attempt.closing || attempt.failed) return;
            // A queued seek/select/close is applied at this packet boundary
            // instead of waiting for the whole source to be read.
            if (hasPendingCommand()) return;
            Packet packet;
            if (!demuxer.readNext(packet)) {
                if (demuxer.errorClass() == DemuxError::Cancelled || attempt.cancelled) return;
                if (attempt.closing) return;
                if (demuxer.eof()) {
                    publishEndOfInput(attempt);
                } else {
                    publishFailed(attempt, "read failed: " + demuxer.error());
                }
                return;
            }
            ++packetsRead;
            if (!isSelected(packet)) {
                ++packetsFiltered;
                continue;
            }
            if (packet.kind == StreamKind::Video && converter && converter->active()) {
                Packet converted;
                if (cfg.failConversion || !converter->convert(packet, converted)) {
                    // Never hand AVCC bytes to a consumer that expects Annex-B.
                    publishFailed(attempt, "bitstream conversion failed for stream " +
                                               std::to_string(packet.streamIndex));
                    return;
                }
                packet = std::move(converted);
                ++packetsConverted;
            }
            const size_t bytes = packet.size();
            // A packet above the handoff byte budget would wait forever inside
            // pushPacket, so it is a failure instead of a stall.
            if (bytes > cfg.limits.maxBytes) {
                publishFailed(attempt, "packet of " + std::to_string(bytes) +
                                           " bytes exceeds the handoff byte budget");
                return;
            }
            IoPacket out;
            out.key = attempt.key;
            out.packet = std::move(packet);
            out.packet.seq = ++sequence;
            if (!handoff.pushPacket(std::move(out))) {
                // Refused because the attempt was superseded, cancelled or
                // closing; its evidence belongs to settle()/the next attempt.
                ++packetsRefused;
                return;
            }
            ++packetsPushed;
            bytesPushed += bytes;
            lastPushed = sequence;
        }
    }

    void publishEndOfInput(const Attempt& attempt) {
        // Every read packet was pushed or counted above, so the watermark is
        // the honest last sequence and the demuxer is drained.
        IoEvent event;
        event.kind = IoEvent::Kind::EndOfInput;
        event.key = attempt.key;
        event.lastSequence = lastPushed;
        publishControl(event, attempt);
    }

    void publishFailed(Attempt& attempt, const std::string& reason) {
        attempt.failed = true;
        reading = false;
        IoEvent event;
        event.kind = IoEvent::Kind::Failed;
        event.key = attempt.key;
        event.error = reason;
        publishControl(event, attempt);
    }

    void publishControl(const IoEvent& event, const Attempt& attempt) {
        const auto deadline = std::chrono::steady_clock::now() + kControlRetryLimit;
        while (!handoff.pushControl(event)) {
            // Refused: the attempt is no longer the current one (its evidence
            // belongs to nobody) or the consumer stopped polling.
            if (!handoff.attemptAlive(attempt.key)) {
                ++controlsDropped;
                return;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                ++controlsDropped;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    bool needsSettleLocked() const {
        if (!current) return false;
        if (current->closing) return !current->closeSettled;
        return current->cancelled && !current->cancelSettled;
    }

    // Publishes the evidence and reclamation a cancel/close request owes, once
    // per attempt. Both arrive without a command: cancel()/close() wake a
    // blocked producer, the read loop returns and this settles it.
    void settle() {
        std::shared_ptr<Attempt> attempt;
        {
            std::lock_guard<std::mutex> lock(mutex);
            attempt = current;
        }
        if (!attempt) return;
        if (attempt->closing) {
            if (attempt->closeSettled.exchange(true)) return;
            reading = false;
            demuxer.close();
            converter.reset();
            IoEvent event;
            event.kind = IoEvent::Kind::Closed;
            event.key = attempt->key;
            event.error = "closed by request";
            publishControl(event, *attempt);
            handoff.acknowledgeClosed(attempt->key);
            return;
        }
        if (attempt->cancelled && !attempt->failed && !attempt->cancelSettled.exchange(true)) {
            reading = false;
            IoEvent event;
            event.kind = IoEvent::Kind::Cancelled;
            event.key = attempt->key;
            event.error = "cancelled by request";
            publishControl(event, *attempt);
        }
    }

    Config cfg;
    IoHandoff handoff;
    mutable std::mutex mutex;
    std::condition_variable commandCv;
    std::deque<Command> commands;
    std::shared_ptr<Attempt> current;
    bool stopping = false;

    // Worker-thread state: the demuxer and its AVIO for the attempt's whole
    // lifetime, the attempt's conversion and its packet cursor.
    Demuxer demuxer;
    std::unique_ptr<AnnexBConverter> converter;
    IoSelection selection;
    bool reading = false;
    uint64_t sequence = 0;
    uint64_t lastPushed = 0;
    std::atomic<uint64_t> packetsRead{0};
    std::atomic<uint64_t> packetsPushed{0};
    std::atomic<uint64_t> packetsFiltered{0};
    std::atomic<uint64_t> packetsRefused{0};
    std::atomic<uint64_t> packetsConverted{0};
    std::atomic<uint64_t> bytesPushed{0};
    std::atomic<uint64_t> staleDropped{0};
    std::atomic<uint64_t> controlsDropped{0};

    // Declared last so it is destroyed first: the thread must be joined before
    // the handoff and the demuxer it touches are gone.
    std::jthread thread;
};

MediaIoWorker::MediaIoWorker() : MediaIoWorker(Config{}) {}

MediaIoWorker::MediaIoWorker(Config config) : impl_(std::make_unique<Impl>(std::move(config))) {}

MediaIoWorker::~MediaIoWorker() = default;

bool MediaIoWorker::open(AttemptKey key, std::string resource) {
    std::shared_ptr<Impl::Attempt> previous;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->stopping) return false;
        // One attempt is opened once; a reopen needs a new key, because the
        // handoff cannot reset a cancellation for a key it already holds.
        if (impl_->current && impl_->current->key == key) return false;
        previous = impl_->current;
        if (previous) {
            previous->cancelled = true;
            previous->stop.request_stop();
        }
        auto attempt = std::make_shared<Impl::Attempt>();
        attempt->key = key;
        impl_->current = attempt;
        // A new attempt invalidates the previous one's queued work.
        impl_->commands.clear();
        Impl::Command command;
        command.kind = Impl::Command::Kind::Open;
        command.attempt = attempt;
        command.resource = std::move(resource);
        impl_->commands.push_back(std::move(command));
    }
    impl_->handoff.beginAttempt(key);
    impl_->commandCv.notify_all();
    return true;
}

bool MediaIoWorker::prepare(AttemptKey key, IoSelection selection) {
    return impl_->enqueue(Impl::Command::Kind::Prepare, key, selection, 0);
}

bool MediaIoWorker::seek(AttemptKey key, int64_t targetNs) {
    return impl_->enqueue(Impl::Command::Kind::Seek, key, IoSelection{}, targetNs);
}

bool MediaIoWorker::select(AttemptKey key, IoSelection selection) {
    return impl_->enqueue(Impl::Command::Kind::Select, key, selection, 0);
}

std::optional<IoEvent> MediaIoWorker::pollControl() {
    for (;;) {
        std::optional<IoEvent> event = impl_->handoff.pollControl();
        if (!event) return std::nullopt;
        // Consumer boundary: evidence that predates the current attempt is
        // dropped rather than delivered to the new one.
        if (impl_->isCurrent(event->key)) return event;
        impl_->staleDropped.fetch_add(1);
    }
}

std::optional<IoPacket> MediaIoWorker::pollPacket(StreamKind kind) {
    for (;;) {
        std::optional<IoPacket> packet = impl_->handoff.pollPacket(kind);
        if (!packet) return std::nullopt;
        if (impl_->isCurrent(packet->key)) return packet;
        impl_->staleDropped.fetch_add(1);
    }
}

void MediaIoWorker::cancel(AttemptKey key) noexcept {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->current && impl_->current->key == key) {
            impl_->current->cancelled = true;
            impl_->current->stop.request_stop();
        }
    }
    impl_->handoff.cancel(key);
    impl_->commandCv.notify_all();
}

void MediaIoWorker::close(AttemptKey key) noexcept {
    bool live = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        live = impl_->current && impl_->current->key == key;
        if (live) {
            impl_->current->closing = true;
            impl_->current->stop.request_stop();
        }
    }
    impl_->handoff.requestClose(key);
    // A superseded or never-started attempt holds no resources here, so its
    // reclamation is already true and is proven immediately.
    if (!live) impl_->handoff.acknowledgeClosed(key);
    impl_->commandCv.notify_all();
}

bool MediaIoWorker::waitClosed(AttemptKey key, std::chrono::milliseconds timeout) {
    return impl_->handoff.waitClosed(key, timeout);
}

bool MediaIoWorker::closed(AttemptKey key) const { return impl_->handoff.closed(key); }

MediaIoWorker::Stats MediaIoWorker::stats() const {
    Stats out;
    out.packetsRead = impl_->packetsRead.load();
    out.packetsPushed = impl_->packetsPushed.load();
    out.packetsFiltered = impl_->packetsFiltered.load();
    out.packetsRefused = impl_->packetsRefused.load();
    out.packetsConverted = impl_->packetsConverted.load();
    out.bytesPushed = impl_->bytesPushed.load();
    out.staleDropped = impl_->staleDropped.load();
    out.controlsDropped = impl_->controlsDropped.load();
    return out;
}

} // namespace player
